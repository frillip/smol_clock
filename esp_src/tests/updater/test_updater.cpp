/*
 * The updater (src/net/updater.cpp) with downloads that fail: each of the
 * PIC's application and SPL, the ESP's image and the manifest tried again
 * after a minute, three times in all; the rest installed without what was
 * not got; an automatic update that missed something started again an hour
 * later, once; the same after an ESP update's restart; and the failure kept
 * in NVS.
 *
 * The network task, picfw and the PIC are fakes: a request fails as often
 * as the test says, a PIC update is done at once. A restart is the updater's
 * state as at start-up, with NVS and picfw kept.
 */
#include <string.h>
#include <string>

#include "../../src/net/updater.cpp"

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

// ---- The platform ------------------------------------------------------------
uint32_t fake_millis;
std::map<std::string, std::vector<unsigned char>> fake_nvs;
int nvs_writes;
EspClass ESP;
FakeUpdate Update;
FakeWiFi WiFi;
UserPrefs user_prefs;
const char root_ca_pem[] = "";
static Stream console;

Stream *console_stream(void)
{
    return &console;
}
void console_printf(const char *format, ...)
{
    char text[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    console.out += text;
}
void user_prefs_set_string(char *, const char *)
{
}
bool esp_time_utc_now(uint32_t *utc)
{
    *utc = 1798863645U + fake_millis / 1000U; // 2027-01-02T04:20:45Z
    return true;
}
uint32_t wifi_link_clock_id(void)
{
    return 0x06D4D0U;
}
bool app_image_pending(void)
{
    return false;
}
const char *app_image_rejected(void)
{
    return "";
}
void app_image_note_install(const char *, bool)
{
}
bool app_version_rejected(const char *, const char *)
{
    return false;
}
String net_url_host(const char *host)
{
    return String(host);
}
void net_get_describe(const NetGet *, char *text, size_t size)
{
    snprintf(text, size, "no connection");
}
void net_timing_print(Stream *output, const NetTiming *)
{
    output->printf("(timing)\n");
}

// ---- The files ------------------------------------------------------------------
typedef struct
{
    const char *url;
    uint32_t version;
    uint32_t size;
    int fail;     // requests still to fail
    int status;   // ... with this HTTP status, or 0: no connection
    bool cut;     // ... or: half the body only
    bool no_dns;  // ... or: the name does not resolve
    int requests; // made
} File;

enum
{
    MANIFEST,
    PIC,
    SPL,
    ESP_IMAGE,
    FILES
};
static File files[FILES];

static void file_digest(const File *file, uint8_t digest[SHA256_BYTES])
{
    Sha256 sha;
    uint32_t index;
    uint8_t byte = (uint8_t)file->version;

    sha256_start(&sha);
    for (index = 0; index < file->size; index++)
    {
        sha256_update(&sha, &byte, 1);
    }
    sha256_finish(&sha, digest);
}


static std::string component(const char *name, const File *file)
{
    char text[400];
    char hex[2 * SHA256_BYTES + 1];
    uint8_t digest[SHA256_BYTES];
    int index;

    file_digest(file, digest);
    for (index = 0; index < SHA256_BYTES; index++)
    {
        snprintf(hex + 2 * index, 3, "%02x", digest[index]);
    }
    snprintf(text, sizeof(text),
             "\"%s\": {\"version\": \"%u.%u.%u\", \"url\": \"%s\", \"size\": %u, \"sha256\": \"%s\"}",
             name, file->version >> 16, file->version >> 8 & 255U, file->version & 255U, file->url,
             file->size, hex);
    return text;
}


static std::string manifest_text(void)
{
    return "{\"format\": 2, \"configurations\": [{\"hardware\": \"v2\", " +
           component("esp", &files[ESP_IMAGE]) + ", " + component("pic", &files[PIC]) + ", " +
           component("pic_spl", &files[SPL]) + "}]}";
}

// ---- The network task --------------------------------------------------------
static bool job_running;
static NetJob job;
static uint32_t job_id;

bool net_task_busy(void)
{
    return job_running;
}
bool net_task_clock_ready(void)
{
    return true;
}
uint32_t net_task_progress(void)
{
    return 0;
}
void net_task_release(NetResult *result)
{
    free(result->body);
}
bool net_task_start(const NetJob *wanted, uint32_t *id)
{
    CHECK(!job_running);
    job = *wanted;
    job_running = true;
    *id = ++job_id;
    return true;
}
bool net_task_take(uint32_t id, NetResult *result)
{
    File *file = NULL;
    int index;

    CHECK(job_running && id == job_id);
    job_running = false;
    *result = NetResult();
    for (index = 0; index < FILES; index++)
    {
        if (strcmp(files[index].url, job.url) == 0)
        {
            file = &files[index];
        }
    }
    CHECK(file != NULL);
    file->requests++;
    result->timing.have = true;
    result->timing.tried = 1;
    result->timing.heap_free = 91234U;
    result->timing.heap_largest = 15860U;
    if (file->fail > 0)
    {
        file->fail--;
        if (file->status != 0)
        {
            result->timing.connected[0] = true;
            result->get.status = file->status;
            return true;
        }
        if (!file->cut)
        {
            result->get.result = NET_GET_NO_CONNECTION;
            if (file->no_dns)
            {
                result->timing.tried = 0;
                return true;
            }
            result->timing.tls_error[0] = -0x7F00;
            snprintf(result->timing.tls_text[0], NET_TLS_TEXT, "SSL - Memory allocation failed");
            return true;
        }
    }
    result->timing.connected[0] = true;
    result->get.status = 200;
    if (job.sink == NULL)
    {
        std::string text = manifest_text();

        result->body = strdup(text.c_str());
        result->body_length = text.size();
        return true;
    }
    std::vector<uint8_t> bytes(file->cut && file->requests == 1 ? file->size / 2 : file->size,
                               (uint8_t)file->version);
    (void)job.sink(job.context, bytes.data(), bytes.size());
    return true;
}

// ---- picfw: two slots of each kind --------------------------------------------
static PicStoredFile slots[2][PIC_STORE_SLOTS];
static uint8_t slot_sha[2][PIC_STORE_SLOTS][SHA256_BYTES];

static int kind_index(PicFileKind kind)
{
    return kind == PIC_FILE_SPL ? 1 : 0;
}
bool pic_file_version(const char *text, uint32_t *version)
{
    unsigned major, minor, patch;

    if (sscanf(text, "%u.%u.%u", &major, &minor, &patch) != 3)
    {
        return false;
    }
    *version = major << 16 | minor << 8 | patch;
    return true;
}
bool pic_store_present(void)
{
    return true;
}
void pic_store_service(uint32_t)
{
}
bool pic_store_settled(void)
{
    return true;
}
bool pic_store_find(PicFileKind kind, uint32_t version, const uint8_t sha256[SHA256_BYTES],
                    PicStoredFile *file)
{
    int slot;

    for (slot = 0; slot < PIC_STORE_SLOTS; slot++)
    {
        const PicStoredFile *held = &slots[kind_index(kind)][slot];

        if (held->valid && held->header.version == version &&
            memcmp(slot_sha[kind_index(kind)][slot], sha256, SHA256_BYTES) == 0)
        {
            *file = *held;
            return true;
        }
    }
    return false;
}
bool pic_store_pick(PicFileKind, uint32_t, PicStoredFile *)
{
    return false;
}
bool pic_store_erase(PicFileKind kind, uint8_t slot)
{
    slots[kind_index(kind)][slot].valid = false;
    return true;
}
uint8_t pic_store_choose(PicFileKind kind, uint32_t running)
{
    return slots[kind_index(kind)][0].valid && slots[kind_index(kind)][0].header.version == running
               ? 1
               : 0;
}
PicStoreResult pic_store_begin(PicStoreWriter *into, PicFileKind kind, uint8_t slot, uint32_t bytes)
{
    memset(into, 0, sizeof(*into));
    into->kind = kind;
    into->slot = slot;
    into->expected = bytes;
    slots[kind_index(kind)][slot].valid = false; // its header's sector goes first
    return PIC_STORE_OK;
}
PicStoreResult pic_store_write(PicStoreWriter *into, const void *, uint32_t length)
{
    into->received += length;
    return PIC_STORE_OK;
}

static void hold(PicFileKind kind, uint8_t slot, const File *file)
{
    PicStoredFile *held = &slots[kind_index(kind)][slot];

    memset(held, 0, sizeof(*held));
    held->valid = true;
    held->kind = kind;
    held->slot = slot;
    held->header.version = file->version;
    held->header.sml_version = SML_PROTOCOL_MAJOR << 8;
    file_digest(file, slot_sha[kind_index(kind)][slot]);
}
PicStoreResult pic_store_finish(PicStoreWriter *from, const uint8_t *, PicStoredFile *file)
{
    CHECK(from->received == from->expected);
    hold(from->kind, from->slot, &files[from->kind == PIC_FILE_SPL ? SPL : PIC]);
    *file = slots[kind_index(from->kind)][from->slot];
    return PIC_STORE_OK;
}
const char *pic_store_result_name(PicStoreResult)
{
    return "?";
}

// ---- The PIC ------------------------------------------------------------------
static uint32_t pic_runs, spl_runs;
static PicBootOutcome app_outcome, spl_outcome;

bool pic_link_in_spl(void)
{
    return false;
}
bool pic_link_get(uint8_t class_id, uint8_t message_id, void *native, uint32_t)
{
    if (native == NULL)
    {
        return true;
    }
    if (class_id == SML_CLASS_STAT && message_id == SML_STAT_SYS)
    {
        SML_STAT_SYS_PAYLOAD sys = SML_STAT_SYS_PAYLOAD();

        sys.pic_version = pic_runs;
        memcpy(native, &sys, sizeof(sys));
        return true;
    }
    SML_BOOT_STATUS_PAYLOAD boot_status = SML_BOOT_STATUS_PAYLOAD();

    boot_status.spl_version = spl_runs;
    boot_status.spl_state =
        SML_SPL_STATE_COMMITTED | SML_SPL_STATE_INTACT | SML_SPL_STATE_CONFIRMED;
    memcpy(native, &boot_status, sizeof(boot_status));
    return true;
}
void pic_report_version(char *text, size_t size, uint32_t version)
{
    snprintf(text, size, "%u.%u.%u", (unsigned)(version >> 16), (unsigned)(version >> 8 & 255U),
             (unsigned)(version & 255U));
}
bool pic_boot_updating(void)
{
    return false;
}
bool pic_boot_update(const PicStoredFile *file, bool, Stream *)
{
    pic_runs = file->header.version;
    app_outcome = PIC_BOOT_OUTCOME_DONE;
    return true;
}
bool pic_boot_update_spl(const PicStoredFile *file, bool, Stream *)
{
    spl_runs = file->header.version;
    spl_outcome = PIC_BOOT_OUTCOME_DONE;
    return true;
}
bool pic_boot_spl_needs_repair(void)
{
    return false;
}
bool pic_boot_repair_spl(Stream *)
{
    return false;
}
bool pic_boot_spl_result(bool *done)
{
    *done = spl_outcome == PIC_BOOT_OUTCOME_DONE;
    return true;
}
PicBootOutcome pic_boot_outcome(bool spl_update)
{
    return spl_update ? spl_outcome : app_outcome;
}

// ---- Driving it -----------------------------------------------------------------
#define V(major, minor, patch) ((uint32_t)(major) << 16 | (minor) << 8 | (patch))
#define OLD                    V(0, 6, 11)
#define NEW                    V(99, 0, 0)
#define SPL_OLD                V(1, 0, 0)
#define SPL_NEW                V(1, 1, 0)

// As the ESP starts: NVS and picfw kept, all else gone.
static void boot(void)
{
    resume_read = resuming = false;
    resume_tries = 0;
    later_pending = false;
    failure_read = false;
    memset(&failure, 0, sizeof(failure));
    day_known = false;
    op = Op();
    memset(&pass, 0, sizeof(pass));
    app_after_spl = esp_after_pic = false;
    app_outcome = spl_outcome = PIC_BOOT_OUTCOME_NONE;
    job_running = false;
    Update.begun = false;
    ESP.restarts = 0;
    fake_millis = 5000;
}


// A clock on the old versions, the SPL current and staged, as a clock is.
static void setup(void)
{
    static const File fresh[FILES] = {
        {"https://server/manifest.json", 0, 0, 0, 0, false, false, 0},
        {"https://server/pic", NEW, 2000, 0, 0, false, false, 0},
        {"https://server/spl", SPL_OLD, 500, 0, 0, false, false, 0},
        {"https://server/esp", NEW, 5000, 0, 0, false, false, 0},
    };

    memcpy(files, fresh, sizeof(files));
    memset(slots, 0, sizeof(slots));
    memset(&user_prefs, 0, sizeof(user_prefs));
    strcpy(user_prefs.fields.updater.server, "server");
    strcpy(user_prefs.fields.updater.path, "/manifest.json");
    user_prefs.fields.updater.flags.auto_enabled = 1;
    user_prefs.fields.updater.flags.auto_time = 4;
    fake_nvs.clear();
    pic_runs = OLD;
    spl_runs = SPL_OLD;
    hold(PIC_FILE_SPL, 0, &files[SPL]);
    Update = FakeUpdate();
    console.out.clear();
    boot();
}


// Seconds of loop(), and updater_service() each minute at local time (a
// second of the day; 0: none). Stops as the ESP restarts.
static void run(uint32_t seconds, uint32_t local = 0)
{
    uint32_t second;

    for (second = 0; second < seconds && ESP.restarts == 0; second++)
    {
        int pass_index;

        if (second % 60U == 0U)
        {
            updater_service(local != 0U, 86400U * 20000U + local + second);
        }
        for (pass_index = 0; pass_index < 10 && ESP.restarts == 0; pass_index++)
        {
            updater_poll(true);
            fake_millis += 100U;
        }
    }
}

#define BEFORE (4U * 3600U - 120U)

// The daily check's hour, from just before it.
static void daily(uint32_t seconds)
{
    run(120U, BEFORE - 120U); // its day known
    run(3600U + seconds, BEFORE);
}


static bool said(const char *text)
{
    return console.out.find(text) != std::string::npos;
}


static std::string downloads(void)
{
    Stream output;

    updater_print_downloads(&output, true);
    return output.out;
}


static void test_nothing_fails(void)
{
    printf("nothing fails\n");
    setup();
    daily(0);
    CHECK(pic_runs == NEW && ESP.restarts == 1);
    CHECK(files[PIC].requests == 1 && files[ESP_IMAGE].requests == 1 &&
          files[MANIFEST].requests == 1);
    CHECK(!later_pending && downloads() == "Last failed download: none\n");
}


// One component failing twice: got at the third try, all installed.
static void test_recovers(int which, const char *name)
{
    printf("%s fails twice\n", name);
    setup();
    if (which == SPL)
    {
        files[SPL].version = SPL_NEW;
    }
    files[which].fail = 2;
    daily(0);
    CHECK(files[which].requests == 3);
    CHECK(pic_runs == NEW && ESP.restarts == 1 && spl_runs == files[SPL].version);
    CHECK(said("try 2 of 3 in 60 s") && said("try 3 of 3 in 60 s"));
    CHECK(!later_pending);
    boot(); // kept over the restart
    std::string text = downloads();
    CHECK(text.find(name) != std::string::npos &&
          text.find("try 2 of 3, downloaded since") != std::string::npos);
    CHECK(text.find("no connection), TLS -0x7F00 SSL - Memory allocation failed, "
                    "heap 91234 B, largest 15860 B") != std::string::npos);
}


// All of them failing twice in one update: each has its own three tries.
static void test_all_recover(void)
{
    int index;

    printf("everything fails twice\n");
    setup();
    files[SPL].version = SPL_NEW;
    for (index = 0; index < FILES; index++)
    {
        files[index].fail = 2;
    }
    daily(0);
    for (index = 0; index < FILES; index++)
    {
        CHECK(files[index].requests == 3);
    }
    CHECK(pic_runs == NEW && spl_runs == SPL_NEW && ESP.restarts == 1 && !later_pending);
}


// A minute between tries, and the manifest not fetched again for them.
static void test_spacing(void)
{
    printf("a minute between tries\n");
    setup();
    files[PIC].fail = 99;
    updater_pull(&console);
    run(5);
    CHECK(files[PIC].requests == 1);
    run(50);
    CHECK(files[PIC].requests == 1);
    run(10);
    CHECK(files[PIC].requests == 2 && files[MANIFEST].requests == 1);
    CHECK(updater_is_running());
}


// .173 on 2027-01-01: the PIC's download fails, the SPL is staged, the ESP
// goes ahead. After the restart the PIC's is fetched, not left a day.
static void test_pic_after_restart(void)
{
    printf("the PIC's fails, the ESP's does not\n");
    setup();
    files[PIC].fail = 3;
    daily(0);
    CHECK(pic_runs == OLD && ESP.restarts == 1 && files[PIC].requests == 3);
    boot();
    run(120);
    CHECK(pic_runs == NEW && files[PIC].requests == 4 && !later_pending);

    printf("... and fails again after the restart: an hour later\n");
    setup();
    files[PIC].fail = 6;
    daily(0);
    boot();
    files[ESP_IMAGE].version = V(0, 0, 1); // what it runs now
    run(600);
    CHECK(pic_runs == OLD && files[PIC].requests == 6 && later_pending);
    CHECK(downloads().find("trying again in ") != std::string::npos);
    run(3600);
    CHECK(pic_runs == NEW && files[PIC].requests == 7 && !later_pending);
}


static void test_later_once(void)
{
    printf("the ESP's never comes: an hour later, once\n");
    setup();
    files[ESP_IMAGE].fail = 99;
    daily(4U * 3600U);
    CHECK(pic_runs == NEW && ESP.restarts == 0);
    CHECK(files[ESP_IMAGE].requests == 6 && !later_pending && !updater_is_running());
    CHECK(Update.begins == 6 && Update.aborts == 6);

    printf("the manifest never comes: the same\n");
    setup();
    files[MANIFEST].fail = 99;
    daily(4U * 3600U);
    CHECK(files[MANIFEST].requests == 6 && !later_pending && !updater_is_running());

    printf("not with automatic updates off since\n");
    setup();
    files[ESP_IMAGE].fail = 99;
    daily(0);
    CHECK(files[ESP_IMAGE].requests == 3 && later_pending);
    user_prefs.fields.updater.flags.auto_enabled = 0;
    run(3600);
    CHECK(files[ESP_IMAGE].requests == 3 && !later_pending);
}


static void test_by_hand(void)
{
    printf("by hand: files tried again, no later try, the manifest at once\n");
    setup();
    files[ESP_IMAGE].fail = 99;
    updater_pull(&console);
    run(3U * 3600U);
    CHECK(files[ESP_IMAGE].requests == 3 && pic_runs == NEW && !later_pending);
    setup();
    files[MANIFEST].fail = 1;
    updater_pull(&console);
    run(10);
    CHECK(files[MANIFEST].requests == 1 && !updater_is_running());
    CHECK(downloads().find("try ") == std::string::npos);
    setup();
    files[PIC].fail = 1;
    updater_check(&console);
    run(70);
    CHECK(files[PIC].requests == 2 && slots[0][0].valid && pic_runs == OLD);
}


static void test_kinds(void)
{
    printf("404: not again at once, but an hour later\n");
    setup();
    files[PIC].fail = 1;
    files[PIC].status = 404;
    files[ESP_IMAGE].version = V(0, 0, 1);
    daily(0);
    CHECK(files[PIC].requests == 1 && later_pending);
    run(3600);
    CHECK(files[PIC].requests == 2 && pic_runs == NEW);

    printf("503: again\n");
    setup();
    files[PIC].fail = 1;
    files[PIC].status = 503;
    daily(0);
    CHECK(files[PIC].requests == 2 && pic_runs == NEW);

    printf("cut short: again, from the start\n");
    setup();
    files[PIC].fail = 1;
    files[PIC].cut = true;
    daily(0);
    CHECK(files[PIC].requests == 2 && pic_runs == NEW);
}


static void test_no_address(void)
{
    printf("the server's name does not resolve: said so, kept so\n");
    setup();
    files[PIC].fail = 99;
    files[PIC].no_dns = true;
    updater_check(&console);
    run(200);
    CHECK(files[PIC].requests == 3 && said("PIC: no more tries"));
    CHECK(downloads().find("no connection), no address, heap 91234 B") != std::string::npos);
}


int main(void)
{
    test_nothing_fails();
    test_recovers(PIC, "PIC");
    test_recovers(SPL, "SPL");
    test_recovers(ESP_IMAGE, "ESP");
    test_recovers(MANIFEST, "Manifest");
    test_all_recover();
    test_spacing();
    test_pic_after_restart();
    test_later_once();
    test_by_hand();
    test_kinds();
    test_no_address();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
