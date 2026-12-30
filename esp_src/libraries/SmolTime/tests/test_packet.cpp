// smol_time_packet: what is read from a reply that tells one server from another.
#include <stdio.h>
#include <string.h>

#include <smol_time_packet.h>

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

int main(void)
{
    printf("Identity from a reply: stratum, refid, root delay, reference time\n");
    {
        uint8_t packet[SMOL_TIME_PACKET_BYTES];
        uint64_t cookie = 0x0123456789ABCDEFULL;
        SmolTimeReply reply;
        SmolTimeReply other;

        memset(packet, 0, sizeof packet);
        packet[0] = (0U << 6) | (4U << 3) | 4U;
        packet[1] = 1;
        packet[7] = 0x42;              // root delay
        memcpy(packet + 12, "GPS", 3); // refid
        uint64_t reference = (3973000000ULL << 32) | 0x80000000ULL;
        uint64_t stamps[4] = {reference, cookie, (3973000100ULL << 32) | 1,
                              (3973000100ULL << 32) | 2};
        for (int field = 0; field < 4; field++)
        {
            for (int byte = 0; byte < 8; byte++)
            {
                packet[16 + 8 * field + byte] = (uint8_t)(stamps[field] >> (56 - 8 * byte));
            }
        }
        CHECK(smol_time_packet_parse(packet, sizeof packet, cookie, &reply) == SMOL_TIME_REPLY_OK);
        CHECK(reply.identity.valid && reply.identity.stratum == 1 &&
              reply.identity.refid == 0x47505300U && reply.identity.root_delay == 0x42 &&
              reply.identity.reference == reference);
        CHECK(smol_time_packet_parse(packet, sizeof packet, cookie, &other) == SMOL_TIME_REPLY_OK &&
              smol_time_identity_same(&reply.identity, &other.identity));
        other.identity.refid = 0x50505300U; // PPS
        CHECK(!smol_time_identity_same(&reply.identity, &other.identity));
        other = reply;
        other.identity.reference++;
        CHECK(!smol_time_identity_same(&reply.identity, &other.identity));
        // A reference time of whole seconds: never used.
        packet[20] = packet[21] = packet[22] = packet[23] = 0;
        CHECK(smol_time_packet_parse(packet, sizeof packet, cookie, &other) == SMOL_TIME_REPLY_OK &&
              !other.identity.valid && !smol_time_identity_same(&other.identity, &other.identity));
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
