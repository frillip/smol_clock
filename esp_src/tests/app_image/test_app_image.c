// The ESP's image after an OTA update: boot outcomes and the health check
// (src/net/app_image_logic.h). Run: make
#include <stdio.h>
#include <string.h>

#include "../../src/net/app_image_logic.h"

static int failures;
#define CHECK(c)                                                         \
    do                                                                   \
    {                                                                    \
        if (!(c))                                                        \
        {                                                                \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
            failures++;                                                  \
        }                                                                \
    } while (0)

static AppInstallRecord record(const char *version, const char *label, uint8_t reason)
{
    AppInstallRecord r;

    memset(&r, 0, sizeof(r));
    r.format = APP_IMAGE_RECORD_FORMAT;
    r.reason = reason;
    strncpy(r.version, version, sizeof(r.version) - 1);
    strncpy(r.label, label, sizeof(r.label) - 1);
    return r;
}

static void test_boot(void)
{
    AppInstallRecord r = record("0.5.17", "app1", APP_REASON_NONE);
    AppInstallRecord n = record("0.5.17", "app1", APP_REASON_NETWORK);

    printf("boot outcomes\n");
    CHECK(app_boot_outcome(NULL, "app0", false, NULL, false) == APP_BOOT_PLAIN);
    CHECK(app_boot_outcome(NULL, "app1", true, "app0", false) == APP_BOOT_PLAIN);
    // Into the new image: pending, or valid already (no rollback here).
    CHECK(app_boot_outcome(&r, "app1", true, NULL, false) == APP_BOOT_NEW_PENDING);
    CHECK(app_boot_outcome(&r, "app1", false, NULL, false) == APP_BOOT_NEW_VALID);
    // Back in the old one, the new slot invalid: a crash, or a reason given.
    CHECK(app_boot_outcome(&r, "app0", false, "app1", false) == APP_BOOT_REJECTED);
    CHECK(app_boot_outcome(&n, "app0", false, "app1", false) == APP_BOOT_RETRY);
    // A power cut or brownout before confirmation: offered again, not skipped.
    CHECK(app_boot_outcome(&r, "app0", false, "app1", true) == APP_BOOT_RETRY);
    // The power reason only matters coming back: the new image as before.
    CHECK(app_boot_outcome(&r, "app1", true, NULL, true) == APP_BOOT_NEW_PENDING);
    n.reason = APP_REASON_PIC;
    CHECK(app_boot_outcome(&n, "app0", false, "app1", false) == APP_BOOT_RETRY);
    // By hand: back in the old one, nothing invalid, a restart or a power
    // cut: skipped all the same. The new image itself never sees it.
    {
        AppInstallRecord m = record("0.5.17", "app1", APP_REASON_MANUAL);

        CHECK(app_boot_outcome(&m, "app0", false, NULL, false) == APP_BOOT_REJECTED);
        CHECK(app_boot_outcome(&m, "app0", true, NULL, true) == APP_BOOT_REJECTED);
        CHECK(app_boot_outcome(&m, "app0", false, "app1", false) == APP_BOOT_REJECTED);
    }
    // Back in the old one with no slot invalid, or another: not taken.
    CHECK(app_boot_outcome(&r, "app0", false, NULL, false) == APP_BOOT_NOT_TAKEN);
    CHECK(app_boot_outcome(&r, "app0", false, "app0", false) == APP_BOOT_NOT_TAKEN);
    // A label of 16 characters, no NUL in the record's field.
    {
        AppInstallRecord l = record("1.0.0", "", APP_REASON_NONE);

        memcpy(l.label, "abcdefghijklmnop", 16);
        l.label[16] = '\0';
        CHECK(app_boot_outcome(&l, "abcdefghijklmnop", true, NULL, false) == APP_BOOT_NEW_PENDING);
        CHECK(app_boot_outcome(&l, "app0", false, "abcdefghijklmnop", false) == APP_BOOT_REJECTED);
    }
}

static void test_health(void)
{
    AppHealth h;

    printf("health\n");
    // Nothing needed: good at the settle time, not before.
    app_health_start(&h, 1000, false, false);
    CHECK(app_health_judge(&h, 1000, false, false) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, 1000 + APP_IMAGE_SETTLE_MS - 1, false, false) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, 1000 + APP_IMAGE_SETTLE_MS, false, false) == APP_HEALTH_GOOD);

    // The network seen early counts later, even if down at the settle time.
    app_health_start(&h, 0, true, false);
    CHECK(app_health_judge(&h, 5000, true, false) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, APP_IMAGE_SETTLE_MS, false, false) == APP_HEALTH_GOOD);

    // Needed and not seen: wait to the timeout, then give up.
    app_health_start(&h, 0, true, true);
    CHECK(app_health_judge(&h, APP_IMAGE_SETTLE_MS, false, true) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, APP_IMAGE_TIMEOUT_MS - 1, false, false) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, APP_IMAGE_TIMEOUT_MS, false, false) == APP_HEALTH_NO_NETWORK);

    // The network but not the PIC.
    app_health_start(&h, 0, true, true);
    CHECK(app_health_judge(&h, 1000, true, false) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, APP_IMAGE_TIMEOUT_MS, false, false) == APP_HEALTH_NO_PIC);
    // ... late, but before the timeout: good.
    app_health_start(&h, 0, true, true);
    CHECK(app_health_judge(&h, 1000, true, false) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, APP_IMAGE_TIMEOUT_MS - 1, false, true) == APP_HEALTH_GOOD);

    // millis() wrapping during the check.
    app_health_start(&h, 0xFFFFFF00UL, false, false);
    CHECK(app_health_judge(&h, 0x100UL, false, false) == APP_HEALTH_WAIT);
    CHECK(app_health_judge(&h, (uint32_t)(0xFFFFFF00UL + APP_IMAGE_SETTLE_MS), false, false) ==
          APP_HEALTH_GOOD);
}

static void test_rejected(void)
{
    printf("rejected versions\n");
    CHECK(!app_version_rejected("", "0.5.17"));
    CHECK(!app_version_rejected("", "")); // nothing rejected, whatever is offered
    CHECK(app_version_rejected("0.5.17", "0.5.17"));
    CHECK(!app_version_rejected("0.5.17", "0.5.18"));
    CHECK(!app_version_rejected("0.5.17", "0.5.1"));
}

static void put_desc(uint8_t *image, size_t offset, uint8_t format, const char *version)
{
    AppCustomDesc d;

    memset(&d, 0, sizeof(d));
    d.magic[0] = APP_DESC_MAGIC_0;
    d.magic[1] = APP_DESC_MAGIC_1;
    d.format = format;
    memcpy(d.version, version, strlen(version) < sizeof(d.version) ? strlen(version) + 1 : sizeof(d.version));
    memcpy(image + offset, &d, sizeof(d));
}

static void test_desc(void)
{
    uint8_t image[APP_DESC_SCAN_BYTES];
    char version[APP_IMAGE_VERSION_LEN];

    printf("descriptors\n");
    CHECK(sizeof(AppCustomDesc) == 48U);
    // "SMOLDESC" as bytes, as it sits in flash (little-endian words).
    {
        AppCustomDesc d;

        memset(&d, 0, sizeof(d));
        d.magic[0] = APP_DESC_MAGIC_0;
        d.magic[1] = APP_DESC_MAGIC_1;
        CHECK(memcmp(&d, "SMOLDESC", 8) == 0);
    }
    // Where ESP-IDF puts it: 24 + 8 + 256.
    memset(image, 0xA5, sizeof(image));
    put_desc(image, 288, APP_DESC_FORMAT, "0.5.24");
    CHECK(app_desc_find(image, sizeof(image), version) && strcmp(version, "0.5.24") == 0);
    // Elsewhere, 4-aligned: still found; not at an odd offset.
    memset(image, 0, sizeof(image));
    put_desc(image, 304, APP_DESC_FORMAT, "1.0.0");
    CHECK(app_desc_find(image, sizeof(image), version) && strcmp(version, "1.0.0") == 0);
    memset(image, 0, sizeof(image));
    put_desc(image, 290, APP_DESC_FORMAT, "1.0.0");
    CHECK(!app_desc_find(image, sizeof(image), version));
    // Right at the end of what is read, and cut off by it.
    memset(image, 0, sizeof(image));
    put_desc(image, sizeof(image) - sizeof(AppCustomDesc), APP_DESC_FORMAT, "2.0.0");
    CHECK(app_desc_find(image, sizeof(image), version) && strcmp(version, "2.0.0") == 0);
    CHECK(!app_desc_find(image, sizeof(image) - 4U, version));
    // None (an image before 0.5.24), half a magic, another format, empty or
    // unterminated version.
    memset(image, 0xFF, sizeof(image));
    CHECK(!app_desc_find(image, sizeof(image), version));
    put_desc(image, 288, APP_DESC_FORMAT, "0.5.24");
    image[292] ^= 1U;
    CHECK(!app_desc_find(image, sizeof(image), version));
    memset(image, 0xFF, sizeof(image));
    put_desc(image, 288, APP_DESC_FORMAT + 1U, "0.5.24");
    CHECK(!app_desc_find(image, sizeof(image), version));
    memset(image, 0xFF, sizeof(image));
    put_desc(image, 288, APP_DESC_FORMAT, "");
    CHECK(!app_desc_find(image, sizeof(image), version));
    memset(image, 0xFF, sizeof(image));
    put_desc(image, 288, APP_DESC_FORMAT, "0123456789012345678901234567"); // 28 > 23
    CHECK(!app_desc_find(image, sizeof(image), version));
    // Too short to hold one.
    CHECK(!app_desc_find(image, sizeof(AppCustomDesc) - 1U, version));
}

int main(void)
{
    test_desc();
    test_boot();
    test_health();
    test_rejected();
    if (failures)
    {
        printf("%d FAILED\n", failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
