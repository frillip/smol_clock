/*
 * sync/osc_k.c: the oscillator's temperature coefficient learnt from the
 * loop's 10-min blocks. The fit against synthetic blocks of a known k
 * (drift, noise, correlated noise), the gates (range, a one-way ramp, the
 * error, a gap, a short block, the limit), the combination (first alone,
 * 1/n to 8, the step limit), a setting by hand, forgetting, the arithmetic
 * every use of k goes through, and what is reported as changed.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../sync/osc_k.h"
#include "../../timing/timing_config.h"

static int failures, checks;
#define CHECK(cond)                                          \
    do                                                       \
    {                                                        \
        checks++;                                            \
        if (!(cond))                                         \
        {                                                    \
            failures++;                                      \
            printf("  FAIL line %d: %s\n", __LINE__, #cond); \
        }                                                    \
    } while (0)

#define RING 72U

static OscKBlock ring[RING];
static uint32_t lcg = 12345U;

static double noise(void)
{
    // Uniform -1..1, repeatable.
    lcg = lcg * 1103515245U + 12345U;
    return ((double)((lcg >> 8) & 0xFFFFU) / 32768.0) - 1.0;
}

static int32_t ppb_q16(double ppb)
{
    double q16 = ppb * (double)TIMING_NOMINAL_TICKS * 65536.0 / 1e9;

    return (int32_t)(q16 < 0 ? q16 - 0.5 : q16 + 0.5);
}

typedef struct
{
    double k;          // ppb/C
    double drift;      // ppb/h
    double amplitude;  // C, of a 24 h cycle
    double ramp;       // C/h, one way
    double noise;      // ppb, white
    double walk;       // ppb, a random walk's step a block (correlated)
    uint32_t gap_at;   // a gap before this block (0: none)
    uint32_t gap;      // ... of so many epochs
    uint32_t long_at;  // this block took 700 epochs (0: none)
    double wave;       // ppb, a 3 h wave: smooth, so neighbouring blocks err together
} Scene;

// count blocks into the ring from index first, 10 min apart.
static void fill(const Scene *scene, uint8_t first, uint8_t count)
{
    double walk = 0;
    uint32_t close = 1000000U;
    uint8_t i;

    for (i = 0; i < count; i++)
    {
        OscKBlock *block = &ring[(first + i) % RING];
        double hours = i / 6.0;
        double c = 32.0 + scene->amplitude * sin(2 * 3.14159265 * hours / 24.0) + scene->ramp * hours;
        double f = -2000.0 + scene->k * (c - 30.0) + scene->drift * hours + scene->noise * noise() +
                   walk + scene->wave * sin(2 * 3.14159265 * hours / 3.0);

        walk += scene->walk * noise();
        block->span = (uint16_t)(scene->long_at != 0U && i == scene->long_at ? 700U : 600U);
        close += block->span + (scene->gap_at != 0U && i == scene->gap_at ? scene->gap : 0U);
        block->close = close;
        block->centic = (int16_t)lround(c * 100.0);
        block->offset_q16 = ppb_q16(f);
    }
}

static const Scene quiet = {+6.0, 0.3, 3.0, 0.0, 2.0, 0.0, 0, 0, 0, 0.0};

static void test_fit(void)
{
    Scene scene = quiet;
    OscKFit fit;

    printf("the fit\n");
    // A known k with drift and white noise, 12 h of a 24 h cycle: within 0.3.
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_OK);
    printf("  k +6.0: %+ld/10 +/- %ld/10, range %ld\n", (long)fit.k_x10, (long)fit.se_x10,
           (long)fit.range_centic);
    CHECK(fit.k_x10 >= 57 && fit.k_x10 <= 63);
    CHECK(fit.se_x10 > 0 && fit.se_x10 <= 10);
    // ... negative, and the ring read from another starting place.
    scene.k = -19.0;
    fill(&scene, 50, RING);
    CHECK(osc_k_fit(ring, RING, 50, RING, &fit) == OSC_K_FIT_OK);
    CHECK(fit.k_x10 >= -193 && fit.k_x10 <= -187);
    // The drift is not taken for temperature: 3 ppb/h, the same k.
    scene = quiet;
    scene.drift = 3.0;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_OK && fit.k_x10 >= 57 &&
          fit.k_x10 <= 63);
    // Correlated noise widens the error: the same white noise plus a walk.
    {
        int32_t white;

        scene = quiet;
        fill(&scene, 0, RING);
        (void)osc_k_fit(ring, RING, 0, RING, &fit);
        white = fit.se_x10;
        scene.walk = 3.0;
        fill(&scene, 0, RING);
        (void)osc_k_fit(ring, RING, 0, RING, &fit);
        printf("  error white %ld/10, with a walk %ld/10\n", (long)white, (long)fit.se_x10);
        CHECK(fit.se_x10 > 2 * white);
    }
    // The widening itself: residuals of the same size, white or a smooth
    // wave (each block's like its neighbour's): the wave's error several
    // times the white's.
    {
        int32_t white;

        scene = quiet;
        scene.noise = 3.0; // uniform +/-3: RMS 1.73 ppb
        fill(&scene, 0, RING);
        (void)osc_k_fit(ring, RING, 0, RING, &fit);
        white = fit.se_x10;
        scene.noise = 0.0;
        scene.wave = 2.45; // RMS 1.73 ppb
        fill(&scene, 0, RING);
        (void)osc_k_fit(ring, RING, 0, RING, &fit);
        printf("  error white %ld/10, a wave of the same size %ld/10\n", (long)white,
               (long)fit.se_x10);
        CHECK(fit.se_x10 >= 3 * white && fit.se_x10 >= 3);
    }
}

static void test_gates(void)
{
    Scene scene = quiet;
    OscKFit fit;

    printf("the gates\n");
    // Under 2 C of range.
    scene.amplitude = 0.7;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_RANGE && fit.range_centic < 200);
    // A one-way ramp of 3 C: no fall.
    scene = quiet;
    scene.amplitude = 0;
    scene.ramp = 0.25;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_TURN && fit.fall_centic < 100);
    // Noise the error cannot pass.
    scene = quiet;
    scene.noise = 60.0;
    scene.walk = 10.0;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_SE && fit.se_x10 > OSC_K_MAX_SE_X10);
    // A gap of 31 min between blocks; 30 min passes.
    scene = quiet;
    scene.gap_at = 30;
    scene.gap = OSC_K_MAX_GAP_EPOCHS + 60U;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_GAP);
    scene.gap = OSC_K_MAX_GAP_EPOCHS;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_OK);
    // A block short of 90 % of its epochs.
    scene = quiet;
    scene.long_at = 40;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_GAP);
    // Beyond 200 ppb/C.
    scene = quiet;
    scene.k = 250.0;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_LIMIT && fit.k_x10 > OSC_K_LIMIT_X10);
    // Too few blocks, and one temperature throughout.
    CHECK(osc_k_fit(ring, RING, 0, 3, &fit) == OSC_K_FIT_SINGULAR);
    scene = quiet;
    scene.amplitude = 0;
    fill(&scene, 0, RING);
    CHECK(osc_k_fit(ring, RING, 0, RING, &fit) == OSC_K_FIT_SINGULAR);
}

static void test_combine(void)
{
    const OscKState *s = osc_k_state();
    int32_t before;
    int32_t old_x10;
    int32_t new_x10;

    printf("combining\n");
    osc_k_init();
    CHECK(s->n == 0U && osc_k_x10() == 0 && osc_k_e_ppb_per_c() == OSC_K_E_UNKNOWN);
    CHECK(!osc_k_take_change(&old_x10, &new_x10));
    // The first alone.
    osc_k_accept(60, true, 1000U);
    CHECK(osc_k_x10() == 60 && s->n == 1U && s->source == OSC_K_LEARNT && s->utc == 1000U);
    CHECK(osc_k_e_ppb_per_c() == OSC_K_E_FEW);
    CHECK(osc_k_take_change(&old_x10, &new_x10) && old_x10 == 0 && new_x10 == 60);
    CHECK(!osc_k_take_change(&old_x10, &new_x10));
    // Then 1/n: (80 - 60) / 2.
    osc_k_accept(80, false, 0U);
    CHECK(osc_k_x10() == 70 && s->n == 2U && s->utc == 0U);
    osc_k_accept(40, true, 2000U);
    CHECK(osc_k_x10() == 60 && s->n == 3U && osc_k_e_ppb_per_c() == OSC_K_E_SETTLED);
    // n stops at 8.
    while (s->n < OSC_K_WEIGHT_LIMIT)
    {
        osc_k_accept(osc_k_x10(), true, 3000U);
    }
    before = osc_k_x10();
    osc_k_accept(before + 80, true, 4000U);
    CHECK(s->n == OSC_K_WEIGHT_LIMIT && osc_k_x10() == before + 10);
    // At most 10 ppb/C a time, either way.
    before = osc_k_x10();
    osc_k_accept(before - 1600, true, 5000U);
    CHECK(osc_k_x10() == before - OSC_K_STEP_X10);
    CHECK(s->accepted == 10U);

    printf("by hand, forgetting\n");
    osc_k_set_by_hand(-185);
    CHECK(osc_k_x10() == -185 && s->n == OSC_K_HAND_WEIGHT && s->source == OSC_K_BY_HAND &&
          s->utc == 0U); // no window seen yet: no time
    CHECK(osc_k_e_ppb_per_c() == OSC_K_E_FEW);
    // Learning carries on from it: a third of the way, then a quarter.
    osc_k_accept(-155, true, 7000U);
    CHECK(osc_k_x10() == -175 && s->n == 3U && s->source == OSC_K_BY_HAND);
    osc_k_accept(-135, true, 8000U);
    CHECK(osc_k_x10() == -165 && s->n == 4U);
    osc_k_forget();
    CHECK(osc_k_x10() == 0 && s->n == 0U && s->source == OSC_K_NONE &&
          osc_k_e_ppb_per_c() == OSC_K_E_UNKNOWN);
    CHECK(osc_k_take_change(&old_x10, &new_x10) && new_x10 == 0);

    printf("restored\n");
    osc_k_init();
    osc_k_restore(63, 4, OSC_K_LEARNT, 9000U);
    CHECK(osc_k_x10() == 63 && s->n == 4U && s->utc == 9000U);
    CHECK(!osc_k_take_change(&old_x10, &new_x10)); // as stored: nothing to re-refer
    osc_k_init();
    osc_k_restore(63, 0, OSC_K_LEARNT, 9000U);    // no estimates
    osc_k_restore(63, 4, 7, 9000U);               // an unknown source
    osc_k_restore(2500, 4, OSC_K_LEARNT, 9000U);  // beyond the limit
    osc_k_restore(63, 4, OSC_K_NONE, 9000U);
    CHECK(osc_k_x10() == 0 && s->n == 0U);
    osc_k_restore(-63, 200, OSC_K_BY_HAND, 0U);   // n capped
    CHECK(osc_k_x10() == -63 && s->n == OSC_K_WEIGHT_LIMIT);
}

static void test_window(void)
{
    const OscKState *s = osc_k_state();
    Scene scene = quiet;
    uint32_t closed = 72U;

    printf("the window\n");
    osc_k_init();
    fill(&scene, 0, RING);
    // Not until the ring is full.
    osc_k_window(ring, RING, 0, RING - 1U, closed - 1U, true, 100U);
    CHECK(s->fits == 0U);
    osc_k_window(ring, RING, 0, RING, closed, true, 100U);
    CHECK(s->fits == 1U && s->accepted == 1U && s->n == 1U && osc_k_x10() >= 57 &&
          osc_k_x10() <= 63 && s->last.verdict == OSC_K_FIT_OK);
    // Again only after OSC_K_NEW_BLOCKS more.
    osc_k_window(ring, RING, 0, RING, closed + OSC_K_NEW_BLOCKS - 1U, true, 200U);
    CHECK(s->fits == 1U);
    osc_k_window(ring, RING, 0, RING, closed + OSC_K_NEW_BLOCKS, true, 300U);
    CHECK(s->fits == 2U && s->accepted == 2U && s->utc == 300U);
    // A window left out is counted as fitted, and moves nothing.
    {
        int32_t before = osc_k_x10();

        scene.amplitude = 0.5;
        fill(&scene, 0, RING);
        osc_k_window(ring, RING, 0, RING, closed + 2U * OSC_K_NEW_BLOCKS, true, 400U);
        CHECK(s->fits == 3U && s->accepted == 2U && osc_k_x10() == before &&
              s->last.verdict == OSC_K_FIT_RANGE);
    }
    // A setting by hand is stamped with the latest window's second.
    osc_k_set_by_hand(-100);
    CHECK(s->utc == 400U && s->source == OSC_K_BY_HAND);
}

static void test_arithmetic(void)
{
    printf("arithmetic\n");
    osc_k_init();
    // k 0: no correction anywhere.
    CHECK(osc_k_tcomp_q16(3500) == 0 && osc_k_at_ref(-2000, 3500) == -2000);
    osc_k_set_by_hand(-200); // -20.0 ppb/C
    // 1 C above T_ref: -20 ppb, as Q16 ticks (25 ppb a tick).
    CHECK(osc_k_tcomp_q16(OSC_K_T_REF_CENTIC + 100) == ppb_q16(-20.0));
    CHECK(osc_k_tcomp_q16(OSC_K_T_REF_CENTIC) == 0);
    CHECK(osc_k_at_ref(-2000, OSC_K_T_REF_CENTIC + 500) == -2000 + 100);
    // The mean of temperatures in one rounding.
    CHECK(osc_k_tcomp_mean_q16(3100 + 3300, 2U) == osc_k_tcomp_q16(3200));
    CHECK(osc_k_tcomp_mean_q16(12345, 0U) == 0);
    // Tenths: +6.3 ppb/C over 2 C is 12.6 ppb.
    osc_k_set_by_hand(63);
    CHECK(osc_k_at_ref(0, OSC_K_T_REF_CENTIC + 200) == -13);
    CHECK(osc_k_at_ref_with(0, OSC_K_T_REF_CENTIC + 200, -200) == 40);
}

int main(void)
{
    test_fit();
    test_gates();
    test_combine();
    test_window();
    test_arithmetic();
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}
