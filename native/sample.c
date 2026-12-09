/*
 * sample.c - self-delivered ELF diagnostic sample for the chromatic
 * calibration library swap incident.
 *
 * The whole 4096-record batch is processed in THIS single process.  The
 * run reconstructs the incident timeline with real dlopen/dlclose calls and
 * verifies every load/unload against /proc/self/maps:
 *
 *   instance 1 (old Build ID A, inode A):
 *       record 1 is resolved/started on the old mapping,
 *       the active same-named libcal.so is atomically replaced by the new
 *       version (rename over the active path) while the old mapping stays
 *       mapped,
 *       record 1 then completes by calling the ORIGINAL function pointer,
 *       i.e. code in the old mapping -> value 101, Build ID A.
 *   instance 1 is then genuinely dlclose()d and its mapping is verified
 *       gone from /proc/self/maps.
 *   instance 2 (new Build ID B, inode B) is loaded from the same active
 *       path (now the new file): record 2 completes there -> 102, B.
 *   instance 2 is genuinely dlclose()d and verified unmapped.
 *   The preserved old inode A is renamed back over the active path and the
 *       old library is dlopen()ed again -> a NEW loader instance 3 with the
 *       SAME Build ID A (and the same inode A), but a different load
 *       instance number.  Record 3 (and records 4..4096) execute there ->
 *       101, A, instance 3.
 *
 * On stdout the program emits exactly one JSON document (the API parses it).
 * Human-readable progress goes to stderr.  Exit status is 0 only when every
 * anchor assertion and every load/unload verification passed.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <limits.h>
#include <ftw.h>

#define TOTAL_RECORDS_DEFAULT 4096
#define LIBRARY_BASENAME "libcal.so"

/* ------------------------------------------------------------------ */
/* tiny dynamic string builder                                         */
/* ------------------------------------------------------------------ */
typedef struct {
    char *p;
    size_t len;
    size_t cap;
} SB;

static void sb_reserve(SB *b, size_t need)
{
    if (b->len + need + 1 <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + need + 1)
        cap *= 2;
    char *np = realloc(b->p, cap);
    if (!np) {
        fprintf(stderr, "fatal: out of memory\n");
        exit(3);
    }
    b->p = np;
    b->cap = cap;
}

static void sb_put(SB *b, const char *s)
{
    size_t n = strlen(s);
    sb_reserve(b, n);
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void sb_vprintf(SB *b, const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    sb_reserve(b, (size_t)n);
    vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

static void sb_printf(SB *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(b, fmt, ap);
    va_end(ap);
}

/* Returns a malloc()ed, JSON-quoted string including the quotes. */
static char *json_quote(const char *s)
{
    SB b = {0};
    sb_put(&b, "\"");
    for (const unsigned char *q = (const unsigned char *)s; *q; q++) {
        switch (*q) {
        case '"':  sb_put(&b, "\\\""); break;
        case '\\': sb_put(&b, "\\\\"); break;
        case '\n': sb_put(&b, "\\n");  break;
        case '\r': sb_put(&b, "\\r");  break;
        case '\t': sb_put(&b, "\\t");  break;
        default:
            if (*q < 0x20)
                sb_printf(&b, "\\u%04x", *q);
            else
                sb_printf(&b, "%c", (char)*q);
        }
    }
    sb_put(&b, "\"");
    return b.p;
}

static void hex_encode(const unsigned char *d, size_t n, char *out, size_t outsz)
{
    static const char hx[] = "0123456789abcdef";
    if (outsz < 2 * n + 1)
        n = (outsz - 1) / 2;
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[d[i] >> 4];
        out[2 * i + 1] = hx[d[i] & 0x0f];
    }
    out[2 * n] = '\0';
}

/* ------------------------------------------------------------------ */
/* ELF Build ID extraction (NT_GNU_BUILD_ID / PT_NOTE)                 */
/* ------------------------------------------------------------------ */
static int build_id_from_notes(const unsigned char *notes, size_t len,
                               char *hex, size_t hexsz)
{
    size_t off = 0;
    while (off + sizeof(ElfW(Nhdr)) <= len) {
        const ElfW(Nhdr) *nh = (const ElfW(Nhdr) *)(notes + off);
        uint32_t namesz = nh->n_namesz;
        uint32_t descsz = nh->n_descsz;
        uint32_t ntype = nh->n_type;

        size_t name_off = off + sizeof(ElfW(Nhdr));
        size_t desc_off = (name_off + namesz + 3) & ~(size_t)3;
        /* next note starts after the descriptor, padded to 4 bytes */
        size_t next_off = desc_off + ((descsz + 3u) & ~(size_t)3);

        if (desc_off < name_off || desc_off + descsz > len)
            break;

        if (ntype == NT_GNU_BUILD_ID && namesz == 4 &&
            memcmp(notes + name_off, "GNU\0", 4) == 0 && descsz > 0) {
            hex_encode(notes + desc_off, descsz, hex, hexsz);
            return 0;
        }
        if (next_off <= off)
            break;
        off = next_off;
    }
    return -1;
}

/* Read the Build ID straight from an ELF file on disk. */
static int file_build_id(const char *path, char *hex, size_t hexsz)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    ElfW(Ehdr) eh;
    ssize_t r = pread(fd, &eh, sizeof(eh), 0);
    if (r != (ssize_t)sizeof(eh) ||
        memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64) {
        close(fd);
        return -1;
    }

    size_t phnum = eh.e_phnum;
    ElfW(Phdr) *ph = calloc(phnum ? phnum : 1, sizeof(ElfW(Phdr)));
    if (!ph) {
        close(fd);
        return -1;
    }
    ssize_t want = (ssize_t)(sizeof(ElfW(Phdr)) * phnum);
    if (pread(fd, ph, (size_t)want, eh.e_phoff) != want) {
        free(ph);
        close(fd);
        return -1;
    }

    int rc = -1;
    for (size_t i = 0; i < phnum && rc != 0; i++) {
        if (ph[i].p_type != PT_NOTE || ph[i].p_filesz == 0)
            continue;
        unsigned char *buf = malloc(ph[i].p_filesz);
        if (!buf)
            continue;
        if (pread(fd, buf, ph[i].p_filesz, ph[i].p_offset) ==
            (ssize_t)ph[i].p_filesz) {
            if (build_id_from_notes(buf, ph[i].p_filesz, hex, hexsz) == 0)
                rc = 0;
        }
        free(buf);
    }
    free(ph);
    close(fd);
    return rc;
}

struct addr_bid_ctx {
    const void *addr;
    char hex[128];
    int found;
    const char *obj_name;
};

/* dl_iterate_phdr callback: find the mapped object containing fn and read
 * its Build ID from the MAPPED PT_NOTE.  This is the Build ID of the code
 * that actually executed the record (critical for record 1, whose function
 * pointer lives in the old mapping after the path was swapped). */
static int phdr_build_id_cb(struct dl_phdr_info *info, size_t size, void *arg)
{
    (void)size;
    struct addr_bid_ctx *c = (struct addr_bid_ctx *)arg;
    uintptr_t base = (uintptr_t)info->dlpi_addr;
    uintptr_t a = (uintptr_t)c->addr;

    int inside = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_LOAD)
            continue;
        uintptr_t start = base + p->p_vaddr;
        uintptr_t end = start + p->p_memsz;
        if (a >= start && a < end) {
            inside = 1;
            break;
        }
    }
    if (!inside)
        return 0;

    c->obj_name = info->dlpi_name;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_NOTE)
            continue;
        const unsigned char *notes =
            (const unsigned char *)(base + p->p_vaddr);
        if (build_id_from_notes(notes, p->p_filesz, c->hex, sizeof(c->hex)) == 0) {
            c->found = 1;
            return 1;
        }
    }
    return 0;
}

static int executed_build_id(const void *fn, char *hex, size_t hexsz)
{
    struct addr_bid_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.addr = fn;
    dl_iterate_phdr(phdr_build_id_cb, &ctx);
    if (ctx.found) {
        snprintf(hex, hexsz, "%s", ctx.hex);
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* /proc/self/maps verification of real mapping presence               */
/* ------------------------------------------------------------------ */
static int maps_has_inode(dev_t dev, ino_t ino)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f)
        return -1;

    char line[4096];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        char *sp = strchr(p, ' ');          /* end of address range */
        if (!sp)
            continue;
        p = sp + 1;
        sp = strchr(p, ' ');                 /* end of perms */
        if (!sp)
            continue;
        p = sp + 1;
        sp = strchr(p, ' ');                 /* end of offset */
        if (!sp)
            continue;
        p = sp + 1;
        char *devtok = p;
        sp = strchr(p, ' ');                 /* end of dev */
        if (!sp)
            continue;
        *sp = '\0';
        p = sp + 1;
        char *inotok = p;
        sp = strchr(p, ' ');                 /* end of inode */
        if (!sp)
            continue;
        *sp = '\0';

        unsigned int maj = 0, min = 0;
        unsigned long long in = strtoull(inotok, NULL, 10);
        /* /proc/self/maps prints the device as major:minor in HEX. */
        if (sscanf(devtok, "%x:%x", &maj, &min) == 2) {
            dev_t mdev = makedev(maj, min);
            if (mdev == dev && (ino_t)in == ino) {
                found = 1;
                break;
            }
        }
    }
    fclose(f);
    return found; /* 1 present, 0 absent, -1 error */
}

/* ------------------------------------------------------------------ */
/* filesystem helpers                                                  */
/* ------------------------------------------------------------------ */
static int copy_file(const char *src, const char *dst)
{
    int inf = open(src, O_RDONLY);
    if (inf < 0)
        return -1;
    int outf = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (outf < 0) {
        close(inf);
        return -1;
    }
    char buf[65536];
    ssize_t n;
    int rc = 0;
    while ((n = read(inf, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(outf, buf + off, (size_t)(n - off));
            if (w < 0) {
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc)
            break;
    }
    if (n < 0)
        rc = -1;
    close(inf);
    if (close(outf) != 0)
        rc = -1;
    return rc;
}

static int nftw_rm_cb(const char *fpath, const struct stat *sb, int typeflag,
                       struct FTW *ftwbuf)
{
    (void)sb;
    (void)typeflag;
    (void)ftwbuf;
    return remove(fpath);
}

static void rm_rf(const char *path)
{
    if (!path || !*path)
        return;
    nftw(path, nftw_rm_cb, 16, FTW_DEPTH | FTW_PHYS);
}

static void now_iso(char *out, size_t n)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(out, n, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000);
}

static void resolve_lib_root(char *out, size_t n)
{
    const char *env = getenv("CAL_LIB_ROOT");
    if (env && *env) {
        snprintf(out, n, "%s", env);
        return;
    }
    char exe[PATH_MAX];
    ssize_t r = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (r > 0) {
        exe[r] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            snprintf(out, n, "%s/../libs", exe);
            return;
        }
    }
    snprintf(out, n, "libs");
}

/* ------------------------------------------------------------------ */
/* report buffers                                                      */
/* ------------------------------------------------------------------ */
static SB g_events;
static SB g_records;
static int g_event_count = 0;
static int g_record_count = 0;
static int g_event_seq = 0;

static void ev_addf(const char *fmt, ...)
{
    SB inner = {0};
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(&inner, fmt, ap);
    va_end(ap);

    if (g_event_count++ > 0)
        sb_put(&g_events, ",");
    sb_printf(&g_events, "{\"seq\":%d,%s}", ++g_event_seq, inner.p ? inner.p : "");
    free(inner.p);
}

static void rec_add(int n, int value, const char *bid, int instance)
{
    if (g_record_count++ > 0)
        sb_put(&g_records, ",");
    char *qbid = json_quote(bid);
    sb_printf(&g_records,
              "{\"n\":%d,\"value\":%d,\"build_id\":%s,\"instance\":%d}",
              n, value, qbid, instance);
    free(qbid);
}

struct inst_info {
    int no;
    const char *variant;
    char build_id[128];
    char path[PATH_MAX];
    ino_t ino;
    dev_t dev;
    int maps_verified;
};
#define MAX_INSTANCES 8
static struct inst_info g_instances[MAX_INSTANCES];
static int g_instance_count = 0;
static int g_next_instance_no = 1;

/* ------------------------------------------------------------------ */
/* load / unload with verification                                     */
/* ------------------------------------------------------------------ */
static void *do_load(const char *path, const char *variant,
                     const char *expected_bid, const struct stat *st)
{
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "[sample] dlopen(%s) failed: %s\n", path, dlerror());
        return NULL;
    }

    int maps_present = maps_has_inode(st->st_dev, st->st_ino);

    char file_bid[128] = {0};
    int file_rc = file_build_id(path, file_bid, sizeof(file_bid));

    int (*cal)(int) = (int (*)(int))dlsym(h, "calibrate");
    int (*variant_fn)(void) = (int (*)(void))dlsym(h, "cal_variant");
    char exec_bid[128] = {0};
    int exec_rc = (cal != NULL) ? executed_build_id((void *)cal, exec_bid,
                                                    sizeof(exec_bid))
                                : -1;

    int no = g_next_instance_no++;
    struct inst_info *ii = &g_instances[g_instance_count++];
    ii->no = no;
    ii->variant = variant;
    snprintf(ii->build_id, sizeof(ii->build_id), "%s",
             file_rc == 0 ? file_bid : "");
    snprintf(ii->path, sizeof(ii->path), "%s", path);
    ii->ino = st->st_ino;
    ii->dev = st->st_dev;
    ii->maps_verified = (maps_present == 1);

    int variant_ok = (variant_fn != NULL) &&
                     ((!strcmp(variant, "old") && variant_fn() == 1) ||
                      (!strcmp(variant, "new") && variant_fn() == 2));
    int bid_ok = (file_rc == 0 && exec_rc == 0 &&
                  strcmp(file_bid, exec_bid) == 0 &&
                  strcmp(file_bid, expected_bid) == 0);

    char *qname = json_quote(LIBRARY_BASENAME);
    char *qvar = json_quote(variant);
    char *qpath = json_quote(path);
    char *qfb = json_quote(file_rc == 0 ? file_bid : "");
    char *qeb = json_quote(exec_rc == 0 ? exec_bid : "");
    ev_addf("\"type\":\"load\",\"instance\":%d,\"library\":%s,\"variant\":%s,"
            "\"path\":%s,\"inode\":%llu,\"dev\":%llu,"
            "\"file_build_id\":%s,\"executed_build_id\":%s,"
            "\"maps_mapping_present\":%s,\"variant_symbol_ok\":%s,"
            "\"build_id_consistent\":%s",
            no, qname, qvar, qpath,
            (unsigned long long)st->st_ino,
            (unsigned long long)st->st_dev,
            qfb, qeb,
            maps_present == 1 ? "true" : "false",
            variant_ok ? "true" : "false",
            bid_ok ? "true" : "false");
    free(qname); free(qvar); free(qpath); free(qfb); free(qeb);

    fprintf(stderr,
            "[sample] load instance=%d variant=%s build_id=%s "
            "exec_bid=%s maps=%d variant_ok=%d bid_ok=%d\n",
            no, variant, file_bid, exec_bid, maps_present, variant_ok,
            bid_ok);

    if (maps_present != 1 || !variant_ok || !bid_ok) {
        fprintf(stderr, "[sample] load verification failed for %s\n", path);
        dlclose(h);
        return NULL;
    }
    return h;
}

static void do_unload(void **handle, int instance, const char *variant,
                      const char *bid, const struct stat *st)
{
    if (handle && *handle) {
        dlclose(*handle);
        *handle = NULL;
    }
    int still = maps_has_inode(st->st_dev, st->st_ino);

    char *qname = json_quote(LIBRARY_BASENAME);
    char *qvar = json_quote(variant);
    char *qbid = json_quote(bid);
    ev_addf("\"type\":\"unload\",\"instance\":%d,\"library\":%s,"
            "\"variant\":%s,\"build_id\":%s,\"inode\":%llu,"
            "\"mapping_present_after_dlclose\":%s,"
            "\"verified_unmapped\":%s",
            instance, qname, qvar, qbid,
            (unsigned long long)st->st_ino,
            still == 1 ? "true" : "false",
            still == 0 ? "true" : "false");
    free(qname); free(qvar); free(qbid);

    fprintf(stderr,
            "[sample] unload instance=%d variant=%s verified_unmapped=%d\n",
            instance, variant, still == 0);
    if (still != 0)
        fprintf(stderr, "[sample] WARNING: inode %llu still mapped after "
                        "dlclose (maps scan=%d)\n",
                (unsigned long long)st->st_ino, still);
}

/* ------------------------------------------------------------------ */
/* main scenario                                                       */
/* ------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    int total = TOTAL_RECORDS_DEFAULT;
    const char *lib_root_arg = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--total") && i + 1 < argc)
            total = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lib-root") && i + 1 < argc)
            lib_root_arg = argv[++i];
    }
    if (total < 3)
        total = TOTAL_RECORDS_DEFAULT;

    char lib_root[PATH_MAX + 64];
    if (lib_root_arg)
        snprintf(lib_root, sizeof(lib_root), "%s", lib_root_arg);
    else
        resolve_lib_root(lib_root, sizeof(lib_root));

    char old_src[PATH_MAX + 128], new_src[PATH_MAX + 128];
    snprintf(old_src, sizeof(old_src), "%s/old/%s", lib_root, LIBRARY_BASENAME);
    snprintf(new_src, sizeof(new_src), "%s/new/%s", lib_root, LIBRARY_BASENAME);

    char old_bid[128] = {0}, new_bid[128] = {0};
    if (file_build_id(old_src, old_bid, sizeof(old_bid)) != 0) {
        fprintf(stderr, "[sample] cannot read old Build ID from %s: %s\n",
                old_src, strerror(errno));
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("old library sample missing or unreadable"));
        return 2;
    }
    if (file_build_id(new_src, new_bid, sizeof(new_bid)) != 0) {
        fprintf(stderr, "[sample] cannot read new Build ID from %s: %s\n",
                new_src, strerror(errno));
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("new library sample missing or unreadable"));
        return 2;
    }
    if (!strcmp(old_bid, new_bid)) {
        fprintf(stderr, "[sample] old and new libraries share Build ID %s\n",
                old_bid);
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("two library versions must have distinct Build IDs"));
        return 2;
    }

    char started[64];
    now_iso(started, sizeof(started));
    srand((unsigned)time(NULL) ^ (unsigned)getpid() ^ (unsigned)(uintptr_t)argv);
    char run_id[128];
    snprintf(run_id, sizeof(run_id), "calrun-%ld-%d-%06x",
             (long)time(NULL), getpid(), (unsigned)(rand() & 0xffffff));

    char exe_path[PATH_MAX] = "unknown";
    ssize_t er = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (er > 0)
        exe_path[er] = '\0';

    char tmpl[] = "/tmp/cal-diag-XXXXXX";
    char *work = mkdtemp(tmpl);
    if (!work) {
        fprintf(stderr, "[sample] mkdtemp failed: %s\n", strerror(errno));
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("mkdtemp failed"));
        return 2;
    }
    char active[PATH_MAX], old_keep[PATH_MAX], new_file[PATH_MAX];
    snprintf(active, sizeof(active), "%s/%s", work, LIBRARY_BASENAME);
    snprintf(old_keep, sizeof(old_keep), "%s/old-kept.so", work);
    snprintf(new_file, sizeof(new_file), "%s/new.so", work);

    char errbuf[1024];
    errbuf[0] = '\0';
    void *h1 = NULL, *h2 = NULL, *h3 = NULL;

    /* Stage the two same-named versions in the per-run work directory. */
    if (copy_file(old_src, active) != 0) {
        snprintf(errbuf, sizeof(errbuf), "stage old library failed: %s",
                 strerror(errno));
        goto failed;
    }
    /* Preserve the exact old inode via a hard link so it can be renamed
     * back after the genuine unload and reloaded as instance 3. */
    if (link(active, old_keep) != 0) {
        if (copy_file(active, old_keep) != 0) {
            snprintf(errbuf, sizeof(errbuf), "preserve old inode failed: %s",
                     strerror(errno));
            goto failed;
        }
    }
    if (copy_file(new_src, new_file) != 0) {
        snprintf(errbuf, sizeof(errbuf), "stage new library failed: %s",
                 strerror(errno));
        goto failed;
    }

    struct stat st_old, st_new;
    if (stat(active, &st_old) != 0 || stat(new_file, &st_new) != 0) {
        snprintf(errbuf, sizeof(errbuf), "stat staging files failed: %s",
                 strerror(errno));
        goto failed;
    }
    ino_t ino_old_1 = st_old.st_ino;

    char *qrun = json_quote(run_id);
    char *qname = json_quote(LIBRARY_BASENAME);
    char *qlibroot = json_quote(lib_root);
    char *qoldsrc = json_quote(old_src);
    char *qnewsrc = json_quote(new_src);
    char *qoldbid = json_quote(old_bid);
    char *qnewbid = json_quote(new_bid);
    char *qwork = json_quote(work);
    ev_addf("\"type\":\"run_start\",\"run_id\":%s,\"started_at\":%s,"
            "\"pid\":%d,\"executable\":%s,\"total_records\":%d,"
            "\"library_name\":%s,\"work_dir\":%s,\"lib_root\":%s,"
            "\"old_version\":{\"variant\":\"old\",\"build_id\":%s,"
            "\"source_path\":%s},\"new_version\":{\"variant\":\"new\","
            "\"build_id\":%s,\"source_path\":%s}",
            qrun, json_quote(started), getpid(), json_quote(exe_path),
            total, qname, qwork, qlibroot, qoldbid, qoldsrc,
            qnewbid, qnewsrc);
    free(qrun); free(qname); free(qlibroot); free(qoldsrc);
    free(qnewsrc); free(qoldbid); free(qnewbid); free(qwork);

    fprintf(stderr, "[sample] run=%s total=%d old_bid=%s new_bid=%s work=%s\n",
            run_id, total, old_bid, new_bid, work);

    /* ---- instance 1: old library, record 1 starts here ------------- */
    h1 = do_load(active, "old", old_bid, &st_old);
    if (!h1) {
        snprintf(errbuf, sizeof(errbuf), "instance 1 (old) load failed");
        goto failed;
    }
    int (*cal1)(int) = (int (*)(int))dlsym(h1, "calibrate");
    if (!cal1) {
        snprintf(errbuf, sizeof(errbuf), "dlsym calibrate on instance 1 failed");
        goto failed;
    }

    ev_addf("\"type\":\"record_start\",\"record\":1,\"instance\":1,"
            "\"variant\":\"old\",\"build_id\":%s,"
            "\"detail\":\"calibrate resolved from old instance 1 before "
            "the same-name library swap\"", json_quote(old_bid));

    /* ---- the swap: same path name now points at the new inode ------- */
    if (rename(new_file, active) != 0) {
        snprintf(errbuf, sizeof(errbuf), "atomic swap rename failed: %s",
                 strerror(errno));
        goto failed;
    }
    struct stat st_active_after_swap;
    if (stat(active, &st_active_after_swap) != 0) {
        snprintf(errbuf, sizeof(errbuf), "stat active after swap failed: %s",
                 strerror(errno));
        goto failed;
    }
    ev_addf("\"type\":\"library_swap\",\"name\":%s,"
            "\"method\":\"atomic_rename_replacing_active_path\","
            "\"at_record\":1,\"active_path\":%s,"
            "\"old\":{\"variant\":\"old\",\"build_id\":%s,\"inode\":%llu},"
            "\"new\":{\"variant\":\"new\",\"build_id\":%s,\"inode\":%llu},"
            "\"active_inode_after_swap\":%llu,"
            "\"old_mapping_still_open\":true",
            json_quote(LIBRARY_BASENAME), json_quote(active),
            json_quote(old_bid), (unsigned long long)ino_old_1,
            json_quote(new_bid), (unsigned long long)st_new.st_ino,
            (unsigned long long)st_active_after_swap.st_ino);
    if (st_active_after_swap.st_ino != st_new.st_ino) {
        snprintf(errbuf, sizeof(errbuf),
                 "swap did not install new inode (got %llu want %llu)",
                 (unsigned long long)st_active_after_swap.st_ino,
                 (unsigned long long)st_new.st_ino);
        goto failed;
    }

    /* ---- record 1 completes AFTER the swap, via the old mapping ----- */
    int v1 = cal1(1);
    char bid1[128] = {0};
    if (executed_build_id((void *)cal1, bid1, sizeof(bid1)) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "could not resolve executed Build ID for record 1");
        goto failed;
    }
    rec_add(1, v1, bid1, 1);
    ev_addf("\"type\":\"record_complete\",\"record\":1,\"value\":%d,"
            "\"instance\":1,\"variant\":\"old\",\"build_id\":%s,"
            "\"started_before_swap\":true,\"completed_after_swap\":true,"
            "\"executed_mapping_is_old\":%s",
            v1, json_quote(bid1),
            strcmp(bid1, old_bid) == 0 ? "true" : "false");
    fprintf(stderr, "[sample] record 1 -> value=%d bid=%s (expect 101/%s)\n",
            v1, bid1, old_bid);
    if (v1 != 101 || strcmp(bid1, old_bid) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "anchor record 1 mismatch: value=%d build_id=%s "
                 "(expected 101/%s)", v1, bid1, old_bid);
        goto failed;
    }

    /* ---- genuine unload of old instance 1 ---------------------------- */
    do_unload((void **)&h1, 1, "old", old_bid, &st_old);
    if (maps_has_inode(st_old.st_dev, st_old.st_ino) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "old instance 1 mapping still present after dlclose");
        goto failed;
    }

    /* ---- instance 2: new library, record 2 completes first on new --- */
    struct stat st_active_new;
    if (stat(active, &st_active_new) != 0) {
        snprintf(errbuf, sizeof(errbuf), "stat active new failed: %s",
                 strerror(errno));
        goto failed;
    }
    h2 = do_load(active, "new", new_bid, &st_active_new);
    if (!h2) {
        snprintf(errbuf, sizeof(errbuf), "instance 2 (new) load failed");
        goto failed;
    }
    int (*cal2)(int) = (int (*)(int))dlsym(h2, "calibrate");
    if (!cal2) {
        snprintf(errbuf, sizeof(errbuf), "dlsym calibrate on instance 2 failed");
        goto failed;
    }
    int v2 = cal2(2);
    char bid2[128] = {0};
    if (executed_build_id((void *)cal2, bid2, sizeof(bid2)) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "could not resolve executed Build ID for record 2");
        goto failed;
    }
    rec_add(2, v2, bid2, 2);
    ev_addf("\"type\":\"record_complete\",\"record\":2,\"value\":%d,"
            "\"instance\":2,\"variant\":\"new\",\"build_id\":%s,"
            "\"first_completed_on_new_library\":true,"
            "\"executed_mapping_is_new\":%s",
            v2, json_quote(bid2),
            strcmp(bid2, new_bid) == 0 ? "true" : "false");
    fprintf(stderr, "[sample] record 2 -> value=%d bid=%s (expect 102/%s)\n",
            v2, bid2, new_bid);
    if (v2 != 102 || strcmp(bid2, new_bid) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "anchor record 2 mismatch: value=%d build_id=%s "
                 "(expected 102/%s)", v2, bid2, new_bid);
        goto failed;
    }

    /* ---- genuine unload of new instance 2 -------------------------- */
    do_unload((void **)&h2, 2, "new", new_bid, &st_active_new);
    if (maps_has_inode(st_active_new.st_dev, st_active_new.st_ino) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "new instance 2 mapping still present after dlclose");
        goto failed;
    }

    /* ---- restore the preserved OLD inode under the same name -------- */
    if (rename(old_keep, active) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "rename preserved old library back failed: %s",
                 strerror(errno));
        goto failed;
    }
    struct stat st_old_reload;
    if (stat(active, &st_old_reload) != 0) {
        snprintf(errbuf, sizeof(errbuf), "stat restored old failed: %s",
                 strerror(errno));
        goto failed;
    }
    ev_addf("\"type\":\"library_restore\",\"name\":%s,"
            "\"method\":\"rename_preserved_old_inode_back_to_active_path\","
            "\"active_path\":%s,\"variant\":\"old\",\"build_id\":%s,"
            "\"inode\":%llu,\"same_inode_as_load_instance_1\":%s,"
            "\"note\":\"old library was fully unloaded before this reload\"",
            json_quote(LIBRARY_BASENAME), json_quote(active),
            json_quote(old_bid),
            (unsigned long long)st_old_reload.st_ino,
            st_old_reload.st_ino == ino_old_1 ? "true" : "false");
    if (st_old_reload.st_ino != ino_old_1) {
        snprintf(errbuf, sizeof(errbuf),
                 "restored old inode %llu differs from instance-1 inode %llu",
                 (unsigned long long)st_old_reload.st_ino,
                 (unsigned long long)ino_old_1);
        goto failed;
    }

    /* ---- instance 3: old library reloaded after real unload --------- */
    h3 = do_load(active, "old", old_bid, &st_old_reload);
    if (!h3) {
        snprintf(errbuf, sizeof(errbuf), "instance 3 (old reload) load failed");
        goto failed;
    }
    int (*cal3)(int) = (int (*)(int))dlsym(h3, "calibrate");
    if (!cal3) {
        snprintf(errbuf, sizeof(errbuf), "dlsym calibrate on instance 3 failed");
        goto failed;
    }

    int completed = 2; /* records 1 and 2 already recorded */
    char bid3[128] = {0};
    for (int n = 3; n <= total; n++) {
        int v = cal3(n);
        char bid[128] = {0};
        if (executed_build_id((void *)cal3, bid, sizeof(bid)) != 0) {
            snprintf(errbuf, sizeof(errbuf),
                     "could not resolve executed Build ID for record %d", n);
            goto failed;
        }
        rec_add(n, v, bid, 3);
        completed++;

        if (n == 3) {
            snprintf(bid3, sizeof(bid3), "%s", bid);
            ev_addf("\"type\":\"record_complete\",\"record\":3,\"value\":%d,"
                    "\"instance\":3,\"variant\":\"old\",\"build_id\":%s,"
                    "\"loaded_after_real_unload_and_reload\":true,"
                    "\"same_build_id_as_record_1\":%s,"
                    "\"different_load_instance_from_record_1\":true",
                    v, json_quote(bid),
                    strcmp(bid, old_bid) == 0 ? "true" : "false");
            fprintf(stderr,
                    "[sample] record 3 -> value=%d bid=%s instance=3 "
                    "(expect 101/%s, instance differs from 1)\n",
                    v, bid, old_bid);
            if (v != 101 || strcmp(bid, old_bid) != 0) {
                snprintf(errbuf, sizeof(errbuf),
                         "anchor record 3 mismatch: value=%d build_id=%s "
                         "(expected 101/%s)", v, bid, old_bid);
                goto failed;
            }
        } else if (n == 1024 || n == 2048 || n == 3072 || n == total) {
            ev_addf("\"type\":\"batch_progress\",\"processed\":%d,"
                    "\"total_records\":%d,\"active_instance\":3,"
                    "\"active_variant\":\"old\"", n, total);
        }
    }

    if (completed != total) {
        snprintf(errbuf, sizeof(errbuf),
                 "batch completion count %d != total %d", completed, total);
        goto failed;
    }

    ev_addf("\"type\":\"batch_complete\",\"total_records\":%d,"
            "\"completed\":%d,\"failed\":0,"
            "\"all_records_processed_in_single_process\":true,"
            "\"pid\":%d", total, completed, getpid());

    /* ---- final unload of instance 3 -------------------------------- */
    do_unload((void **)&h3, 3, "old", old_bid, &st_old_reload);
    if (maps_has_inode(st_old_reload.st_dev, st_old_reload.st_ino) != 0) {
        snprintf(errbuf, sizeof(errbuf),
                 "old reload instance 3 mapping still present after dlclose");
        goto failed;
    }

    ev_addf("\"type\":\"run_complete\",\"status\":\"ok\"");

    /* ---------------- assemble the single JSON document ------------- */
    SB out = {0};
    sb_printf(&out, "{\n");
    sb_printf(&out, "  \"schema\": \"cal-diagnostic-sample/1\",\n");
    sb_printf(&out, "  \"ok\": true,\n");
    sb_printf(&out, "  \"run_id\": %s,\n", json_quote(run_id));
    sb_printf(&out, "  \"started_at\": %s,\n", json_quote(started));
    sb_printf(&out, "  \"pid\": %d,\n", getpid());
    sb_printf(&out, "  \"executable\": %s,\n", json_quote(exe_path));
    sb_printf(&out, "  \"library_name\": %s,\n", json_quote(LIBRARY_BASENAME));
    sb_printf(&out, "  \"total_records\": %d,\n", total);
    sb_printf(&out, "  \"completed\": %d,\n", g_record_count);
    sb_printf(&out, "  \"failed\": 0,\n");
    sb_printf(&out, "  \"build_ids\": {\"old\": %s, \"new\": %s},\n",
              json_quote(old_bid), json_quote(new_bid));
    sb_put(&out, "  \"instances\": {");
    for (int i = 0; i < g_instance_count; i++) {
        struct inst_info *ii = &g_instances[i];
        if (i)
            sb_put(&out, ",");
        sb_printf(&out,
                  "\"%d\": {\"instance\":%d,\"variant\":%s,\"build_id\":%s,"
                  "\"path\":%s,\"inode\":%llu,\"maps_verified\":%s}",
                  ii->no, ii->no, json_quote(ii->variant),
                  json_quote(ii->build_id), json_quote(ii->path),
                  (unsigned long long)ii->ino,
                  ii->maps_verified ? "true" : "false");
    }
    sb_put(&out, "},\n");
    sb_printf(&out, "  \"events\": [%s],\n", g_events.p ? g_events.p : "");
    sb_printf(&out, "  \"records\": [%s]\n", g_records.p ? g_records.p : "");
    sb_put(&out, "}\n");

    fputs(out.p, stdout);
    fflush(stdout);

    rm_rf(work);
    free(out.p);
    free(g_events.p);
    free(g_records.p);
    return 0;

failed:
    if (h1)
        dlclose(h1);
    if (h2)
        dlclose(h2);
    if (h3)
        dlclose(h3);
    fprintf(stderr, "[sample] FATAL: %s (work dir left at %s)\n",
            errbuf[0] ? errbuf : "unknown error", work);
    printf("{\"ok\":false,\"error\":%s,\"run_id\":%s}\n",
           json_quote(errbuf[0] ? errbuf : "sample scenario failed"),
           json_quote(run_id));
    fflush(stdout);
    /* Keep the work directory for post-mortem on failure. */
    free(g_events.p);
    free(g_records.p);
    return 1;
}
