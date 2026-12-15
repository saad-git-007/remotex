/*
 * RemoteX: tests for the VA-API entrypoint probe, driven by a fake driver.
 * Covers the HEVC low-power constant-QP rule: on Intel's iHD driver that
 * combination is never picked, but the regular entrypoint still is.
 */
#include "../src/encoder/tr_vaapi_device.c"

#include <stdio.h>
#include <stdlib.h>

static int failures = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                    #cond);                                                   \
            failures++;                                                       \
        }                                                                     \
    } while (0)

/* The fake driver: one profile, and up to two entrypoints with their rate
 * control bits (0 = entrypoint not offered). */
static uint32_t fake_lp_rc;
static uint32_t fake_slice_rc;

static int fake_max_profiles(VADisplay dpy) {
    (void)dpy;
    return 4;
}

static VAStatus fake_query_profiles(VADisplay dpy, VAProfile *list, int *n) {
    (void)dpy;
    list[0] = VAProfileHEVCMain;
    *n = 1;
    return VA_STATUS_SUCCESS;
}

static int fake_max_entrypoints(VADisplay dpy) {
    (void)dpy;
    return 4;
}

static VAStatus fake_query_entrypoints(VADisplay dpy, VAProfile profile,
                                       VAEntrypoint *list, int *n) {
    (void)dpy;
    (void)profile;
    *n = 0;
    if (fake_lp_rc) list[(*n)++] = VAEntrypointEncSliceLP;
    if (fake_slice_rc) list[(*n)++] = VAEntrypointEncSlice;
    return VA_STATUS_SUCCESS;
}

static VAStatus fake_get_attributes(VADisplay dpy, VAProfile profile, VAEntrypoint ep,
                                    VAConfigAttrib *attribs, int n) {
    (void)dpy;
    (void)profile;
    for (int i = 0; i < n; i++) {
        switch (attribs[i].type) {
        case VAConfigAttribRTFormat:
            attribs[i].value = VA_RT_FORMAT_YUV420;
            break;
        case VAConfigAttribRateControl:
            attribs[i].value = ep == VAEntrypointEncSliceLP ? fake_lp_rc : fake_slice_rc;
            break;
        default:
            attribs[i].value = 0;
            break;
        }
    }
    return VA_STATUS_SUCCESS;
}

static vaapi_libs_t fake_libs(void) {
    vaapi_libs_t l;
    memset(&l, 0, sizeof(l));
    l.vaMaxNumProfiles = fake_max_profiles;
    l.vaQueryConfigProfiles = fake_query_profiles;
    l.vaMaxNumEntrypoints = fake_max_entrypoints;
    l.vaQueryConfigEntrypoints = fake_query_entrypoints;
    l.vaGetConfigAttributes = fake_get_attributes;
    return l;
}

typedef struct {
    bool ok;
    bool skipped;
    VAEntrypoint ep;
    uint32_t rc;
} probe_result_t;

static probe_result_t probe(uint32_t lp_rc, uint32_t slice_rc, bool skip_lp_cqp) {
    fake_lp_rc = lp_rc;
    fake_slice_rc = slice_rc;
    vaapi_libs_t l = fake_libs();
    probe_result_t r = { false, false, 0, 0 };
    uint32_t packed = 0;
    r.ok = probe_profile_entrypoint(&l, (VADisplay)&l, VAProfileHEVCMain, skip_lp_cqp,
                                    &r.ep, &r.rc, &packed, &r.skipped);
    return r;
}

static void test_probe(void) {
    probe_result_t r;

    /* The bug the review found: LP and the regular entrypoint both offer only
     * CQP. The regular one must be picked instead of dropping the GPU. */
    r = probe(VA_RC_CQP, VA_RC_CQP, true);
    CHECK(r.ok && r.ep == VAEntrypointEncSlice && r.rc == VA_RC_CQP);
    CHECK(r.skipped);

    /* Only LP + CQP (HuC-less Tiger Lake): nothing usable for HEVC. */
    r = probe(VA_RC_CQP, 0, true);
    CHECK(!r.ok);
    CHECK(r.skipped);

    /* Without the rule (other drivers, or REMOTEX_FORCE_HEVC=1): old choice. */
    r = probe(VA_RC_CQP, 0, false);
    CHECK(r.ok && r.ep == VAEntrypointEncSliceLP && r.rc == VA_RC_CQP);
    CHECK(!r.skipped);
    r = probe(VA_RC_CQP, VA_RC_CQP, false);
    CHECK(r.ok && r.ep == VAEntrypointEncSliceLP && r.rc == VA_RC_CQP);

    /* LP with bitrate control is unaffected. */
    r = probe(VA_RC_CQP | VA_RC_CBR | VA_RC_VBR, 0, true);
    CHECK(r.ok && r.ep == VAEntrypointEncSliceLP && r.rc == VA_RC_VBR);
    CHECK(!r.skipped);

    /* A regular entrypoint with VBR wins either way. */
    r = probe(VA_RC_CQP, VA_RC_VBR, true);
    CHECK(r.ok && r.ep == VAEntrypointEncSlice && r.rc == VA_RC_VBR);
    r = probe(VA_RC_CQP, VA_RC_VBR, false);
    CHECK(r.ok && r.ep == VAEntrypointEncSlice && r.rc == VA_RC_VBR);
}

static void test_vendor_rule(void) {
    unsetenv("REMOTEX_FORCE_HEVC");
    CHECK(hevc_skip_lp_cqp("Intel iHD driver for Intel(R) Gen Graphics - 22.3.1 ()"));
    CHECK(hevc_skip_lp_cqp("Intel iHD driver for Intel(R) Gen Graphics - 24.1.0 ()"));
    CHECK(!hevc_skip_lp_cqp("Intel i965 driver for Intel(R) Kaby Lake - 2.4.1"));
    CHECK(!hevc_skip_lp_cqp("Mesa Gallium driver 24.0.9 for AMD Radeon Vega M GH Graphics"));
    CHECK(!hevc_skip_lp_cqp(NULL));

    setenv("REMOTEX_FORCE_HEVC", "1", 1);
    CHECK(!hevc_skip_lp_cqp("Intel iHD driver for Intel(R) Gen Graphics - 22.3.1 ()"));
    setenv("REMOTEX_FORCE_HEVC", "0", 1);
    CHECK(hevc_skip_lp_cqp("Intel iHD driver for Intel(R) Gen Graphics - 22.3.1 ()"));
    unsetenv("REMOTEX_FORCE_HEVC");
}

int main(void) {
    test_probe();
    test_vendor_rule();
    if (failures) {
        fprintf(stderr, "test_vaapi_probe: %d check(s) failed\n", failures);
        return 1;
    }
    printf("test_vaapi_probe: all checks passed\n");
    return 0;
}
