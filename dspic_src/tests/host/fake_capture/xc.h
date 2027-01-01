/* Host stand-in for <xc.h> for the PPS captures (pps_capture.c): the input
 * capture modules, each pair with the four-deep buffer the hardware has,
 * read through fake_capture_read() so a test can make an edge arrive in the
 * middle of the handler. Definitions in test_capture.c. */
#ifndef FAKE_CAPTURE_XC_H
#define FAKE_CAPTURE_XC_H
#include <stdint.h>
#define __builtin_disi(x)          ((void)0)
#define __builtin_nop()            ((void)0)
#define __builtin_write_OSCCONL(x) ((void)(x))

typedef struct
{
    unsigned ICM : 3;
    unsigned ICBNE : 1;
    unsigned ICTSEL : 3;
} ICCON1BITS_t;
typedef struct
{
    unsigned SYNCSEL : 5;
    unsigned IC32 : 1;
} ICCON2BITS_t;
typedef struct
{
    unsigned IC1IF : 1;
    unsigned IC2IF : 1;
    unsigned T1IF : 1;
} IFS0BITS_t;
typedef struct
{
    unsigned IC3IF : 1;
    unsigned IC4IF : 1;
} IFS2BITS_t;
typedef struct
{
    unsigned IC1IE : 1;
    unsigned IC2IE : 1;
    unsigned T1IE : 1;
} IEC0BITS_t;
typedef struct
{
    unsigned IC3IE : 1;
    unsigned IC4IE : 1;
} IEC2BITS_t;
typedef struct
{
    unsigned IC1IP : 3;
} IPC0BITS_t;
typedef struct
{
    unsigned IC3IP : 3;
} IPC9BITS_t;
typedef struct
{
    unsigned IC1R : 7;
    unsigned IC2R : 7;
} RPINR7BITS_t;
typedef struct
{
    unsigned IC3R : 7;
    unsigned IC4R : 7;
} RPINR8BITS_t;
typedef struct
{
    unsigned TON : 1;
} T1CONBITS_t;

extern volatile ICCON1BITS_t IC1CON1bits, IC2CON1bits, IC3CON1bits, IC4CON1bits;
extern volatile ICCON2BITS_t IC1CON2bits, IC2CON2bits, IC3CON2bits, IC4CON2bits;
extern volatile IFS0BITS_t IFS0bits;
extern volatile IFS2BITS_t IFS2bits;
extern volatile IEC0BITS_t IEC0bits;
extern volatile IEC2BITS_t IEC2bits;
extern volatile IPC0BITS_t IPC0bits;
extern volatile IPC9BITS_t IPC9bits;
extern volatile RPINR7BITS_t RPINR7bits;
extern volatile RPINR8BITS_t RPINR8bits;
extern volatile T1CONBITS_t T1CONbits;
extern volatile uint16_t IC1CON1, IC1CON2, IC2CON1, IC2CON2, IC3CON1, IC3CON2, IC4CON1, IC4CON2;
extern volatile uint16_t T1CON, PR1, IC3TMR, IC4TMR, OSCCON;
extern volatile uint16_t _LATB13, _TRISB13;

// Timer1 is past its event whenever it is read.
#define TMR1 (*fake_tmr1())
volatile uint16_t *fake_tmr1(void);

uint16_t fake_capture_read(int module); // pops the module's buffer
#define IC1BUF fake_capture_read(0)
#define IC2BUF fake_capture_read(1)
#define IC3BUF fake_capture_read(2)
#define IC4BUF fake_capture_read(3)
#endif
