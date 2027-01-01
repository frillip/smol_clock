/*
 * The capture handlers (timing/pps_capture.c) against a model of the input
 * capture modules: each edge is buffered (four deep) and sets the interrupt
 * flag, and the handler runs while the flag is set.
 *
 * The case that matters, seen on a clock (2027-01-01): a second rising edge
 * within the time the handler takes to answer the first (ringing on the
 * PPS). If a capture is left in the buffer, every later interrupt reads the
 * edge before its own, a second old, for good: it is never paired with the
 * watched edge (sync/source_edge.c), and the loop never steers again.
 *
 * The start-up alignment runs too, with its strobe an edge to both pairs
 * and Timer1's interrupt from a signal: retried while the two disagree.
 */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include <xc.h>

#include "../../timing/pps_capture.h"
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

volatile ICCON1BITS_t IC1CON1bits, IC2CON1bits, IC3CON1bits, IC4CON1bits;
volatile ICCON2BITS_t IC1CON2bits, IC2CON2bits, IC3CON2bits, IC4CON2bits;
volatile IFS0BITS_t IFS0bits;
volatile IFS2BITS_t IFS2bits;
volatile IEC0BITS_t IEC0bits;
volatile IEC2BITS_t IEC2bits;
volatile IPC0BITS_t IPC0bits;
volatile IPC9BITS_t IPC9bits;
volatile RPINR7BITS_t RPINR7bits;
volatile RPINR8BITS_t RPINR8bits;
volatile T1CONBITS_t T1CONbits;
volatile uint16_t IC1CON1, IC1CON2, IC2CON1, IC2CON2, IC3CON1, IC3CON2, IC4CON1, IC4CON2;
volatile uint16_t T1CON, PR1, IC3TMR, IC4TMR, OSCCON;
volatile uint16_t _LATB13, _TRISB13;

void _IC1Interrupt(void);
void _IC3Interrupt(void);
void _T1Interrupt(void);

volatile uint16_t *fake_tmr1(void)
{
    static volatile uint16_t timer;

    timer = 16; // past the handler's wait
    return &timer;
}


// ---- The model ----------------------------------------------------------
#define REFERENCE 0 // IC1/IC2
#define EPOCH     1 // IC3/IC4
#define DEPTH     4

typedef struct
{
    uint16_t entries[DEPTH];
    int count;
} Buffer;

static Buffer buffers[4];
static int reads; // buffer reads so far

// An edge to arrive after that many more reads, as if mid-handler.
static int late_pair;
static int late_after = -1;
static uint32_t late_stamp;

static void show_state(void)
{
    IC1CON1bits.ICBNE = buffers[0].count > 0;
    IC2CON1bits.ICBNE = buffers[1].count > 0;
    IC3CON1bits.ICBNE = buffers[2].count > 0;
    IC4CON1bits.ICBNE = buffers[3].count > 0;
}


static void push(int module, uint16_t value)
{
    if (buffers[module].count < DEPTH)
    {
        buffers[module].entries[buffers[module].count++] = value;
    }
}


static void edge(int pair, uint32_t stamp)
{
    push(pair * 2, (uint16_t)stamp);
    push(pair * 2 + 1, (uint16_t)(stamp >> 16));
    if (pair == REFERENCE)
    {
        IFS0bits.IC1IF = 1;
    }
    else
    {
        IFS2bits.IC3IF = 1;
    }
    show_state();
}


uint16_t fake_capture_read(int module)
{
    Buffer *buffer = &buffers[module];
    uint16_t value = buffer->entries[0];

    if (buffer->count > 0)
    {
        buffer->count--;
        memmove(buffer->entries, buffer->entries + 1,
                (size_t)buffer->count * sizeof(buffer->entries[0]));
    }
    show_state();
    reads++;
    if (late_after > 0 && --late_after == 0)
    {
        edge(late_pair, late_stamp);
    }
    return value;
}


static void run_handlers(void)
{
    int guard = 0;

    while ((IFS0bits.IC1IF || IFS2bits.IC3IF) && guard++ < 20)
    {
        if (IFS0bits.IC1IF)
        {
            _IC1Interrupt();
        }
        if (IFS2bits.IC3IF)
        {
            _IC3Interrupt();
        }
    }
    CHECK(guard < 20);
}


// ---- The start-up alignment ---------------------------------------------
static int strobes;            // so far
static int strobes_misaligned; // the first few: IC1/IC2 2 ticks ahead

static void timer1(int signal)
{
    (void)signal;
    _T1Interrupt();
}


// The strobe has just gone high: the same count after each alignment.
void delay_us(uint16_t microseconds)
{
    (void)microseconds;
    if (_LATB13 != 0U)
    {
        edge(REFERENCE, 4000U + (strobes < strobes_misaligned ? 2U : 0U));
        edge(EPOCH, 4000U);
        strobes++;
        run_handlers();
    }
}


static void test_alignment(int misaligned, int attempts, int correction)
{
    PpsCaptureSync sync;

    strobes = 0;
    strobes_misaligned = misaligned;
    CHECK(pps_capture_init(&sync));
    printf("  %d misaligned: %u attempts, correction %ld\n", misaligned, sync.attempts,
           (long)sync.correction);
    CHECK(sync.valid && sync.attempts == attempts && sync.correction == correction);
}


static void start(PpsInput from)
{
    PpsCaptureSample sample;

    memset(buffers, 0, sizeof(buffers));
    IFS0bits.IC1IF = 0;
    IFS2bits.IC3IF = 0;
    late_after = -1;
    show_state();
    pps_capture_route(from == PPS_INPUT_ESP ? PPS_INPUT_GNSS : PPS_INPUT_ESP);
    pps_capture_route(from);
    pps_capture_sample(&sample);
}


// ---- The tests ------------------------------------------------------------
#define SECOND 39999920UL
#define FIRST  0x01234567UL

#define NO_EXTRA (-1)
#define HANDLED  (-2)

/* 30 seconds of edges on pair, at second 10 with a second edge extra_ticks
 * after the first: both before the handler (after == 0), after that many
 * buffer reads, or once it is done (HANDLED). Every second's sample must be
 * its own first edge. */
static void run(int pair, uint32_t extra_ticks, int after)
{
    uint32_t stamp = FIRST;
    int second, wrong = 0, bad_periods = 0;

    start(PPS_INPUT_GNSS);
    for (second = 0; second < 30; second++, stamp += SECOND)
    {
        PpsCaptureSample sample;

        if (second == 10 && after > 0)
        {
            late_pair = pair;
            late_after = after;
            late_stamp = stamp + extra_ticks;
        }
        edge(pair, stamp);
        if (second == 10 && after == 0)
        {
            edge(pair, stamp + extra_ticks);
        }
        run_handlers();
        if (second == 10 && after == HANDLED)
        {
            edge(pair, stamp + extra_ticks);
            run_handlers();
        }
        pps_capture_sample(&sample);
        if (pair == REFERENCE)
        {
            wrong += !sample.reference_capture_valid || sample.reference_capture != stamp;
            bad_periods +=
                second > 0 && (!sample.reference_period_valid || sample.reference_period != SECOND);
        }
        else
        {
            wrong += !sample.epoch_capture_valid || sample.epoch_capture != stamp;
        }
    }
    printf("  %s, extra edge %+ld ticks (%d): %d of 30 wrong, %d periods wrong\n",
           pair == REFERENCE ? "reference" : "epoch", (long)extra_ticks, after, wrong, bad_periods);
    CHECK(wrong == 0);
    CHECK(bad_periods == 0);
}


// An edge left over, or arriving while it is flushed, does not survive a
// selection of the source, whether or not the input changes.
static void test_route(PpsInput from)
{
    PpsCaptureSample sample;

    start(from);
    edge(REFERENCE, FIRST);
    late_pair = REFERENCE;
    late_after = 1;
    late_stamp = FIRST + 40U;
    pps_capture_route(PPS_INPUT_GNSS);
    run_handlers();
    pps_capture_sample(&sample);
    edge(REFERENCE, FIRST + SECOND);
    run_handlers();
    pps_capture_sample(&sample);
    CHECK(sample.reference_capture_valid && sample.reference_capture == FIRST + SECOND);
    CHECK(!sample.reference_period_valid); // the edge before the selection is forgotten
    CHECK(buffers[0].count == 0 && buffers[1].count == 0);
}


// A capture somehow left behind, its flag gone: the next edge is still its own.
static void test_left_over(int pair)
{
    PpsCaptureSample sample;

    start(PPS_INPUT_GNSS);
    edge(pair, FIRST);
    IFS0bits.IC1IF = 0;
    IFS2bits.IC3IF = 0;
    edge(pair, FIRST + SECOND);
    run_handlers();
    pps_capture_sample(&sample);
    CHECK((pair == REFERENCE ? sample.reference_capture : sample.epoch_capture) == FIRST + SECOND);
}


int main(void)
{
    struct itimerval tick = {{0, 1000}, {0, 1000}};
    int pair;

    printf("Alignment at start-up\n");
    signal(SIGALRM, timer1);
    setitimer(ITIMER_REAL, &tick, NULL);
    test_alignment(3, 4, 0);

    printf("A second edge while the first is handled\n");
    for (pair = REFERENCE; pair <= EPOCH; pair++)
    {
        run(pair, 0, NO_EXTRA);
        run(pair, 40, 0);
        run(pair, 40, 1);
        run(pair, 40, 2);
    }
    printf("A second edge after the first is handled\n");
    run(REFERENCE, 400, HANDLED);
    printf("Selecting a source\n");
    test_route(PPS_INPUT_ESP);
    test_route(PPS_INPUT_GNSS);
    test_left_over(REFERENCE);
    test_left_over(EPOCH);
    printf("Alignment that never comes right\n");
    test_alignment(100, PPS_CAPTURE_ALIGN_ATTEMPTS, 2);
    signal(SIGALRM, SIG_IGN);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
