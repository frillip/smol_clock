/*
 * ntp_select: which servers agree, which is followed, and what happens
 * without a majority.
 */
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "../../src/timing/ntp_select.h"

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

static NtpCandidate servers[NTP_SELECT_MAX];

static void set(int index, int64_t offset_us, int64_t distance_us)
{
    servers[index].configured = true;
    servers[index].usable = true;
    servers[index].offset_us = offset_us;
    servers[index].distance_us = distance_us;
}


static void clear(void)
{
    memset(servers, 0, sizeof servers);
}


// The markers, server 1 first: "*+x? ".
static const char *markers(const NtpSelection *selection)
{
    static char text[NTP_SELECT_MAX + 1];

    for (int index = 0; index < NTP_SELECT_MAX; index++)
    {
        text[index] = ntp_verdict_marker(selection->verdict[index], true);
    }
    text[NTP_SELECT_MAX] = '\0';
    return text;
}


int main(void)
{
    NtpSelection selection;

    printf("None and one\n");
    clear();
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(selection.selected == -1 && selection.usable == 0 &&
          strcmp(markers(&selection), "     ") == 0);
    servers[0].configured = true; // configured, nothing heard yet
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(selection.selected == -1 && strcmp(markers(&selection), "?    ") == 0);
    set(0, 500, 5000);
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(selection.selected == 0 && selection.majority &&
          strcmp(markers(&selection), "*    ") == 0);

    printf("Agreeing: the closest, kept unless another is twice as close\n");
    set(1, -1000, 3000);
    set(2, 2000, 4000);
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(selection.selected == 1 && selection.agreeing == 3 &&
          strcmp(markers(&selection), "+*+  ") == 0);
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection); // 3000 is not half of 5000
    CHECK(selection.selected == 0 && strcmp(markers(&selection), "*++  ") == 0);
    servers[1].distance_us = 2400;
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    CHECK(selection.selected == 1);

    printf("Young lines: chosen by rank, the distance itself unchanged\n");
    NtpCandidate kept[NTP_SELECT_MAX];
    memcpy(kept, servers, sizeof kept);
    clear();
    set(0, 0, 30000);   // LAN, young: 1.5 ms but for its skew x age
    set(1, 1300, 9000); // Internet, polled last
    servers[0].rank_us = 1500;
    servers[1].rank_us = 9000;
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(selection.selected == 0 && selection.agreeing == 2);
    // Kept against the other's rank, not its distance.
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    CHECK(selection.selected == 0);
    servers[1].rank_us = 700;
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    CHECK(selection.selected == 1);
    // No rank: the distance, as before.
    servers[0].rank_us = 0;
    servers[1].rank_us = 0;
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(selection.selected == 1);
    memcpy(servers, kept, sizeof kept);

    printf("A falseticker outvoted\n");
    clear();
    set(0, 40000, 2000); // 40 ms out
    set(1, 100, 3000);
    set(2, -200, 3000);
    set(3, 900, 6000);
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    CHECK(selection.majority && selection.agreeing == 3 && selection.selected == 1);
    CHECK(strcmp(markers(&selection), "x*++ ") == 0);
    // One gone quiet: still a majority of the usable ones.
    servers[3].usable = false;
    ntp_select(servers, NTP_SELECT_MAX, 1, &selection);
    CHECK(selection.majority && selection.usable == 3 && strcmp(markers(&selection), "x*+? ") == 0);

    printf("Two that disagree: keep the one in use, else the first\n");
    clear();
    set(0, 0, 1000);
    set(1, 20000, 1000);
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(!selection.majority && selection.selected == 0 &&
          strcmp(markers(&selection), "*x   ") == 0);
    ntp_select(servers, NTP_SELECT_MAX, 1, &selection);
    CHECK(!selection.majority && selection.selected == 1 &&
          strcmp(markers(&selection), "x*   ") == 0);
    // Even when the other is closer.
    servers[0].distance_us = 300;
    ntp_select(servers, NTP_SELECT_MAX, 1, &selection);
    CHECK(selection.selected == 1);

    printf("Two pairs\n");
    clear();
    set(0, 0, 1000);
    set(1, 500, 1000);
    set(2, 30000, 1000);
    set(3, 30500, 500);
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(!selection.majority && selection.agreeing == 2 &&
          strcmp(markers(&selection), "*+xx ") == 0);
    ntp_select(servers, NTP_SELECT_MAX, 2, &selection);
    CHECK(selection.selected == 2 && strcmp(markers(&selection), "xx*+ ") == 0);

    printf("Touching intervals agree; a chain is not one set\n");
    clear();
    set(0, 0, 1000);
    set(1, 2000, 1000); // meets 0 at +1000
    set(2, 4000, 1000); // meets 1 at +3000, not 0
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    CHECK(selection.agreeing == 2 && selection.majority &&
          strcmp(markers(&selection), "*+x  ") == 0);
    ntp_select(servers, NTP_SELECT_MAX, 2, &selection);
    CHECK(strcmp(markers(&selection), "x+*  ") == 0);

    printf("Combining: weighted by 1 / distance, the far and the outvoted left out\n");
    uint8_t distant[NTP_SELECT_MAX] = {0};
    clear();
    set(0, 100, 1000);
    set(1, 400, 1000);
    set(2, -200, 1250);
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    // (100/1000 + 400/1000 - 200/1250) / (1/1000 + 1/1000 + 1/1250) = 121
    CHECK(selection.selected == 0 && selection.combined == 3 &&
          selection.combined_offset_us == 121);
    set(2, -200, 1651); // beyond 1.5 times (100 us + the followed one's distance)
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    CHECK(selection.combined == 2 && selection.combined_offset_us == 250 &&
          !selection.in_combined[2] && distant[2] == NTP_COMBINE_DISTANT_STEP &&
          ntp_verdict_marker(selection.verdict[2], selection.in_combined[2]) == '-');
    // Left out again and again: the count stops at the penalty.
    for (int i = 0; i < 6; i++)
        ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    CHECK(distant[2] == NTP_COMBINE_DISTANT);
    // Close again: out until the count runs down, one a combining.
    set(2, -200, 1250);
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    for (int i = 0; i < NTP_COMBINE_DISTANT; i++)
    {
        ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
        if (selection.in_combined[2])
            break;
    }
    CHECK(!selection.in_combined[2] && distant[2] == 0);
    ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    CHECK(selection.in_combined[2] && selection.combined_offset_us == 121);
    set(2, 50000, 1000); // a falseticker
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    CHECK(selection.combined == 2 && selection.combined_offset_us == 250 && distant[2] == 0);
    // A young server: not combined, however close, and no count, so it
    // joins as soon as its line has grown.
    set(2, -200, 1651);
    servers[2].young = true;
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    CHECK(!selection.in_combined[2] && distant[2] == 0);
    set(2, -200, 1250);
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    CHECK(!selection.in_combined[2] && distant[2] == 0);
    servers[2].young = false;
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant, &selection);
    CHECK(selection.in_combined[2]);

    printf("Combining frequencies: by 1 / sd^2, the skew by 1 / sqrt(sum 1 / skew^2)\n");
    uint8_t distant2[NTP_SELECT_MAX] = {0};
    clear();
    set(0, 100, 1000);
    set(1, 400, 1000);
    set(2, -200, 1250);
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant2, &selection);
    CHECK(!selection.frequency_known); // no lines yet: offsets only
    for (int index = 0; index < 3; index++)
    {
        servers[index].fitted = true;
        servers[index].skew_ppb = 100.0;
    }
    servers[0].frequency_ppb = 1000.0, servers[0].frequency_sd_ppb = 10.0;
    servers[1].frequency_ppb = 1100.0, servers[1].frequency_sd_ppb = 20.0;
    servers[2].frequency_ppb = 1000.0, servers[2].frequency_sd_ppb = 10.0;
    servers[2].fitted = false; // its offset only
    ntp_combine(servers, NTP_SELECT_MAX, distant2, &selection);
    // (1000/100 + 1100/400) / (1/100 + 1/400) = 1020; 100 / sqrt(2)
    CHECK(selection.combined == 3 && selection.frequency_known &&
          fabs(selection.combined_frequency_ppb - 1020.0) < 1e-6 &&
          fabs(selection.combined_skew_ppb - 100.0 / sqrt(2.0)) < 1e-6);
    servers[1].frequency_ppb = 1000.0 + 1.5 * 200.0 + 1.0; // beyond 1.5 x the skews
    ntp_combine(servers, NTP_SELECT_MAX, distant2, &selection);
    CHECK(selection.combined == 2 && !selection.in_combined[1] &&
          fabs(selection.combined_frequency_ppb - 1000.0) < 1e-6);

    printf("Combining: the limit runs from the least distance, not the followed one's\n");
    {
        uint8_t distant3[NTP_SELECT_MAX] = {0};

        clear();
        set(0, 100, 11300); // followed, kept though the furthest
        set(1, 400, 13800);
        set(2, -200, 8400);
        set(3, 300, 7600);
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        CHECK(selection.selected == 0);
        ntp_combine(servers, NTP_SELECT_MAX, distant3, &selection);
        // 1.5 x (7600 + 100) = 11550: server 1 at 13800 out, the followed one in.
        CHECK(selection.in_combined[0] && !selection.in_combined[1] && selection.in_combined[2] &&
              selection.in_combined[3] && selection.combined == 3);
    }

    printf("Combining: without a majority, the followed server alone\n");
    clear();
    set(0, 0, 1000);
    set(1, 30000, 1000);
    ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant2, &selection);
    CHECK(!selection.majority && selection.combined == 1 && selection.combined_offset_us == 0);
    clear();
    ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
    ntp_combine(servers, NTP_SELECT_MAX, distant2, &selection);
    CHECK(selection.selected < 0 && selection.combined == 0);

    printf("Split: a LAN server 8 ms off, inside every Internet interval (2026-12-17)\n");
    {
        uint8_t distant5[NTP_SELECT_MAX] = {0};

        clear();
        set(0, -312, 1194);
        set(1, 8370, 8429);
        set(2, 9653, 11740);
        set(3, 9079, 8179);
        set(4, 8874, 17880);
        servers[4].usable = false; // ?
        servers[0].sd_us = 120;
        servers[1].sd_us = 300;
        servers[2].sd_us = 450;
        servers[3].sd_us = 250;
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant5, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        // Followed all the same: selection is not changed by it.
        CHECK(selection.selected == 0 && selection.majority);
        CHECK(selection.split && selection.split_count == 3);
        CHECK(llabs(selection.split_gap_us - (9034 + 312)) < 5);
        printf("  gap %+.3f ms, %d in the group\n", (double)selection.split_gap_us / 1000.0,
               selection.split_count);
    }

    printf("Split: none between lines not settled (4 min after a start, 2026-12-17)\n");
    {
        uint8_t distant8[NTP_SELECT_MAX] = {0};

        clear();
        set(0, -1582, 35620);
        set(1, -984, 67600);
        set(2, 337, 33380);
        set(3, 478, 10780);
        set(4, 913, 13690);
        for (int index = 0; index < 5; index++)
        {
            servers[index].sd_us = 60; // three samples: a scatter that means nothing
            servers[index].short_line = true;
            servers[index].young = true; // not combined, as in the field ('-')
        }
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant8, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        for (int index = 0; index < 5; index++)
        {
            servers[index].rank_us = 1000; // young: ranked with the skew capped (ntp.cpp)
        }
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant8, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(selection.selected == 0 && !selection.split);
        // The same numbers from settled lines would be one: the lines decide.
        for (int index = 0; index < 5; index++)
        {
            servers[index].short_line = false;
        }
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(selection.split && selection.split_count == 3); // -984 too far from the rest
        // The followed side settled, the others not: none.
        for (int index = 1; index < 5; index++)
        {
            servers[index].short_line = true;
        }
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(!selection.split);
        // The others settled, the followed one not: none.
        for (int index = 0; index < 5; index++)
        {
            servers[index].short_line = index == 0;
        }
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(!selection.split);
    }

    printf("Split: none while all agree within their scatter\n");
    {
        uint8_t distant6[NTP_SELECT_MAX] = {0};

        clear();
        set(0, 0, 1200);
        set(1, 300, 8000);
        set(2, -200, 9000);
        set(3, 500, 8500);
        for (int index = 0; index < 4; index++)
        {
            servers[index].sd_us = 300;
        }
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant6, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(selection.selected == 0 && !selection.split);
        // 3 ms away but scattered over 4 ms: no group of two within 1 ms.
        set(1, 1000, 8000);
        set(2, 3000, 9000);
        set(3, 5000, 8500);
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant6, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(!selection.split);
        // Close together but within their own scatter of the clock: none.
        set(1, 900, 8000);
        set(2, 1000, 9000);
        set(3, 1100, 8500);
        for (int index = 1; index < 4; index++)
        {
            servers[index].sd_us = 600;
        }
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant6, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(!selection.split);
    }

    printf("Split: a group smaller than the followed side is not one\n");
    {
        uint8_t distant7[NTP_SELECT_MAX] = {0};

        clear();
        set(0, 0, 1200); // three LAN servers, combined
        set(1, 100, 1300);
        set(2, -100, 1250);
        set(3, 8000, 8200); // two Internet servers together, 8 ms away
        set(4, 8200, 8300);
        for (int index = 0; index < 5; index++)
        {
            servers[index].sd_us = 150;
        }
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant7, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(selection.combined == 3 && !selection.split);
        // One server alone away: not a group.
        clear();
        set(0, 0, 1200);
        set(1, 9000, 9000);
        servers[0].sd_us = servers[1].sd_us = 150;
        ntp_select(servers, NTP_SELECT_MAX, 0, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant7, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(!selection.split);
        // No server followed: nothing.
        clear();
        ntp_select(servers, NTP_SELECT_MAX, -1, &selection);
        ntp_combine(servers, NTP_SELECT_MAX, distant7, &selection);
        ntp_split(servers, NTP_SELECT_MAX, &selection);
        CHECK(!selection.split);
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
