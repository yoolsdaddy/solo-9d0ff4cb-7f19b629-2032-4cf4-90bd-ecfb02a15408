/*
 * cal.c - chromatic calibration algorithm library (the "algorithm library"
 * that was swapped in the sample batch).
 *
 * The SAME source is compiled twice with different compile definitions to
 * produce the two delivered versions.  Both versions are emitted under the
 * same file name / SONAME:
 *
 *   old version: -DCAL_VARIANT=1 -DCAL_VALUE=101  -> libcal.so (Build ID A)
 *   new version: -DCAL_VARIANT=2 -DCAL_VALUE=102  -> libcal.so (Build ID B)
 *
 * The calibration value is the deterministic output of the actually loaded
 * code version, which is exactly what the diagnostic report must attribute
 * via the ELF Build ID of the executed mapping.
 *
 * This file additionally exports the rounding-context API used by the
 * callback trial (native/trial.c):
 *
 *   - cal_round()      core rounding used by both versions;
 *   - cal_delegate()   old-library wrapper: force its own rounding DOWN,
 *                      call back into the newer version, then finish its
 *                      own computation under DOWN and restore the caller's
 *                      (workstation) setting.  A callback error is returned
 *                      verbatim (the wrapper never rewrites it).
 *
 * The "workstation" contract rounds 101.5 half-up -> 102.  The old library
 * deliberately switches to floor (down) before delegating, which is the
 * known source of the biased 101 reading when the callback shares the
 * old library's rounding context.
 */

#ifndef CAL_VARIANT
#define CAL_VARIANT 1
#endif

#ifndef CAL_VALUE
#define CAL_VALUE 101
#endif

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* ---- rounding contract ------------------------------------------------- */

#define CAL_ROUND_WORKSTATION 0 /* half-up:      101.5 -> 102 */
#define CAL_ROUND_DOWN        1 /* floor:        101.5 -> 101 */
#define CAL_ROUND_HALF_EVEN   2 /* banker's:  rejected by the algorithm */

#define CAL_OK                        0
#define CAL_ERR_HALF_EVEN_UNSUPPORTED (-2)
#define CAL_ERR_INVALID_ROUNDING      (-3)
#define CAL_ERR_INVALID_ARGUMENT      (-4)

/*
 * The exact message the newer version emits when asked to calibrate under
 * half-even (banker's) rounding.  The trial reports this string unchanged
 * so callers can verify the original error survived the old library's
 * wrapper.
 */
#define CAL_HALF_EVEN_ERROR_MESSAGE \
    "half-even (banker's) rounding is not supported by the " \
    "calibration algorithm; the workstation contract is half-up"

struct cal_round_ctx {
    int mode;
};

static void round_set_err(char *errbuf, size_t errcap, const char *msg)
{
    if (errbuf && errcap > 0)
        snprintf(errbuf, errcap, "%s", msg);
}

const char *cal_rounding_name(int mode)
{
    switch (mode) {
    case CAL_ROUND_WORKSTATION:
        return "half_up";
    case CAL_ROUND_DOWN:
        return "down";
    case CAL_ROUND_HALF_EVEN:
        return "half_even";
    default:
        return "invalid";
    }
}

/*
 * Core calibration rounding.
 *
 * Returns 0 and stores the integer reading in *out on success.  On failure
 * returns a negative code and fills errbuf.  Half-even is a valid IEEE
 * rounding mode but is NOT accepted by this calibration algorithm; the
 * error is genuine and must be surfaced to the caller as-is.
 */
int cal_round(double raw, const struct cal_round_ctx *ctx, int *out,
              char *errbuf, size_t errcap)
{
    if (!ctx || !out) {
        round_set_err(errbuf, errcap, "cal_round: null context or output");
        return CAL_ERR_INVALID_ARGUMENT;
    }

    switch (ctx->mode) {
    case CAL_ROUND_WORKSTATION:
        *out = (int)floor(raw + 0.5);
        return CAL_OK;
    case CAL_ROUND_DOWN:
        *out = (int)floor(raw);
        return CAL_OK;
    case CAL_ROUND_HALF_EVEN:
        round_set_err(errbuf, errcap, CAL_HALF_EVEN_ERROR_MESSAGE);
        return CAL_ERR_HALF_EVEN_UNSUPPORTED;
    default:
        round_set_err(errbuf, errcap, "unknown rounding mode");
        return CAL_ERR_INVALID_ROUNDING;
    }
}

/*
 * Callback signature used by the old-library wrapper.  The callback is
 * expected to be the newer version's cal_round() (or a trampoline that
 * executes it, optionally on an isolated thread).
 */
typedef int (*cal_callback_fn)(double raw, const struct cal_round_ctx *ctx,
                               int *out, char *errbuf, size_t errcap);

/*
 * Old-library delegation wrapper.
 *
 *   1. Remember the caller's (workstation) rounding setting.
 *   2. Force this library's own rounding to DOWN.
 *   3. Invoke the callback with cb_ctx.  When the callback shares this
 *      library's context (as-is trial), it observes DOWN and reads 101;
 *      when it runs in an isolated context, it observes its own setting
 *      (workstation -> 102).
 *   4. Finish the old library's own computation under DOWN -> 101.
 *   5. Restore the workstation setting so the next slice reads 102 again.
 *
 * The callback's return code and message are left untouched in
 * cb_err/cb_errbuf: the original error is preserved verbatim.
 *
 * Returns 0 when the wrapper's own wrap-up succeeded, otherwise the wrap-up
 * error code (the callback error is reported separately through cb_err).
 */
int cal_delegate(struct cal_round_ctx *own, double raw,
                 cal_callback_fn cb, struct cal_round_ctx *cb_ctx,
                 int *cb_out, int *cb_err,
                 char *cb_errbuf, size_t cb_errcap,
                 int *wrap_out, int *saved_mode_out)
{
    if (!own || !cb || !cb_ctx || !cb_out || !cb_err || !wrap_out) {
        round_set_err(cb_errbuf, cb_errcap,
                      "cal_delegate: null argument");
        if (cb_err)
            *cb_err = CAL_ERR_INVALID_ARGUMENT;
        return CAL_ERR_INVALID_ARGUMENT;
    }

    int saved = own->mode;
    if (saved_mode_out)
        *saved_mode_out = saved;

    /* The old library's known behaviour: switch to floor and delegate. */
    own->mode = CAL_ROUND_DOWN;

    *cb_err = cb(raw, cb_ctx, cb_out, cb_errbuf, cb_errcap);

    /* Continue the old library's own arithmetic under DOWN. */
    char wrap_err[128] = {0};
    int wrap_rc = cal_round(raw, own, wrap_out, wrap_err, sizeof(wrap_err));

    /* Always restore the workstation setting for the next slice, even when
     * the callback reported an error. */
    own->mode = saved;

    return wrap_rc;
}

/*
 * Original incident-facing entry points (unchanged).  The delivered batch
 * driver calls these once per record; each version returns its fixed
 * calibration result (old = 101, new = 102), matching the incident readings.
 */
int calibrate(int record_no)
{
    (void)record_no;
    return CAL_VALUE;
}

/* Machine-readable version tag cross-checked by the sample driver against
 * the directory it loaded the library from. */
int cal_variant(void)
{
    return CAL_VARIANT;
}

const char *cal_variant_name(void)
{
#if CAL_VARIANT == 2
    return "new-algorithm-v2";
#else
    return "old-algorithm-v1";
#endif
}

/* A small sanity helper so the driver can exercise more than one symbol. */
int cal_api_version(void)
{
    return 1;
}
