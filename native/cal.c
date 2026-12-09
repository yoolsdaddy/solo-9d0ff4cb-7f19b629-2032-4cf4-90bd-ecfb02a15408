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
 */

#ifndef CAL_VARIANT
#define CAL_VARIANT 1
#endif

#ifndef CAL_VALUE
#define CAL_VALUE 101
#endif

/*
 * Core calibration entry point.  The record number is accepted so the batch
 * driver can call it once per record; the delivered algorithm versions map
 * every record of that generation to their fixed calibration result
 * (old = 101, new = 102), matching the incident readings.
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
