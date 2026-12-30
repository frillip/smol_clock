/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Phil Martin
 *
 * What one poll costs on an ESP32: instructions and stack, with every sample held and five servers. For Espressif's
 * emulator, which counts instructions and not cycles. A real chip needs more cycles than that, above all when the
 * code has to come from flash.
 */
#include <stdio.h>
#include <string.h>

#include "smol_time_combine.h"
#include "smol_time_line.h"
#include "smol_time_poll.h"

#define STACK 6000


static uint32_t cycles(void)
{
    uint32_t now;
    __asm__ __volatile__("rsr %0, ccount" : "=a"(now));
    return now;
}


// The emulator's counter runs by its own clock and not once an instruction. This is how many instructions go to a
// count: 2 x 100 000 of them, timed.
static double calibrate(void)
{
    uint32_t left = 100000, start = cycles();
    __asm__ __volatile__("1: addi %0, %0, -1\n bnez %0, 1b" : "+a"(left));
    return 200000.0 / (double)(cycles() - start);
}


// Fills the stack below with a mark, and afterwards finds how much of the mark is gone.
static void __attribute__((noinline)) mark(void)
{
    volatile uint8_t below[STACK];
    for (int i = 0; i < STACK; i++)
    {
        below[i] = 0xA5;
    }
    (void)below[0];
}


#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wuninitialized" // reading what is left there is the point
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
static int __attribute__((noinline)) used(void)
{
    volatile uint8_t below[STACK];
    int i = 0;
    while (i < STACK && below[i] == 0xA5)
    {
        i++;
    }
    return STACK - i;
}
#pragma GCC diagnostic pop


static SmolTimeLine lines[SMOL_TIME_COMBINE_SLOTS];
static SmolTimePoll polls[SMOL_TIME_COMBINE_SLOTS];
static SmolTimeCombine combine;


int main(void)
{
    uint32_t noise = 1, most[3] = {0}, start;
    int stack[3] = {0};
    double scale = calibrate();
    SmolTimeCombineInput input;
    SmolTimeCombineResult result;
    memset(&input, 0, sizeof input);
    smol_time_combine_reset(&combine);
    for (int i = 0; i < SMOL_TIME_COMBINE_SLOTS; i++)
    {
        smol_time_line_reset(&lines[i]);
        smol_time_poll_reset(&polls[i], 128, 512);
        input.lines[i] = &lines[i];
        input.agrees[i] = true;
    }
    input.majority = true;
    for (int n = 0; n < 70; n++)
    {
        for (int i = 0; i < SMOL_TIME_COMBINE_SLOTS; i++)
        {
            SmolTimeLineSample s;
            uint32_t cost[3];
            int deep[3];
            noise = noise * 1664525u + 1013904223u; // any will do: Knuth's kind of congruential generator
            s.local_us = INT64_C(128000000) * n + i * 1000000;
            s.offset_us = INT64_C(1800000000000000) - s.local_us / 300000 + (int32_t)(noise >> 24);
            s.delay_us = 2500 + (noise >> 23 & 511);
            s.server_error_us = 22;
            mark();
            start = cycles();
            smol_time_poll_update(&polls[i], &lines[i], &s);
            cost[0] = cycles() - start;
            deep[0] = used();
            mark();
            start = cycles();
            smol_time_line_add(&lines[i], &s);
            cost[1] = cycles() - start;
            deep[1] = used();
            input.local_us = s.local_us;
            mark();
            start = cycles();
            smol_time_combine_update(&combine, &input, &result);
            cost[2] = cycles() - start;
            deep[2] = used();
            for (int k = 0; k < 3; k++)
            {
                most[k] = cost[k] > most[k] ? cost[k] : most[k];
                stack[k] = deep[k] > stack[k] ? deep[k] : stack[k];
            }
        }
    }
    printf("state: line %u, poll %u, combine %u bytes\n", (unsigned)sizeof(SmolTimeLine), (unsigned)sizeof(SmolTimePoll),
           (unsigned)sizeof(SmolTimeCombine));
    printf("%-26s %12s %12s\n", "most for one call", "instructions", "stack, bytes");
    printf("%-26s %12lu %12d\n", "smol_time_poll_update", (unsigned long)(scale * (double)most[0]), stack[0]);
    printf("%-26s %12lu %12d\n", "smol_time_line_add", (unsigned long)(scale * (double)most[1]), stack[1]);
    printf("%-26s %12lu %12d\n", "smol_time_combine_update", (unsigned long)(scale * (double)most[2]), stack[2]);
    return result.used == 31u ? 0 : 1;
}
