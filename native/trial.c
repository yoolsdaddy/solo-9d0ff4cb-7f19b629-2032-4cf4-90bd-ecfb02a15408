/*
 * trial.c - callback-rounding trial driver (native/trial.c).
 *
 * The diagnostic service runs this self-delivered ELF once per trial request
 * (a fresh process).  It genuinely dlopen()s BOTH delivered versions of the
 * same-named libcal.so at the same time and uses their exported rounding API:
 *
 *   workstation contract : raw 101.5 rounds HALF-UP  -> 102
 *   old library bias     : switches its own context to DOWN before delegating
 *
 * Two isolation modes reproduce the two observations:
 *
 *   as_is (shared context):
 *       old library sets rounding DOWN, calls back into the NEW version
 *       through the SAME rounding context, so the callback actually rounds
 *       DOWN -> the whiteboard reads 101.
 *
 *   isolated (separate context + separate thread):
 *       the callback executes the NEW version on its own worker thread with
 *       its own workstation (HALF-UP) context -> 102;
 *       control returns to the OLD library which finishes its own calculation
 *       under DOWN -> 101;
 *       the old library then restores the workstation setting, so the next
 *       slice reads 102.
 *
 * The caller may also ask the callback to use half-even (banker's) rounding.
 * The new version reports a genuine error for that mode; in isolated mode the
 * old library preserves that error verbatim, still finishes its own wrap-up
 * under DOWN (101), and the next slice still reads 102.
 *
 * Emits exactly one JSON document on stdout.  Exit status 0 only when all
 * scenario checks passed.  Progress goes to stderr.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define LIBRARY_BASENAME "libcal.so"
#define TRIAL_RAW 101.5

/* Rounding modes / codes exported by native/cal.c. */
#define TRIAL_ROUND_HALF_UP   0
#define TRIAL_ROUND_DOWN      1
#define TRIAL_ROUND_HALF_EVEN 2
#define TRIAL_ERR_HALF_EVEN   (-2)

/*
 * Exact error text the NEW library returns for half-even.  Kept in sync
 * with native/cal.c; the trial checks it survived the old wrapper verbatim.
 */
#define HALF_EVEN_ERROR_MESSAGE \
    "half-even (banker's) rounding is not supported by the " \
    "calibration algorithm; the workstation contract is half-up"

struct cal_round_ctx {
    int mode;
};

typedef int (*cal_round_fn)(double raw, const struct cal_round_ctx *ctx,
                            int *out, char *errbuf, size_t errcap);
typedef int (*cal_delegate_fn)(struct cal_round_ctx *own, double raw,
                               cal_round_fn cb,
                               struct cal_round_ctx *cb_ctx,
                               int *cb_out, int *cb_err,
                               char *cb_errbuf, size_t cb_errcap,
                               int *wrap_out, int *saved_mode_out);
typedef int (*cal_variant_fn)(void);

/* ------------------------------------------------------------------ */
/* tiny string builder + JSON quoting                                  */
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
/* ELF Build ID from mapped PT_NOTE / file notes                       */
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

static int file_build_id(const char *path, char *hex, size_t hexsz)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ElfW(Ehdr) eh;
    if (pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh) ||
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
            (ssize_t)ph[i].p_filesz)
            if (build_id_from_notes(buf, ph[i].p_filesz, hex, hexsz) == 0)
                rc = 0;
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
};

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
        if (a >= start && a < start + p->p_memsz) {
            inside = 1;
            break;
        }
    }
    if (!inside)
        return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_NOTE)
            continue;
        const unsigned char *notes =
            (const unsigned char *)(base + p->p_vaddr);
        if (build_id_from_notes(notes, p->p_filesz, c->hex,
                                sizeof(c->hex)) == 0) {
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
/* /proc/self/maps presence check                                      */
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
        char *sp = strchr(p, ' ');
        if (!sp) continue;
        p = sp + 1;
        sp = strchr(p, ' ');
        if (!sp) continue;
        p = sp + 1;
        sp = strchr(p, ' ');
        if (!sp) continue;
        p = sp + 1;
        char *devtok = p;
        sp = strchr(p, ' ');
        if (!sp) continue;
        *sp = '\0';
        p = sp + 1;
        char *inotok = p;
        sp = strchr(p, ' ');
        if (!sp) continue;
        *sp = '\0';
        unsigned int maj = 0, min = 0;
        unsigned long long in = strtoull(inotok, NULL, 10);
        if (sscanf(devtok, "%x:%x", &maj, &min) == 2) {
            if (makedev(maj, min) == dev && (ino_t)in == ino) {
                found = 1;
                break;
            }
        }
    }
    fclose(f);
    return found;
}

/* ------------------------------------------------------------------ */
/* misc helpers                                                        */
/* ------------------------------------------------------------------ */
static long current_thread_id(void)
{
    return (long)syscall(SYS_gettid);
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

static const char *mode_name(int mode)
{
    return mode == TRIAL_ROUND_DOWN ? "down" :
           mode == TRIAL_ROUND_HALF_EVEN ? "half_even" : "half_up";
}

/* ------------------------------------------------------------------ */
/* callback plumbing: shared (as_is) or separate thread (isolated)     */
/* ------------------------------------------------------------------ */
static cal_round_fn g_target;          /* NEW version's cal_round */
static int g_isolate;                  /* 0 = shared ctx, 1 = worker thread */
static long g_worker_tid;              /* tid of the isolated callback thread */
static _Thread_local int t_seen_mode;  /* mode seen at callback entry */

struct cb_job {
    cal_round_fn fn;
    double raw;
    struct cal_round_ctx *ctx;
    int out;
    int err;
    char errbuf[256];
    int seen_mode;
    long thread_id;
};

static void *cb_worker(void *arg)
{
    struct cb_job *j = (struct cb_job *)arg;
    j->thread_id = current_thread_id();
    j->seen_mode = j->ctx ? j->ctx->mode : -1;
    j->err = j->fn(j->raw, j->ctx, &j->out, j->errbuf, sizeof(j->errbuf));
    return NULL;
}

/*
 * The old library calls this callback synchronously.  In as_is mode it runs
 * the NEW version inline, sharing whatever context the old library passed
 * (which it has just switched to DOWN).  In isolated mode it hands the call
 * to a worker thread with the separate callback context.
 */
static int cb_trampoline(double raw, const struct cal_round_ctx *ctx,
                         int *out, char *errbuf, size_t errcap)
{
    t_seen_mode = ctx ? ctx->mode : -1;

    if (!g_isolate)
        return g_target(raw, ctx, out, errbuf, errcap);

    struct cb_job j;
    memset(&j, 0, sizeof(j));
    j.fn = g_target;
    j.raw = raw;
    j.ctx = (struct cal_round_ctx *)ctx;
    pthread_t th;
    if (pthread_create(&th, NULL, cb_worker, &j) != 0) {
        if (errbuf && errcap)
            snprintf(errbuf, errcap, "could not create callback thread");
        return -1;
    }
    pthread_join(th, NULL);
    g_worker_tid = j.thread_id;
    if (out)
        *out = j.out;
    if (errbuf && errcap && j.errbuf[0])
        snprintf(errbuf, errcap, "%s", j.errbuf);
    return j.err;
}

/* ------------------------------------------------------------------ */
/* trial report                                                        */
/* ------------------------------------------------------------------ */
struct lib_info {
    const char *variant;
    int variant_no;
    char path[PATH_MAX];
    char file_bid[128];
    char exec_bid[128];
    ino_t ino;
    dev_t dev;
    int maps_present;
    void *handle;
    int (*variant_fn)(void);
};

static int describe_lib(struct lib_info *li, const char *path,
                        const char *variant, int variant_no)
{
    memset(li, 0, sizeof(*li));
    li->variant = variant;
    li->variant_no = variant_no;
    snprintf(li->path, sizeof(li->path), "%s", path);

    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    li->ino = st.st_ino;
    li->dev = st.st_dev;

    li->handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!li->handle)
        return -1;
    li->maps_present = maps_has_inode(st.st_dev, st.st_ino);

    if (file_build_id(path, li->file_bid, sizeof(li->file_bid)) != 0)
        return -1;
    li->variant_fn = (int (*)(void))dlsym(li->handle, "cal_variant");
    if (!li->variant_fn || li->variant_fn() != variant_no)
        return -1;
    return 0;
}

static void segment_json(SB *b, const char *name, const char *library,
                         int variant, const char *build_id, int mode,
                         double raw, int has_reading, int reading,
                         const char *error, long tid, const char *role)
{
    char *qname = json_quote(name);
    char *qlib = json_quote(library);
    char *qbid = json_quote(build_id ? build_id : "");
    char *qerr = error ? json_quote(error) : NULL;
    char *qrole = json_quote(role);
    sb_printf(b,
              "{\"segment\":%s,\"executed_library\":%s,\"variant\":%d,"
              "\"build_id\":%s,\"rounding_mode\":\"%s\",\"raw\":%.1f,"
              "\"reading\":",
              qname, qlib, variant, qbid, mode_name(mode), raw);
    if (has_reading)
        sb_printf(b, "%d", reading);
    else
        sb_put(b, "null");
    sb_printf(b, ",\"error\":%s,\"thread_id\":%ld,\"thread_role\":%s}",
              qerr ? qerr : "null", tid, qrole);
    free(qname); free(qlib); free(qbid); free(qrole);
    if (qerr) free(qerr);
}

int main(int argc, char **argv)
{
    const char *mode_arg = "as_is";
    const char *cb_round_arg = "inherit";
    const char *lib_root_arg = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc)
            mode_arg = argv[++i];
        else if (!strcmp(argv[i], "--callback-rounding") && i + 1 < argc)
            cb_round_arg = argv[++i];
        else if (!strcmp(argv[i], "--lib-root") && i + 1 < argc)
            lib_root_arg = argv[++i];
    }

    int as_is = (!strcmp(mode_arg, "as_is") || !strcmp(mode_arg, "as-is") ||
                 !strcmp(mode_arg, "asis") || !strcmp(mode_arg, "shared"));
    int isolated = (!strcmp(mode_arg, "isolated") || !strcmp(mode_arg, "iso") ||
                    !strcmp(mode_arg, "separate"));
    if (!as_is && !isolated) {
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("--mode must be as_is or isolated"));
        return 2;
    }

    int cb_mode;
    if (!strcmp(cb_round_arg, "inherit") || !strcmp(cb_round_arg, "default"))
        cb_mode = TRIAL_ROUND_HALF_UP; /* effective default for isolated */
    else if (!strcmp(cb_round_arg, "half_up") ||
             !strcmp(cb_round_arg, "half-up") ||
             !strcmp(cb_round_arg, "workstation") ||
             !strcmp(cb_round_arg, "up"))
        cb_mode = TRIAL_ROUND_HALF_UP;
    else if (!strcmp(cb_round_arg, "half_even") ||
             !strcmp(cb_round_arg, "half-even") ||
             !strcmp(cb_round_arg, "bankers") ||
             !strcmp(cb_round_arg, "even"))
        cb_mode = TRIAL_ROUND_HALF_EVEN;
    else {
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("--callback-rounding must be inherit, half_up or half_even"));
        return 2;
    }

    if (as_is && cb_mode == TRIAL_ROUND_HALF_EVEN) {
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("half_even callback rounding requires --mode isolated: "
                          "as_is shares the old library's rounding context"));
        return 2;
    }

    char lib_root[PATH_MAX + 64];
    if (lib_root_arg)
        snprintf(lib_root, sizeof(lib_root), "%s", lib_root_arg);
    else
        resolve_lib_root(lib_root, sizeof(lib_root));

    char old_path[PATH_MAX + 128], new_path[PATH_MAX + 128];
    snprintf(old_path, sizeof(old_path), "%s/old/%s", lib_root, LIBRARY_BASENAME);
    snprintf(new_path, sizeof(new_path), "%s/new/%s", lib_root, LIBRARY_BASENAME);

    struct lib_info old_lib, new_lib;
    if (describe_lib(&old_lib, old_path, "old", 1) != 0 ||
        describe_lib(&new_lib, new_path, "new", 2) != 0) {
        fprintf(stderr, "[trial] failed to load both library versions "
                        "(old=%s new=%s): %s\n", old_path, new_path, dlerror());
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("could not load both library versions"));
        return 2;
    }
    if (strcmp(old_lib.file_bid, new_lib.file_bid) == 0) {
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("old and new libraries share one Build ID"));
        return 2;
    }

    cal_delegate_fn old_delegate =
        (cal_delegate_fn)dlsym(old_lib.handle, "cal_delegate");
    cal_round_fn old_round = (cal_round_fn)dlsym(old_lib.handle, "cal_round");
    g_target = (cal_round_fn)dlsym(new_lib.handle, "cal_round");
    if (!old_delegate || !old_round || !g_target) {
        printf("{\"ok\":false,\"error\":%s}\n",
               json_quote("rounding API symbols missing from a library"));
        return 2;
    }
    executed_build_id((void *)old_delegate, old_lib.exec_bid,
                      sizeof(old_lib.exec_bid));
    executed_build_id((void *)old_round, old_lib.exec_bid,
                      sizeof(old_lib.exec_bid));
    executed_build_id((void *)g_target, new_lib.exec_bid,
                      sizeof(new_lib.exec_bid));

    srand((unsigned)time(NULL) ^ (unsigned)getpid() ^
          (unsigned)(uintptr_t)argv);
    char run_id[128];
    snprintf(run_id, sizeof(run_id), "caltrial-%ld-%d-%06x",
             (long)time(NULL), getpid(), (unsigned)(rand() & 0xffffff));
    char started[64];
    now_iso(started, sizeof(started));
    char exe_path[PATH_MAX] = "unknown";
    ssize_t er = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (er > 0)
        exe_path[er] = '\0';

    long main_tid = current_thread_id();
    g_isolate = isolated;
    g_worker_tid = main_tid;

    /* Workstation context (HALF-UP).  In as_is mode this single context is
     * shared by the old library and the callback: the old library flips it
     * to DOWN before delegating, which is exactly the observed bias. */
    struct cal_round_ctx workstation_ctx = { TRIAL_ROUND_HALF_UP };
    struct cal_round_ctx iso_ctx = { cb_mode };

    int cb_out = 0, cb_err = 0;
    char cb_errbuf[256] = {0};
    int wrap_out = 0, saved_mode = -1;
    int wrap_rc;

    long cb_seen_mode;
    long cb_tid;

    if (as_is) {
        wrap_rc = old_delegate(&workstation_ctx, TRIAL_RAW,
                               cb_trampoline, &workstation_ctx,
                               &cb_out, &cb_err,
                               cb_errbuf, sizeof(cb_errbuf),
                               &wrap_out, &saved_mode);
        cb_seen_mode = t_seen_mode;
        cb_tid = main_tid;
    } else {
        wrap_rc = old_delegate(&workstation_ctx, TRIAL_RAW,
                               cb_trampoline, &iso_ctx,
                               &cb_out, &cb_err,
                               cb_errbuf, sizeof(cb_errbuf),
                               &wrap_out, &saved_mode);
        cb_seen_mode = iso_ctx.mode;
        /* The real callback executed on the worker thread; its tid was
         * captured at entry into cb_worker and published by the trampoline. */
        cb_tid = g_worker_tid;
    }

    /* Next slice: the old library has restored the workstation setting. */
    int next_mode_before = workstation_ctx.mode;
    int next_out = 0;
    char next_err[128] = {0};
    int next_rc = old_round(TRIAL_RAW, &workstation_ctx, &next_out,
                            next_err, sizeof(next_err));

    /* ---- checks ---------------------------------------------------- */
    int checks[16];
    const char *check_names[16];
    int nchecks = 0;
#define CHECK(cond, label) do { check_names[nchecks] = label; \
                                checks[nchecks++] = (cond) ? 1 : 0; } while (0)

    CHECK(cb_seen_mode == (as_is ? TRIAL_ROUND_DOWN : cb_mode),
          "callback_saw_expected_rounding_mode");
    CHECK(workstation_ctx.mode == TRIAL_ROUND_HALF_UP,
          "workstation_rounding_restored_after_delegate");
    CHECK(saved_mode == TRIAL_ROUND_HALF_UP,
          "old_library_saved_workstation_rounding");
    CHECK(next_rc == 0 && next_out == 102,
          "next_slice_reads_102_under_workstation_half_up");
    CHECK(next_mode_before == TRIAL_ROUND_HALF_UP,
          "next_slice_ran_under_half_up");

    int callback_error_preserved = 0;
    if (as_is) {
        CHECK(cb_err == 0, "as_is_callback_reports_no_error");
        CHECK(cb_out == 101, "as_is_callback_reads_101");
        CHECK(cb_tid == main_tid, "as_is_callback_ran_on_main_thread");
        CHECK(cb_seen_mode == TRIAL_ROUND_DOWN,
              "as_is_callback_saw_old_library_down_rounding");
    } else if (cb_mode == TRIAL_ROUND_HALF_EVEN) {
        CHECK(cb_err == TRIAL_ERR_HALF_EVEN,
              "half_even_callback_reports_original_error_code");
        callback_error_preserved =
            (cb_errbuf[0] != '\0' &&
             strcmp(cb_errbuf, HALF_EVEN_ERROR_MESSAGE) == 0);
        CHECK(callback_error_preserved,
              "half_even_callback_error_message_preserved_verbatim");
        CHECK(cb_tid != main_tid, "half_even_callback_ran_on_separate_thread");
    } else {
        CHECK(cb_err == 0, "isolated_callback_reports_no_error");
        CHECK(cb_out == 102, "isolated_callback_reads_102");
        CHECK(cb_tid != main_tid, "isolated_callback_ran_on_separate_thread");
    }
    CHECK(wrap_rc == 0 && wrap_out == 101,
          "old_library_wraps_up_under_down_rounding_to_101");
#undef CHECK

    int all_ok = 1;
    for (int i = 0; i < nchecks; i++)
        if (!checks[i]) all_ok = 0;

    /* ---- emit JSON ------------------------------------------------- */
    SB out = {0};
    char *qrun = json_quote(run_id);
    char *qstarted = json_quote(started);
    char *qexe = json_quote(exe_path);
    char *qlibroot = json_quote(lib_root);
    char *qmode = json_quote(as_is ? "as_is" : "isolated");
    char *qreq = json_quote(cb_round_arg);
    char *qop = json_quote(old_path);
    char *qnp = json_quote(new_path);
    char *qofb = json_quote(old_lib.file_bid);
    char *qoeb = json_quote(old_lib.exec_bid);
    char *qnfb = json_quote(new_lib.file_bid);
    char *qneb = json_quote(new_lib.exec_bid);
    char *qcb_err = (cb_err != 0 && cb_errbuf[0]) ? json_quote(cb_errbuf) : NULL;
    char *qnext_err = next_rc != 0 ? json_quote(next_err) : NULL;

    sb_printf(&out, "{\n");
    sb_printf(&out, "  \"schema\": \"cal-trial/1\",\n");
    sb_printf(&out, "  \"ok\": %s,\n", all_ok ? "true" : "false");
    sb_printf(&out, "  \"run_id\": %s,\n", qrun);
    sb_printf(&out, "  \"started_at\": %s,\n", qstarted);
    sb_printf(&out, "  \"pid\": %d,\n", getpid());
    sb_printf(&out, "  \"executable\": %s,\n", qexe);
    sb_printf(&out, "  \"lib_root\": %s,\n", qlibroot);
    sb_printf(&out, "  \"mode\": %s,\n", qmode);
    sb_printf(&out, "  \"isolated\": %s,\n", isolated ? "true" : "false");
    sb_printf(&out, "  \"callback_rounding_requested\": %s,\n", qreq);
    sb_printf(&out, "  \"raw_value\": %.1f,\n", TRIAL_RAW);
    sb_printf(&out, "  \"workstation_rounding\":\"half_up\",\n");
    sb_printf(&out, "  \"old_rounding_mode_during_delegate\":\"down\",\n");
    sb_printf(&out, "  \"old_rounding_mode_restored\":\"%s\",\n",
              mode_name(workstation_ctx.mode));
    sb_printf(&out, "  \"threads\": {\"process_pid\":%d,\"main_thread_id\":%ld,"
              "\"callback_thread_id\":%ld,\"callback_on_main_thread\":%s,"
              "\"callback_on_separate_thread\":%s},\n",
              getpid(), main_tid, cb_tid,
              cb_tid == main_tid ? "true" : "false",
              cb_tid != main_tid ? "true" : "false");
    sb_printf(&out, "  \"libraries\": {\"old\": {\"variant\":\"old\","
              "\"variant_no\":1,\"path\":%s,\"file_build_id\":%s,"
              "\"executed_build_id\":%s,\"inode\":%llu,\"maps_mapping_present\":%s},"
              "\"new\": {\"variant\":\"new\",\"variant_no\":2,\"path\":%s,"
              "\"file_build_id\":%s,\"executed_build_id\":%s,\"inode\":%llu,"
              "\"maps_mapping_present\":%s}},\n",
              qop, qofb, qoeb, (unsigned long long)old_lib.ino,
              old_lib.maps_present == 1 ? "true" : "false",
              qnp, qnfb, qneb, (unsigned long long)new_lib.ino,
              new_lib.maps_present == 1 ? "true" : "false");

    /* Each segment records the library that executed it, the Build ID of
     * that executed mapping, the rounding mode that was actually in force,
     * the measured reading (or null on error), and the real thread id. */
    sb_put(&out, "  \"segments\": [");
    if (as_is) {
        /* Shared context: the callback observed the old library's DOWN
         * switch and really rounded 101.5 down to 101. */
        segment_json(&out, "callback", "new", 2,
                     new_lib.exec_bid[0] ? new_lib.exec_bid : new_lib.file_bid,
                     TRIAL_ROUND_DOWN, TRIAL_RAW,
                     cb_err == 0, cb_out, cb_err != 0 ? cb_errbuf : NULL,
                     cb_tid, "main");
    } else {
        /* Separated context: the callback ran the new library on its own
         * workstation HALF-UP context (raw 101.5 -> 102), or under HALF-EVEN
         * where it genuinely errored (no reading). */
        segment_json(&out, "callback", "new", 2,
                     new_lib.exec_bid[0] ? new_lib.exec_bid : new_lib.file_bid,
                     cb_mode, TRIAL_RAW,
                     cb_err == 0, cb_out, cb_err != 0 ? cb_errbuf : NULL,
                     cb_tid, "isolated_callback");
    }
    sb_put(&out, ",");
    segment_json(&out, "old_wrap_up", "old", 1,
                 old_lib.exec_bid[0] ? old_lib.exec_bid : old_lib.file_bid,
                 TRIAL_ROUND_DOWN, TRIAL_RAW,
                 wrap_rc == 0, wrap_out, wrap_rc != 0 ? "wrap-up failed" : NULL,
                 main_tid, "main");
    sb_put(&out, ",");
    segment_json(&out, "next_slice", "old", 1,
                 old_lib.exec_bid[0] ? old_lib.exec_bid : old_lib.file_bid,
                 next_mode_before, TRIAL_RAW,
                 next_rc == 0, next_out, next_rc != 0 ? next_err : NULL,
                 main_tid, "main");
    sb_put(&out, "],\n");

    sb_printf(&out, "  \"whiteboard\": {\"reading\":");
    if (cb_err == 0)
        sb_printf(&out, "%d", cb_out);
    else
        sb_put(&out, "null");
    sb_printf(&out, ",\"shows_error\":%s,\"error\":%s,"
              "\"rounding_mode_seen_by_callback\":\"%s\","
              "\"source\":\"callback_return\"},\n",
              cb_err != 0 ? "true" : "false",
              qcb_err ? qcb_err : "null",
              mode_name((int)cb_seen_mode));
    sb_printf(&out, "  \"workstation_next_slice_reading\": %d,\n", next_out);
    sb_printf(&out, "  \"callback_error\": %s,\n",
              qcb_err ? qcb_err : "null");
    sb_printf(&out, "  \"callback_error_code\": %d,\n", cb_err);
    sb_printf(&out, "  \"callback_error_preserved\": %s,\n",
              cb_err != 0 ? (callback_error_preserved ? "true" : "false")
                          : "null");
    sb_printf(&out, "  \"old_wrap_up_reading\": %d,\n", wrap_out);
    sb_printf(&out, "  \"next_slice_reading\": %d,\n", next_out);
    sb_printf(&out, "  \"checks\": {");
    for (int i = 0; i < nchecks; i++) {
        char *qlabel = json_quote(check_names[i]);
        sb_printf(&out, "%s%s: %s", i ? "," : "", qlabel,
                  checks[i] ? "true" : "false");
        free(qlabel);
    }
    sb_put(&out, "},\n");
    sb_printf(&out, "  \"all_checks_passed\": %s\n", all_ok ? "true" : "false");
    sb_put(&out, "}\n");

    fputs(out.p, stdout);
    fflush(stdout);

    fprintf(stderr, "[trial] mode=%s cb_rounding=%s cb=%d (mode=%s, tid=%ld) "
            "wrap=%d next=%d all_ok=%d\n",
            as_is ? "as_is" : "isolated", cb_round_arg,
            cb_err == 0 ? cb_out : -1, mode_name((int)cb_seen_mode), cb_tid,
            wrap_out, next_out, all_ok);

    dlclose(new_lib.handle);
    dlclose(old_lib.handle);
    free(out.p); free(qrun); free(qstarted); free(qexe); free(qlibroot);
    free(qmode); free(qreq); free(qop); free(qnp); free(qofb); free(qoeb);
    free(qnfb); free(qneb);
    if (qcb_err) free(qcb_err);
    if (qnext_err) free(qnext_err);
    return all_ok ? 0 : 1;
}
