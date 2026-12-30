/*
 * When each clock's daily update runs (src/net/update_time.c): spread over the
 * hour, the same every day, once a day, and the quiet around it.
 */
#include <stdio.h>
#include <string.h>

#include "../../src/net/update_time.h"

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

#define DAY   86400U
#define TODAY (20000U * DAY)

// The most clocks in any one minute of the hour, of count IDs step apart.
static unsigned busiest_minute(uint32_t first, uint32_t step, unsigned count)
{
    unsigned minutes[60];
    unsigned most = 0;

    memset(minutes, 0, sizeof(minutes));
    for (unsigned n = 0; n < count; n++)
    {
        uint32_t start = update_time_start_s(4, (first + n * step) & 0xFFFFFFU);

        CHECK(start >= 4U * 3600U && start < 5U * 3600U);
        most = ++minutes[(start - 4U * 3600U) / 60U] > most ? minutes[(start - 4U * 3600U) / 60U]
                                                           : most;
    }
    return most;
}


int main(void)
{
    uint32_t start = update_time_start_s(4, 0x06D4D0U);
    uint32_t late = update_time_start_s(23, 0x06D4D0U);
    uint32_t day;

    printf("Spread over the hour, clocks made together too\n");
    printf("  0636B8 at %lu s, 06D4D0 at %lu s\n",
           (unsigned long)(update_time_start_s(4, 0x0636B8U) - 14400U),
           (unsigned long)(start - 14400U));
    CHECK(start == update_time_start_s(4, 0x06D4D0U) && start != update_time_start_s(4, 0x0636B8U));
    // 600 clocks: 10 a minute if evenly. MACs step by 1, 2 or 4 from chip to chip.
    for (uint32_t step = 1; step <= 4; step *= 2)
    {
        unsigned most = busiest_minute(0x0636B8U, step, 600);

        printf("  600 clocks %lu apart: %u in the busiest minute\n", (unsigned long)step, most);
        CHECK(most <= 15);
    }
    CHECK(busiest_minute(0, 27961, 600) <= 20); // and any IDs

    printf("Once a day, for an hour from then\n");
    CHECK(!update_time_due(TODAY + start - 1, start, &day) && day == 19999);
    CHECK(update_time_due(TODAY + start, start, &day) && day == 20000);
    CHECK(update_time_due(TODAY + start + 3599, start, &day) && day == 20000);
    CHECK(!update_time_due(TODAY + start + 3600, start, &day) && day == 20000);
    // Past midnight: still that day's.
    CHECK(update_time_due(TODAY + DAY + 60, late, &day) && day == 20000);

    printf("Quiet from 5 minutes before to 5 minutes after\n");
    CHECK(update_time_quiet_s(TODAY + start - 301, start) == 0);
    CHECK(update_time_quiet_s(TODAY + start - 300, start) == 600);
    CHECK(update_time_quiet_s(TODAY + start, start) == 300);
    CHECK(update_time_quiet_s(TODAY + start + 299, start) == 1);
    CHECK(update_time_quiet_s(TODAY + start + 300, start) == 0);
    CHECK(update_time_quiet_s(TODAY + 100, 0) == 200 && update_time_quiet_s(TODAY - 100, 0) == 400);

    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
