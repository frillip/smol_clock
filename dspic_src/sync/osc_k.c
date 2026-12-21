#include "osc_k.h"

#include <stdio.h>
#include "../platform/format.h" // our printf (format.h: the library's is slow)
#include <string.h>

#include "../platform/utc.h"
#include "../timing/timing_config.h"

// A block counts for learning if it took no more than this many epochs:
// 90 % of its 600 measured (EPOCH_MEAN_BLOCK_EPOCHS).
#define BLOCK_MAX_SPAN 667U

static OscKState state;

void osc_k_init(void)
{
    memset(&state, 0, sizeof(state));
}


void osc_k_restore(int32_t k_x10, uint8_t n, uint8_t source, uint32_t utc)
{
    if (source == OSC_K_NONE || source > OSC_K_BY_HAND || n == 0U || k_x10 > OSC_K_LIMIT_X10 ||
        k_x10 < -OSC_K_LIMIT_X10)
    {
        return;
    }
    state.k_x10 = k_x10;
    state.n = n > OSC_K_WEIGHT_LIMIT ? (uint8_t)OSC_K_WEIGHT_LIMIT : n;
    state.source = source;
    state.utc = utc;
    state.reported_x10 = k_x10; // as stored: nothing referred with another k yet
}


const OscKState *osc_k_state(void)
{
    return &state;
}


int32_t osc_k_x10(void)
{
    return state.k_x10;
}


uint32_t osc_k_e_ppb_per_c(void)
{
    if (state.n == 0U)
    {
        return OSC_K_E_UNKNOWN;
    }
    return state.n < OSC_K_SETTLED ? OSC_K_E_FEW : OSC_K_E_SETTLED;
}


// Divided, rounded half away from zero.
static int64_t divide_rounded(int64_t numerator, int64_t denominator)
{
    return (numerator + (numerator < 0 ? -denominator : denominator) / 2) / denominator;
}


int32_t osc_k_tcomp_q16(int32_t centic)
{
    return osc_k_tcomp_mean_q16(centic, 1U);
}


int32_t osc_k_tcomp_mean_q16(int64_t centic_sum, uint32_t n)
{
    // k/10 ppb/C x dT/100 C = ppb; ppb x nominal / 1e9 ticks; x 65536.
    // Within 64 bits: 2000 x (85 C x 2^16 blocks ... ) is far below; the
    // sums passed are at most a block's 600 or a ring's 72.
    int64_t delta = centic_sum - (int64_t)OSC_K_T_REF_CENTIC * (int64_t)n;

    if (n == 0U)
    {
        return 0;
    }
    return (int32_t)divide_rounded((int64_t)state.k_x10 * delta *
                                       (int64_t)(TIMING_NOMINAL_TICKS / 1000UL) * 65536,
                                   1000000000LL * (int64_t)n);
}


int32_t osc_k_at_ref_with(int32_t ppb, int32_t centic, int32_t k_x10)
{
    return ppb - (int32_t)divide_rounded((int64_t)k_x10 * (centic - OSC_K_T_REF_CENTIC), 1000);
}


int32_t osc_k_at_ref(int32_t ppb, int32_t centic)
{
    return osc_k_at_ref_with(ppb, centic, state.k_x10);
}


// No libm on the dsPIC for long double: Newton's method, from above.
static long double root(long double x)
{
    long double guess = x > 1.0L ? x : 1.0L;
    uint8_t step;

    if (x <= 0.0L)
    {
        return 0.0L;
    }
    for (step = 0; step < 60U; step++)
    {
        long double next = 0.5L * (guess + x / guess);

        if (next >= guess)
        {
            break;
        }
        guess = next;
    }
    return guess;
}


static int32_t round_x10(long double value)
{
    long double scaled = value * 10.0L;

    return (int32_t)(scaled < 0 ? scaled - 0.5L : scaled + 0.5L);
}


// The 3 x 3 normal equations of f = a + b t + k x (T - mean T), solved by
// Gauss-Jordan with the inverse alongside (k's variance is its diagonal).
static bool solve(long double m[3][3], const long double v[3], long double beta[3],
                  long double *inverse_kk)
{
    long double aug[3][7];
    uint8_t row;
    uint8_t col;

    for (row = 0; row < 3U; row++)
    {
        for (col = 0; col < 3U; col++)
        {
            aug[row][col] = m[row][col];
            aug[row][3U + col] = row == col ? 1.0L : 0.0L;
        }
        aug[row][6] = v[row];
    }
    for (col = 0; col < 3U; col++)
    {
        uint8_t pivot = col;
        long double value;

        for (row = (uint8_t)(col + 1U); row < 3U; row++)
        {
            long double a = aug[row][col] < 0 ? -aug[row][col] : aug[row][col];
            long double b = aug[pivot][col] < 0 ? -aug[pivot][col] : aug[pivot][col];

            if (a > b)
            {
                pivot = row;
            }
        }
        if (pivot != col)
        {
            for (row = 0; row < 7U; row++)
            {
                long double swap = aug[col][row];

                aug[col][row] = aug[pivot][row];
                aug[pivot][row] = swap;
            }
        }
        value = aug[col][col];
        if (value < 1e-12L && value > -1e-12L)
        {
            return false;
        }
        for (row = 0; row < 7U; row++)
        {
            aug[col][row] /= value;
        }
        for (row = 0; row < 3U; row++)
        {
            if (row != col)
            {
                long double factor = aug[row][col];
                uint8_t k;

                for (k = 0; k < 7U; k++)
                {
                    aug[row][k] -= factor * aug[col][k];
                }
            }
        }
    }
    for (row = 0; row < 3U; row++)
    {
        beta[row] = aug[row][6];
    }
    *inverse_kk = aug[2][5];
    return true;
}


OscKVerdict osc_k_fit(const OscKBlock *ring, uint8_t ring_size, uint8_t first, uint8_t count,
                      OscKFit *fit)
{
    // ppb in a Q16 tick a second: 1e9 / (nominal x 65536).
    const long double ppb_per_q16 = 1.0e9L / ((long double)TIMING_NOMINAL_TICKS * 65536.0L);
    const OscKBlock *origin;
    long double mean_t = 0;
    long double mean_c = 0;
    long double mean_f = 0;
    long double m[3][3] = {{0}};
    long double v[3] = {0};
    long double beta[3];
    long double inverse_kk;
    long double rss = 0;
    long double lag = 0;
    long double previous = 0;
    long double rho;
    long double se;
    int32_t low;
    int32_t high;
    uint8_t i;

    memset(fit, 0, sizeof(*fit));
    if (count < 4U || ring_size == 0U)
    {
        fit->verdict = OSC_K_FIT_SINGULAR;
        return fit->verdict;
    }
    origin = &ring[first % ring_size];
    // The blocks whole and together, and the temperature's swing.
    low = high = origin->centic;
    for (i = 0; i < count; i++)
    {
        const OscKBlock *block = &ring[(first + i) % ring_size];
        int32_t centic = block->centic;

        if (block->span > BLOCK_MAX_SPAN)
        {
            fit->verdict = OSC_K_FIT_GAP;
        }
        if (i != 0U)
        {
            const OscKBlock *before = &ring[(first + i - 1U) % ring_size];
            uint32_t between = block->close - before->close;

            if (between < block->span || between - block->span > OSC_K_MAX_GAP_EPOCHS)
            {
                fit->verdict = OSC_K_FIT_GAP;
            }
        }
        if (centic - low > fit->rise_centic)
        {
            fit->rise_centic = centic - low;
        }
        if (high - centic > fit->fall_centic)
        {
            fit->fall_centic = high - centic;
        }
        low = centic < low ? centic : low;
        high = centic > high ? centic : high;
        mean_t += (long double)(block->close - origin->close) / 3600.0L;
        mean_c += (long double)centic / 100.0L;
        mean_f += (long double)block->offset_q16 * ppb_per_q16;
    }
    fit->range_centic = high - low;
    mean_t /= count;
    mean_c /= count;
    mean_f /= count;
    // Centred sums: a = the mean, so only b and k need the others.
    for (i = 0; i < count; i++)
    {
        const OscKBlock *block = &ring[(first + i) % ring_size];
        long double x[3];
        long double y = (long double)block->offset_q16 * ppb_per_q16 - mean_f;
        uint8_t r;
        uint8_t c;

        x[0] = 1.0L;
        x[1] = (long double)(block->close - origin->close) / 3600.0L - mean_t;
        x[2] = (long double)block->centic / 100.0L - mean_c;
        for (r = 0; r < 3U; r++)
        {
            for (c = 0; c < 3U; c++)
            {
                m[r][c] += x[r] * x[c];
            }
            v[r] += x[r] * y;
        }
    }
    if (!solve(m, v, beta, &inverse_kk))
    {
        fit->verdict = OSC_K_FIT_SINGULAR;
        return fit->verdict;
    }
    for (i = 0; i < count; i++)
    {
        const OscKBlock *block = &ring[(first + i) % ring_size];
        long double residual =
            (long double)block->offset_q16 * ppb_per_q16 - mean_f - beta[0] -
            beta[1] * ((long double)(block->close - origin->close) / 3600.0L - mean_t) -
            beta[2] * ((long double)block->centic / 100.0L - mean_c);

        rss += residual * residual;
        if (i != 0U)
        {
            lag += residual * previous;
        }
        previous = residual;
    }
    rho = rss > 0 ? lag / rss : 0;
    rho = rho < 0 ? 0 : rho > OSC_K_MAX_RHO ? OSC_K_MAX_RHO : rho;
    se = root(rss / (long double)(count - 3U) * inverse_kk) * root((1.0L + rho) / (1.0L - rho));
    fit->k_x10 = round_x10(beta[2]);
    fit->se_x10 = round_x10(se);
    if (fit->verdict == OSC_K_FIT_GAP)
    {
        return fit->verdict;
    }
    if (fit->range_centic < OSC_K_MIN_RANGE_CENTIC)
    {
        fit->verdict = OSC_K_FIT_RANGE;
    }
    else if (fit->rise_centic < OSC_K_MIN_TURN_CENTIC || fit->fall_centic < OSC_K_MIN_TURN_CENTIC)
    {
        fit->verdict = OSC_K_FIT_TURN;
    }
    else if (fit->se_x10 > OSC_K_MAX_SE_X10)
    {
        fit->verdict = OSC_K_FIT_SE;
    }
    else if (fit->k_x10 > OSC_K_LIMIT_X10 || fit->k_x10 < -OSC_K_LIMIT_X10)
    {
        fit->verdict = OSC_K_FIT_LIMIT;
    }
    else
    {
        fit->verdict = OSC_K_FIT_OK;
    }
    return fit->verdict;
}


static void changed(bool utc_known, uint32_t utc)
{
    state.utc = utc_known ? utc : 0U;
    state.changes++;
}


void osc_k_accept(int32_t estimate_x10, bool utc_known, uint32_t utc)
{
    if (state.n == 0U)
    {
        state.k_x10 = estimate_x10;
        state.n = 1U;
        state.source = OSC_K_LEARNT;
    }
    else
    {
        int32_t step;

        if (state.n < OSC_K_WEIGHT_LIMIT)
        {
            state.n++;
        }
        step = (int32_t)divide_rounded((int64_t)estimate_x10 - state.k_x10, state.n);
        step = step > OSC_K_STEP_X10 ? OSC_K_STEP_X10 : step < -OSC_K_STEP_X10 ? -OSC_K_STEP_X10 : step;
        state.k_x10 += step;
    }
    state.accepted++;
    changed(utc_known, utc);
}


void osc_k_window(const OscKBlock *ring, uint8_t ring_size, uint8_t first, uint8_t count,
                  uint32_t closed, bool utc_known, uint32_t utc)
{
    state.now_known = utc_known;
    state.now_utc = utc;
    if (count < OSC_K_WINDOW_BLOCKS ||
        (state.fitted_once && closed - state.fitted_at < OSC_K_NEW_BLOCKS))
    {
        return;
    }
    state.fitted_once = true;
    state.fitted_at = closed;
    state.fits++;
    // The latest OSC_K_WINDOW_BLOCKS of the ring.
    first = (uint8_t)((first + count - OSC_K_WINDOW_BLOCKS) % ring_size);
    if (osc_k_fit(ring, ring_size, first, OSC_K_WINDOW_BLOCKS, &state.last) == OSC_K_FIT_OK)
    {
        osc_k_accept(state.last.k_x10, utc_known, utc);
    }
}


void osc_k_set_by_hand(int32_t k_x10)
{
    state.k_x10 = k_x10;
    state.n = OSC_K_HAND_WEIGHT;
    state.source = OSC_K_BY_HAND;
    changed(state.now_known, state.now_utc);
}


void osc_k_forget(void)
{
    state.k_x10 = 0;
    state.n = 0;
    state.source = OSC_K_NONE;
    changed(false, 0U);
}


bool osc_k_take_change(int32_t *old_x10, int32_t *new_x10)
{
    if (state.k_x10 == state.reported_x10)
    {
        return false;
    }
    *old_x10 = state.reported_x10;
    *new_x10 = state.k_x10;
    state.reported_x10 = state.k_x10;
    return true;
}


void osc_k_print_x10(int32_t value_x10)
{
    uint32_t magnitude = (uint32_t)(value_x10 < 0 ? -value_x10 : value_x10);

    printf("%c%lu.%lu", value_x10 < 0 ? '-' : '+', (unsigned long)(magnitude / 10U),
           (unsigned long)(magnitude % 10U));
}


static const char *verdict_name(OscKVerdict verdict)
{
    switch (verdict)
    {
        case OSC_K_FIT_OK: return "counted";
        case OSC_K_FIT_RANGE: return "left out: range under 2 C";
        case OSC_K_FIT_TURN: return "left out: no rise and fall of 1 C";
        case OSC_K_FIT_SE: return "left out: error over 4 ppb/C";
        case OSC_K_FIT_GAP: return "left out: a gap";
        case OSC_K_FIT_LIMIT: return "left out: beyond 200 ppb/C";
        case OSC_K_FIT_SINGULAR: return "left out: no fit";
        default: return "none";
    }
}


static void print_centic(int32_t centic)
{
    printf("%ld.%02ld C", (long)(centic / 100), (long)(centic % 100));
}


void osc_k_print(bool verbose)
{
    printf("Tcomp: ");
    if (state.source == OSC_K_NONE)
    {
        printf("nothing learnt (0 ppb/C)");
    }
    else
    {
        printf("%s ", state.source == OSC_K_BY_HAND ? "set by hand" : "learnt");
        osc_k_print_x10(state.k_x10);
        printf(" ppb/C (%u estimate%s", state.n, state.n == 1U ? "" : "s");
        if (state.utc != 0U)
        {
            printf(", last ");
            utc_print(state.utc);
        }
        printf(")");
    }
    printf(", +/-%lu ppb/C\r\n", (unsigned long)osc_k_e_ppb_per_c());
    if (!verbose)
    {
        return;
    }
    printf("  Windows: %lu fitted, %lu counted", (unsigned long)state.fits,
           (unsigned long)state.accepted);
    if (state.last.verdict != OSC_K_FIT_NONE)
    {
        printf("; latest ");
        osc_k_print_x10(state.last.k_x10);
        printf(" +/-");
        osc_k_print_x10(state.last.se_x10);
        printf(" ppb/C, range ");
        print_centic(state.last.range_centic);
        printf(", %s", verdict_name(state.last.verdict));
    }
    printf("\r\n");
}
