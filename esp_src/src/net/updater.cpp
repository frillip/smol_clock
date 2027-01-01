#include "updater.h"

#include <ArduinoJson.h>
#include <Update.h>
#include <Preferences.h>
#include <WiFi.h>
#include <string.h>

#include "../console/console.h"
#include "../pic/pic_boot.h"
#include "../pic/pic_link.h"
#include "../pic/pic_report.h"
#include "../pic/pic_store.h"
#include "../settings/user_prefs.h"
#include "../timing/esp_time.h"
#include "../util/time_text.h"
#include "../version.h"
#include "app_image.h"
#include "app_image_logic.h"
#include "manifest.h"
#include "net_connect.h"
#include "net_task.h"
#include "root_ca.h"
#include "update_time.h"
#include "wifi_link.h"

extern "C"
{
#include "../pic/sml/sml.h"
}

// What a check or an update came to; above 0, the HTTP status.
enum
{
    RESULT_UPDATE_AVAILABLE = -3,
    RESULT_NO_PROFILE = -2,
    RESULT_NO_UPDATE = -1,
    RESULT_UPDATE_OK = 0,
    RESULT_HTTP_FAILED = 1,
    RESULT_WRITE_ERROR = 2,
    RESULT_JSON_PROBLEM = 3,
    RESULT_OTA_FAILED = 4,
    RESULT_SIZE = 5,   // not the size the manifest gives
    RESULT_SHA256 = 6, // not the file the manifest names
};

#define HTTP_TIMEOUT_MS       15000U
#define DOWNLOAD_IDLE_MS      30000U

// A download that failed: tried again after a minute, this often in all, in
// the same operation. An unattended update that still misses something then
// starts again from the manifest an hour later, once (then the next day).
#define DOWNLOAD_TRIES   3U
#define DOWNLOAD_WAIT_MS 60000UL
#define LATER_MS         3600000UL

typedef bool (*Sink)(void *context, const uint8_t *data, size_t length);

// The PIC's updates to follow an ESP update's restart ("update install", the
// daily check): which of the PIC's files staged before it, in NVS, kept over
// the restart into the new image (and a power cut), cleared as it is read.
#define RESUME_NAMESPACE "updater"
#define RESUME_KEY       "resume2"
#define RESUME_FORMAT    1U
#define RESUME_SPL       0x01U
#define RESUME_APP       0x02U

typedef struct
{
    uint8_t format;
    uint8_t parts; // RESUME_*: none, the manifest again once the network is up
    uint32_t spl_version;
    uint8_t spl_sha256[SHA256_BYTES];
    uint32_t app_version;
    uint8_t app_sha256[SHA256_BYTES];
} ResumeRecord;

static ResumeRecord resume_record;

static void resume_clear(void)
{
    Preferences store;

    store.begin(RESUME_NAMESPACE, false);
    if (store.isKey(RESUME_KEY))
    {
        store.remove(RESUME_KEY);
    }
    if (store.isKey("resume"))
    {
        store.remove("resume"); // the flag of 0.3.16 to 0.3.21
    }
    store.end();
}


static void resume_save(const ResumeRecord *record)
{
    Preferences store;

    store.begin(RESUME_NAMESPACE, false);
    store.putBytes(RESUME_KEY, record, sizeof(*record));
    store.end();
}


static bool resume_take(ResumeRecord *record)
{
    Preferences store;
    bool found;

    store.begin(RESUME_NAMESPACE, true);
    found = store.getBytesLength(RESUME_KEY) == sizeof(*record) &&
            store.getBytes(RESUME_KEY, record, sizeof(*record)) == sizeof(*record) &&
            record->format == RESUME_FORMAT;
    store.end();
    // The older flag means the same, without the files.
    if (!found)
    {
        store.begin(RESUME_NAMESPACE, true);
        found = store.getUChar("resume", 0) != 0;
        store.end();
        memset(record, 0, sizeof(*record));
        record->format = RESUME_FORMAT;
    }
    resume_clear();
    return found;
}

// The latest download that failed, in NVS, kept over restarts: the console's
// own account of it is gone by the morning (updater_print_downloads()).
#define FAILURE_KEY    "failure"
#define FAILURE_FORMAT 1U

typedef struct
{
    uint8_t format;
    uint8_t attempt; // of DOWNLOAD_TRIES, 0 if none of them
    bool recovered;  // downloaded since
    char what[24];   // "PIC 0.7.5"
    uint32_t utc;    // 0: not known
    char reason[192];
} FailureRecord;

static FailureRecord failure;
static bool failure_read;

static void failure_load(void)
{
    Preferences store;

    if (failure_read)
    {
        return;
    }
    failure_read = true;
    store.begin(RESUME_NAMESPACE, true);
    if (store.getBytesLength(FAILURE_KEY) != sizeof(failure) ||
        store.getBytes(FAILURE_KEY, &failure, sizeof(failure)) != sizeof(failure) ||
        failure.format != FAILURE_FORMAT)
    {
        memset(&failure, 0, sizeof(failure));
    }
    store.end();
}


static void failure_save(void)
{
    Preferences store;

    store.begin(RESUME_NAMESPACE, false);
    store.putBytes(FAILURE_KEY, &failure, sizeof(failure));
    store.end();
}


static bool resume_read;
static bool resuming; // after the restart, until the PIC's updates start
static uint8_t resume_tries;
static uint32_t resume_ms;
static bool available;
static bool pic_available;
// The last check, for STAT-UPDATE (updater_status()).
static uint8_t check_result = SML_UPDATE_RESULT_NONE;
static uint32_t check_utc;
static uint32_t esp_offered;
static uint32_t pic_offered;
static uint32_t spl_offered;
static bool day_known;
static uint32_t checked_day; // day number of the last automatic check (update_time_due)
static bool later_pending;   // an unattended update to start again at later_ms + LATER_MS
static uint32_t later_ms;
static char last_address[48]; // the server the latest request connected to
static char last_failure[64]; // why it failed, if it did
static NetTiming last_timing; // the latest request's parts, timed (net_connect.h)

static String url(void)
{
    return String("https://") + net_url_host(user_prefs.fields.updater.server) +
           user_prefs.fields.updater.path;
}


void updater_set_server(const char *server)
{
    user_prefs_set_string(user_prefs.fields.updater.server, server);
}


void updater_set_path(const char *path)
{
    String value = path;

    if (!value.startsWith("/"))
    {
        value = "/" + value;
    }
    user_prefs_set_string(user_prefs.fields.updater.path, value.c_str());
}


void updater_set_config(const char *config)
{
    user_prefs_set_string(user_prefs.fields.updater.config,
                          strcmp(config, "default") == 0 ? UPDATER_CONFIG_DEFAULT : config);
}


static void print_version(Stream *output)
{
    output->printf("ESP version: %s", ESP_VERSION);
    if (user_prefs.fields.updater.config[0] != '\0')
    {
        output->printf("_%s", user_prefs.fields.updater.config);
    }
    output->printf("\n");
}


static const char *result_name(int code)
{
    switch (code)
    {
    case RESULT_UPDATE_AVAILABLE: return "update available, not installed";
    case RESULT_NO_PROFILE: return "no configuration for this clock";
    case RESULT_NO_UPDATE: return "no update for this version";
    case RESULT_UPDATE_OK: return "update installed, restart to use it";
    case RESULT_HTTP_FAILED: return "HTTP request failed";
    case RESULT_WRITE_ERROR: return "write error";
    case RESULT_JSON_PROBLEM: return "invalid manifest";
    case RESULT_OTA_FAILED: return "update failed (no OTA partition?)";
    case RESULT_SIZE: return "not the size the manifest gives";
    case RESULT_SHA256: return "SHA-256 wrong: not the file the manifest names";
    default: return code > 0 ? "unexpected HTTP status" : "unknown error";
    }
}


static void print_result(Stream *output, const char *what, int result)
{
    output->printf("%s: %d (%s", what, result, result_name(result));
    if ((result == RESULT_HTTP_FAILED || result == RESULT_JSON_PROBLEM ||
         result == RESULT_WRITE_ERROR) &&
        last_failure[0] != '\0')
    {
        output->printf(": %s", last_failure);
    }
    output->printf(")");
    if (last_address[0] != '\0')
    {
        output->printf(", %s", last_address);
    }
    output->printf("\n");
    if (last_timing.have)
    {
        output->printf("  took: ");
        net_timing_print(output, &last_timing);
    }
}

// ---- Requests, in the network task (net_task.h) --------------------------------
//
// Every request runs in the network task, so loop() (the console, SML, Telnet,
// TIME-NTP) carries on through the handshakes and downloads: the manifest
// as a body job, each file as a stream job whose bytes go straight to
// picfw or the OTA slot from the task, their size and SHA-256 checked there
// as they pass. The operation that asked (Op, below) takes each result on a
// later pass and goes on.

// A download under way: what the manifest says of it, and what has come.
// Touched only by the task while its job runs, by loop() only after.
typedef struct
{
    Sha256 sha;
    uint32_t total;  // the manifest's size
    uint32_t offset; // written so far
    bool too_long;   // more came than the manifest says
    uint8_t expected[SHA256_BYTES];
    Sink sink;
    void *context;
} Download;

static Download download_state;

// An operation: a command's, the daily check's, or the PIC's updates' after
// an ESP update's restart (Operations, below). One at a time.
typedef enum
{
    OP_NONE,
    OP_CHECK,  // "update check"
    OP_PULL,   // "update install"
    OP_AUTO,   // the daily check
    OP_RESUME, // after an ESP update's restart, without the files staged
    OP_ESP,    // "update esp", or the ESP's image after the PIC's updates
    OP_PIC,    // "update pic"
    OP_SPL,    // "update spl"
} OpKind;

typedef enum
{
    STEP_FETCH, // the manifest
    STEP_STAGE, // the PIC's files no slot holds, into picfw
    STEP_ESP,   // the ESP's image, into the other OTA slot
} OpStep;

#define STAGE_APP 0x01U
#define STAGE_SPL 0x02U

typedef struct
{
    OpKind kind;
    OpStep step;
    bool force;
    bool waiting;          // its job started, the result awaited
    uint32_t job;          // the job's id (net_task_start)
    ManifestEntry entry;   // fetched
    uint8_t stage;         // STAGE_*: still to be looked at
    PicFileKind file_kind; // the file being staged
    uint8_t slot;          // ... into this slot
    bool restart;          // the ESP's: restart once installed
    bool then_pic;         // ... and the PIC's updates follow
    int percent;           // of the download, last said
    bool clock_wait;       // the manifest's request waits for the clock (below)
    uint32_t clock_wait_ms;
    uint8_t tries;         // of the download under way, failed
    bool retry_wait;       // ... and waiting to be tried again
    uint32_t retry_ms;
    bool unattended;       // nobody asked: the daily check, or after an ESP update's restart
    bool later;            // ... an hour after one that missed something
} Op;

// An operation's first request waits this long at most for the clock to be
// set for certificates (net_task_clock_ready), then is tried and fails
// "the clock is not set yet" as before.
#define CLOCK_WAIT_MS 120000UL

static Op op;

static bool download_sink(void *context, const uint8_t *data, size_t length)
{
    Download *download = (Download *)context;

    if (length > download->total - download->offset)
    {
        download->too_long = true;
        return false;
    }
    sha256_update(&download->sha, data, length);
    if (!download->sink(download->context, data, length))
    {
        return false;
    }
    download->offset += (uint32_t)length;
    return true;
}


// A request's address and timing, kept for the result line (print_result).
static void note_request(const NetResult *done)
{
    last_timing = done->timing;
    if (done->get.have_address)
    {
        snprintf(last_address, sizeof(last_address), "%s",
                 done->get.address.toString().c_str());
    }
    if (done->get.result != NET_GET_OK)
    {
        net_get_describe(&done->get, last_failure, sizeof(last_failure));
    }
}


// A download job's result: RESULT_UPDATE_OK only for the whole file the
// manifest names, else why not (an HTTP status above 0).
static int download_result(const NetResult *done)
{
    uint8_t digest[SHA256_BYTES];
    Download *download = &download_state;

    note_request(done);
    if (done->get.result == NET_GET_OK && done->get.status != 200)
    {
        return done->get.status > 0 ? done->get.status : RESULT_HTTP_FAILED;
    }
    if (done->get.result == NET_GET_SINK)
    {
        return download->too_long ? RESULT_SIZE : RESULT_WRITE_ERROR;
    }
    if (done->get.result != NET_GET_OK)
    {
        if (download->offset != 0)
        {
            snprintf(last_failure, sizeof(last_failure), "%lu of %lu bytes",
                     (unsigned long)download->offset, (unsigned long)download->total);
            return RESULT_WRITE_ERROR;
        }
        return RESULT_HTTP_FAILED;
    }
    if (download->offset != download->total)
    {
        snprintf(last_failure, sizeof(last_failure), "%lu of %lu bytes",
                 (unsigned long)download->offset, (unsigned long)download->total);
        return RESULT_SIZE;
    }
    sha256_finish(&download->sha, digest);
    return memcmp(digest, download->expected, SHA256_BYTES) == 0 ? RESULT_UPDATE_OK
                                                                : RESULT_SHA256;
}


// Trying again can help: not a file or configuration that is not there, nor an
// ESP without a slot for it. (An hour later even those may have changed.)
static bool result_may_pass(int result)
{
    switch (result)
    {
    case RESULT_HTTP_FAILED:
    case RESULT_WRITE_ERROR:
    case RESULT_JSON_PROBLEM:
    case RESULT_SIZE:
    case RESULT_SHA256: return true;
    default: return result == 408 || result == 429 || result >= 500;
    }
}


// An unattended update missed something: the whole of it again in an hour,
// if automatic updates are on.
static void later_schedule(void)
{
    if (!user_prefs.fields.updater.flags.auto_enabled)
    {
        return;
    }
    later_pending = true;
    later_ms = millis();
    console_printf("Update: trying again in %lu min\n", (unsigned long)(LATER_MS / 60000UL));
}


// A failed request's result and why, with what a TLS handshake needs: its
// error, and the heap as the request began. attempt: 0, not one of
// DOWNLOAD_TRIES.
static void failure_note(const char *what, const char *version, int result, const char *detail,
                         uint8_t attempt)
{
    size_t used;
    uint8_t index;
    uint32_t utc;

    failure_load();
    memset(&failure, 0, sizeof(failure));
    failure.format = FAILURE_FORMAT;
    failure.attempt = attempt;
    failure.utc = esp_time_utc_now(&utc) ? utc : 0U;
    snprintf(failure.what, sizeof(failure.what), "%s%s%s", what, version[0] != '\0' ? " " : "",
             version);
    used = (size_t)snprintf(failure.reason, sizeof(failure.reason), "%d (%s%s%s)", result,
                            result_name(result), detail[0] != '\0' ? ": " : "", detail);
    if (last_timing.have && last_timing.tried == 0 && used < sizeof(failure.reason))
    {
        used += (size_t)snprintf(failure.reason + used, sizeof(failure.reason) - used,
                                 ", no address"); // the name did not resolve
    }
    for (index = 0; last_timing.have && index < last_timing.tried && index < NET_ADDRESSES; index++)
    {
        if (!last_timing.connected[index] && last_timing.tls_error[index] != 0 &&
            used < sizeof(failure.reason))
        {
            int error = last_timing.tls_error[index];

            used += (size_t)snprintf(failure.reason + used, sizeof(failure.reason) - used,
                                     ", TLS %s0x%04X %s", error < 0 ? "-" : "",
                                     (unsigned)(error < 0 ? -error : error),
                                     last_timing.tls_text[index]);
        }
    }
    // Last, so cut short last: it is the part worth most.
    if (last_timing.have && last_timing.heap_free != 0U)
    {
        char heap[48];
        size_t length = (size_t)snprintf(heap, sizeof(heap), ", heap %lu B, largest %lu B",
                                         (unsigned long)last_timing.heap_free,
                                         (unsigned long)last_timing.heap_largest);

        if (used + length >= sizeof(failure.reason))
        {
            used = sizeof(failure.reason) - length - 1U;
        }
        memcpy(failure.reason + used, heap, length + 1U);
    }
    failure_save();
}


// A download that failed, noted: true if it is to be tried again
// (op_service() waits), false if that was the last try or trying again
// cannot help. Then an unattended update starts again later.
static bool op_retry(const char *what, const char *version, int result, const char *detail)
{
    failure_note(what, version, result, detail, op.tries + 1U);
    op.tries++;
    if (result_may_pass(result) && op.tries < DOWNLOAD_TRIES)
    {
        op.retry_wait = true;
        op.retry_ms = millis();
        console_printf("%s: try %u of %u in %lu s\n", what, op.tries + 1U, DOWNLOAD_TRIES,
                       (unsigned long)(DOWNLOAD_WAIT_MS / 1000UL));
        return true;
    }
    console_printf("%s: no more tries\n", what);
    op.tries = 0;
    if (op.unattended && !op.later)
    {
        later_schedule();
    }
    return false;
}


// A download that worked: what failed before it has come, if it was this.
static void op_downloaded(const char *what, const char *version)
{
    char text[sizeof(failure.what)];

    op.tries = 0;
    failure_load();
    snprintf(text, sizeof(text), "%s%s%s", what, version[0] != '\0' ? " " : "", version);
    if (failure.format == FAILURE_FORMAT && !failure.recovered && strcmp(failure.what, text) == 0)
    {
        failure.recovered = true;
        failure_save();
    }
}


// The manifest job's result: RESULT_UPDATE_OK with the configuration for
// this clock in *entry.
static int manifest_result(const NetResult *done, ManifestEntry *entry)
{
    JsonDocument doc;
    DeserializationError error;
    ManifestResult result;

    note_request(done);
    if (done->get.result != NET_GET_OK)
    {
        return RESULT_HTTP_FAILED;
    }
    if (done->get.status != 200)
    {
        return done->get.status;
    }
    if (done->body == NULL || done->body_length == 0)
    {
        snprintf(last_failure, sizeof(last_failure), "%s",
                 done->body == NULL ? "out of memory" : "empty");
        return RESULT_JSON_PROBLEM;
    }
    error = deserializeJson(doc, done->body, done->body_length);
    if (error)
    {
        snprintf(last_failure, sizeof(last_failure), "%s", error.c_str());
        return RESULT_JSON_PROBLEM;
    }
    result = manifest_select(doc, UPDATER_HARDWARE, user_prefs.fields.updater.config,
                             WiFi.macAddress().c_str(), entry, last_failure, sizeof(last_failure));
    if (result == MANIFEST_INVALID)
    {
        return RESULT_JSON_PROBLEM;
    }
    return result == MANIFEST_NO_ENTRY ? RESULT_NO_PROFILE : RESULT_UPDATE_OK;
}

// ---- What is due ------------------------------------------------------------

// The ESP's image offered is newer, or, with any_version, offered at all:
// a forced install takes it whatever its version, the same one included
// (a rebuild under the same version, or a damaged image to be replaced).
// Not the version this ESP rolled back from (app_image.h), unless forced.
static bool esp_due(const ManifestEntry *entry, bool any_version)
{
    int order = 0;

    return entry->esp.present && manifest_compare_versions(entry->esp.version, ESP_VERSION, &order) &&
           (any_version || (order > 0 && !app_version_rejected(app_image_rejected(),
                                                                entry->esp.version)));
}


// The PIC's application as the PIC reports it: STAT-SYS from the running
// application, or BOOT-STATUS from the SPL (0: none there). False if the
// PIC has not been heard from.
// The PIC as heard when an operation's install is decided (note_pic), and
// again whenever a pass of the PIC's updates starts.
static bool pic_heard;
static uint32_t pic_version_heard; // 0: in its SPL without a valid application

static bool pic_running_version(uint32_t *version)
{
    SML_STAT_SYS_PAYLOAD sys;
    SML_BOOT_STATUS_PAYLOAD status;

    if (pic_link_in_spl() &&
        pic_link_get(SML_CLASS_BOOT, SML_BOOT_STATUS, &status, PIC_LINK_STATE_TIMEOUT_MS))
    {
        *version = (status.flags & SML_BOOT_FLAG_IMAGE_OK) != 0U ? status.app_version : 0U;
        return true;
    }
    if (!pic_link_in_spl() &&
        pic_link_get(SML_CLASS_STAT, SML_STAT_SYS, &sys, PIC_LINK_STATE_TIMEOUT_MS))
    {
        *version = sys.pic_version;
        return true;
    }
    return false;
}


static void note_pic(void)
{
    pic_heard = pic_running_version(&pic_version_heard);
    if (!pic_heard)
    {
        pic_version_heard = 0;
    }
}


typedef enum
{
    PIC_NOT_OFFERED,
    PIC_NOT_HEARD, // the PIC's version is not known
    PIC_CURRENT,
    PIC_DUE,
} PicDue;

static PicDue pic_due(const ManifestEntry *entry, bool force, uint32_t *running)
{
    uint32_t offered;

    *running = 0;
    if (!entry->pic.present || !pic_file_version(entry->pic.version, &offered))
    {
        return PIC_NOT_OFFERED;
    }
    if (!pic_heard)
    {
        return force ? PIC_DUE : PIC_NOT_HEARD;
    }
    *running = pic_version_heard;
    if (!force && offered <= *running)
    {
        return PIC_CURRENT;
    }
    return PIC_DUE;
}

// The PIC's SPL as last reported: any BOOT-STATUS since the ESP started (the
// SPL's own at each reset, the application's to an SPL update's STATUS).
// trusted: committed, intact, confirmed and not rejected. False if none.
static bool spl_running(uint32_t *version, bool *trusted)
{
    SML_BOOT_STATUS_PAYLOAD status;
    const uint8_t wanted = SML_SPL_STATE_COMMITTED | SML_SPL_STATE_INTACT | SML_SPL_STATE_CONFIRMED;

    if (!pic_link_get(SML_CLASS_BOOT, SML_BOOT_STATUS, &status, UINT32_MAX))
    {
        return false;
    }
    *version = status.spl_version;
    *trusted = (status.spl_state & (wanted | SML_SPL_STATE_REJECTED)) == wanted;
    return true;
}


typedef enum
{
    SPL_NOT_OFFERED,
    SPL_NOT_KNOWN, // no BOOT-STATUS heard: the update's STATUS decides
    SPL_CURRENT,
    SPL_DUE,
} SplDue;

static SplDue spl_due(const ManifestEntry *entry, bool force, uint32_t *running)
{
    uint32_t offered;
    bool trusted = false;

    *running = 0;
    if (!entry->pic_spl.present || !pic_file_version(entry->pic_spl.version, &offered))
    {
        return SPL_NOT_OFFERED;
    }
    if (!spl_running(running, &trusted))
    {
        return force ? SPL_DUE : SPL_NOT_KNOWN;
    }
    if (!force && trusted && offered <= *running)
    {
        return SPL_CURRENT;
    }
    return SPL_DUE;
}

// ---- Installing ----------------------------------------------------------------

static bool esp_sink(void *context, const uint8_t *data, size_t length)
{
    (void)context;
    return Update.write((uint8_t *)data, length) == length;
}


static bool pic_sink(void *context, const uint8_t *data, size_t length)
{
    PicStoreWriter *writer = (PicStoreWriter *)context;

    return pic_store_write(writer, data, (uint32_t)length) == PIC_STORE_OK;
}


// A PIC file the manifest names, needed now (to install it) but not staged.
// Downloads are made before any install is decided (the operation's STAGE
// step, Op below); one still missing here is one whose download failed,
// already reported. False, always.
static bool not_staged(const ManifestComponent *component, const char *what, Stream *output)
{
    output->printf("%s: %s not staged (its download failed)\n", what, component->version);
    return false;
}


// A staged file the PIC can take: the SML major this ESP speaks.
static bool pic_compatible(const PicStoredFile *file, Stream *output)
{
    if (file->header.sml_version >> 8 != SML_PROTOCOL_MAJOR)
    {
        output->printf("PIC update: the application speaks SML %u, this ESP %u\n",
                       file->header.sml_version >> 8, (unsigned)SML_PROTOCOL_MAJOR);
        return false;
    }
    return true;
}


// The PIC's application into picfw, unless a slot holds it already, checked.
// False, said why, if there is no usable file.
static bool stage_app(const ManifestEntry *entry, uint32_t running, PicStoredFile *file,
                      Stream *output)
{
    uint32_t offered = 0;

    (void)pic_file_version(entry->pic.version, &offered);
    if (!pic_store_present())
    {
        output->printf("PIC update: no picfw partition: reflash the ESP over USB\n");
        return false;
    }
    if (pic_store_find(PIC_FILE_APP, offered, entry->pic.sha256, file))
    {
        output->printf("PIC update: %s already staged in slot %u\n", entry->pic.version,
                       file->slot);
    }
    else
    {
        (void)running;
        return not_staged(&entry->pic, "PIC update", output);
    }
    if (file->header.version != offered)
    {
        (void)pic_store_erase(PIC_FILE_APP, file->slot);
        output->printf("PIC update: the file holds another version than the manifest says: slot "
                       "%u emptied\n",
                       file->slot);
        return false;
    }
    return pic_compatible(file, output);
}


// The application's update after an SPL update (automatic, "update install",
// an SPL repaired first): its staged file, once no PIC update runs.
static bool app_after_spl;
static PicStoredFile chained_app;
static bool chained_force;

// One pass of the PIC's updates ("update install", the daily check, after an
// ESP update's restart): its files, what was started, and a second try. A
// pass that ends in failure is tried once more, once the PIC answers again
// (its application or its SPL), or after PASS_WAIT_MS whatever: the first
// pass's own retries cover a lost frame, this covers a PIC that reset or
// stalled part-way. Not after a failure trying again cannot help
// (pic_boot_outcome() PERMANENT).
#define PASS_TRIES   2U
#define PASS_WAIT_MS 60000U

typedef struct
{
    bool active;     // started, and not yet judged
    bool waiting;    // judged a failure: to try again
    uint8_t tries;   // passes started
    uint32_t failed_ms;
    bool have_spl;
    bool have_app;
    PicStoredFile spl_file;
    PicStoredFile app_file;
    bool spl_started;
    bool app_wanted;  // the application is to be installed in this pass
    bool app_started; // ... and its update started
} PicPass;

static PicPass pass;

// An application file installed, run by pic_boot. An SPL that the
// application last reported missing, rejected or unconfirmed is installed
// again first, and the application chained after it. False, said why, if
// not started.
static bool start_app(const PicStoredFile *file, bool force, Stream *output)
{
    if (pic_boot_updating())
    {
        output->printf("PIC update: one is running already\n");
        return false;
    }
    if (pic_boot_spl_needs_repair() && pic_boot_repair_spl(output))
    {
        chained_app = *file;
        chained_force = force;
        app_after_spl = true;
        output->printf("PIC update: the application follows the SPL\n");
        return true;
    }
    if (!pic_boot_update(file, force, output))
    {
        return false;
    }
    pass.app_started = true;
    return true;
}


static bool install_pic(const ManifestEntry *entry, uint32_t running, bool force, Stream *output)
{
    PicStoredFile file;

    return stage_app(entry, running, &file, output) && start_app(&file, force, output);
}


// The PIC's SPL into picfw, unless a slot holds it already; then its install
// from there through the application, run by pic_boot. False, said why, if
// not started.
static bool install_spl(const ManifestEntry *entry, bool force, Stream *output)
{
    PicStoredFile file;
    uint32_t offered = 0;
    uint32_t running = 0;
    bool trusted;

    (void)pic_file_version(entry->pic_spl.version, &offered);
    if (!pic_store_present())
    {
        output->printf("SPL update: no picfw partition: reflash the ESP over USB\n");
        return false;
    }
    if (pic_boot_updating())
    {
        output->printf("SPL update: a PIC update is running already\n");
        return false;
    }
    if (pic_store_find(PIC_FILE_SPL, offered, entry->pic_spl.sha256, &file))
    {
        output->printf("SPL update: %s already staged in SPL slot %u\n", entry->pic_spl.version,
                       file.slot);
    }
    else
    {
        (void)running;
        (void)trusted;
        return not_staged(&entry->pic_spl, "SPL update", output);
    }
    if (file.header.version != offered)
    {
        (void)pic_store_erase(PIC_FILE_SPL, file.slot);
        output->printf("SPL update: the file holds another version than the manifest says: SPL "
                       "slot %u emptied\n",
                       file.slot);
        return false;
    }
    return pic_boot_update_spl(&file, force, output);
}


// The PIC's files, staged: an SPL update, then the application chained
// after it if it is newer than the one the PIC runs; else the application
// alone if newer. Either may be absent. One pass (PicPass).
static void pass_run(Stream *output)
{
    const PicStoredFile *spl_file = pass.have_spl ? &pass.spl_file : NULL;
    const PicStoredFile *app_file = pass.have_app ? &pass.app_file : NULL;

    pass.tries++;
    pass.waiting = false;
    pass.spl_started = false;
    pass.app_wanted = false;
    pass.app_started = false;
    note_pic();
    if (spl_file != NULL && pic_boot_update_spl(spl_file, false, output))
    {
        pass.spl_started = true;
        if (app_file != NULL)
        {
            chained_app = *app_file;
            chained_force = false;
            app_after_spl = true;
            pass.app_wanted = true;
        }
    }
    else if (app_file == NULL)
    {
        // nothing more
    }
    else if (pic_heard && app_file->header.version <= pic_version_heard)
    {
        output->printf("PIC: the application staged is not newer than the one it runs\n");
    }
    else if (pic_compatible(app_file, output))
    {
        pass.app_wanted = true;
        (void)start_app(app_file, false, output);
    }
    pass.active = pass.spl_started || pass.app_wanted;
}


static void pic_updates_from(const PicStoredFile *spl_file, const PicStoredFile *app_file,
                             Stream *output)
{
    memset(&pass, 0, sizeof(pass));
    if (spl_file != NULL)
    {
        pass.spl_file = *spl_file;
        pass.have_spl = true;
    }
    if (app_file != NULL)
    {
        pass.app_file = *app_file;
        pass.have_app = true;
    }
    pass_run(output);
}


// The PIC's updates in order from the manifest: its SPL when offered and
// not known to be current (the update's own STATUS ends it at once if it
// is), then the application if newer. Both staged first.
static void pic_updates(const ManifestEntry *entry, Stream *output)
{
    uint32_t running_version;
    uint32_t offered = 0;
    PicStoredFile spl_file;
    PicStoredFile app_file;
    SplDue due = spl_due(entry, false, &running_version);
    bool have_spl = false;
    bool have_app = false;

    if ((due == SPL_DUE || due == SPL_NOT_KNOWN) && pic_store_present())
    {
        // Staged by the operation's STAGE step if it could be.
        have_spl = pic_file_version(entry->pic_spl.version, &offered) &&
                   pic_store_find(PIC_FILE_SPL, offered, entry->pic_spl.sha256, &spl_file);
    }
    if (pic_due(entry, false, &running_version) == PIC_DUE)
    {
        have_app = stage_app(entry, running_version, &app_file, output);
    }
    if (!have_spl && !have_app)
    {
        return;
    }
    pic_updates_from(have_spl ? &spl_file : NULL, have_app ? &app_file : NULL, output);
}


// Something for the PIC to do: its SPL offered and not known current, or
// its application due.
static bool pic_wanted(const ManifestEntry *entry)
{
    uint32_t running_version;
    SplDue due = spl_due(entry, false, &running_version);

    return due == SPL_DUE || due == SPL_NOT_KNOWN ||
           pic_due(entry, false, &running_version) == PIC_DUE;
}


// The ESP's update after the PIC's (PIC first, install_due()): its entry,
// once no PIC update runs or is chained.
static bool esp_after_pic;
static ManifestEntry chained_esp;
static bool chained_unattended; // as the operation it came from (Op)
static bool chained_later;

static void install_esp_reported(Stream *output, const ManifestEntry *entry, bool restart,
                                 bool then_pic);

// The application's update once the SPL's has ended.
static void chain_app(Stream *output)
{
    bool done = false;

    if (!app_after_spl || pic_boot_updating())
    {
        return;
    }
    app_after_spl = false;
    if (!pic_boot_spl_result(&done) || !done)
    {
        console_printf("PIC update: not after an SPL update that did not finish\n");
        return;
    }
    note_pic();
    if (!chained_force && pic_heard && chained_app.header.version <= pic_version_heard)
    {
        console_printf("PIC: the application is up to date\n");
        pass.app_wanted = false;
        return;
    }
    if (pic_compatible(&chained_app, output) &&
        pic_boot_update(&chained_app, chained_force, output))
    {
        pass.app_started = true;
    }
}


// A pass's outcome once nothing of it runs: what it started done, else tried
// again once (PicPass).
static void pass_service(Stream *output)
{
    PicBootOutcome outcome;
    bool failed = false;
    bool permanent = false;

    if (!pass.active || app_after_spl || pic_boot_updating())
    {
        return;
    }
    if (!pass.waiting)
    {
        if (pass.spl_started)
        {
            outcome = pic_boot_outcome(true);
            failed = outcome != PIC_BOOT_OUTCOME_DONE;
            permanent = outcome == PIC_BOOT_OUTCOME_PERMANENT;
        }
        if (pass.app_wanted && !permanent)
        {
            outcome = pass.app_started ? pic_boot_outcome(false) : PIC_BOOT_OUTCOME_FAILED;
            failed = failed || outcome != PIC_BOOT_OUTCOME_DONE;
            permanent = outcome == PIC_BOOT_OUTCOME_PERMANENT;
        }
        if (!failed)
        {
            pass.active = false;
            return;
        }
        if (permanent || pass.tries >= PASS_TRIES)
        {
            pass.active = false;
            console_printf(permanent ? "PIC update: not tried again: the same file cannot do better\n"
                                     : "PIC update: failed again: \"update install\" or the next "
                                       "daily check tries once more\n");
            return;
        }
        pass.waiting = true;
        pass.failed_ms = millis();
        console_printf("PIC update: trying once more, once the PIC answers (%u s at most)\n",
                       PASS_WAIT_MS / 1000U);
        return;
    }
    note_pic();
    if (!pic_heard && millis() - pass.failed_ms < PASS_WAIT_MS)
    {
        return;
    }
    console_printf(pic_heard ? "PIC update: the PIC answers: trying again\n"
                             : "PIC update: the PIC is silent: trying again anyway\n");
    pass_run(output);
}


// Often: the application's update once the SPL's has ended, a failed pass
// tried again, and the ESP's update once the PIC's have ended.
static void chain_service(void)
{
    Stream *output = console_stream();

    chain_app(output);
    pass_service(output);
    if (esp_after_pic && !app_after_spl && !pic_boot_updating() && !pass.active &&
        op.kind == OP_NONE)
    {
        esp_after_pic = false;
        console_printf("Update: the PIC's updates have ended: the ESP's next\n");
        op.unattended = chained_unattended;
        op.later = chained_later;
        install_esp_reported(output, &chained_esp, true, false);
    }
}


// No manifest: a staged file instead, when forced or when the PIC has no
// application. The one the PIC runs (or last ran), else the newest.
static void install_offline(Stream *output, bool force)
{
    PicStoredFile file;
    char text[16];
    bool no_application = pic_heard && pic_version_heard == 0U;

    if (!pic_store_present() || pic_boot_updating() ||
        !pic_store_pick(PIC_FILE_APP, pic_heard ? pic_version_heard : 0U, &file))
    {
        output->printf("PIC: nothing staged to install without the update server\n");
        return;
    }
    pic_report_version(text, sizeof(text), file.header.version);
    if (!force && !no_application)
    {
        output->printf("PIC: \"update pic force\" installs the staged %s without the update "
                       "server\n",
                       text);
        return;
    }
    if (!pic_compatible(&file, output))
    {
        return;
    }
    output->printf("PIC update: without the update server, the staged %s from slot %u\n", text,
                   file.slot);
    (void)start_app(&file, force, output);
}

// No manifest: a staged SPL instead, forced only: the newest.
static void install_spl_offline(Stream *output, bool force)
{
    PicStoredFile file;
    char text[16];

    if (!pic_store_present() || pic_boot_updating() || !pic_store_pick(PIC_FILE_SPL, 0, &file))
    {
        output->printf("SPL: nothing staged to install without the update server\n");
        return;
    }
    pic_report_version(text, sizeof(text), file.header.version);
    if (!force)
    {
        output->printf("SPL: \"update spl force\" installs the staged %s without the update "
                       "server\n",
                       text);
        return;
    }
    output->printf("SPL update: without the update server, the staged %s from SPL slot %u\n", text,
                   file.slot);
    (void)pic_boot_update_spl(&file, force, output);
}

// ---- Commands ------------------------------------------------------------------

static void print_offers(Stream *output, const ManifestEntry *entry)
{
    uint32_t running = 0;
    char text[16];

    if (entry->esp.present)
    {
        output->printf("ESP: %s offered, %s\n", entry->esp.version,
                       esp_due(entry, false) ? "UPDATE AVAILABLE"
                       : app_version_rejected(app_image_rejected(), entry->esp.version)
                           ? "rolled back from it before: skipped"
                           : "up to date");
    }
    else
    {
        output->printf("ESP: nothing offered\n");
    }
    switch (pic_due(entry, false, &running))
    {
    case PIC_NOT_OFFERED: output->printf("PIC: nothing offered\n"); break;
    case PIC_NOT_HEARD: output->printf("PIC: %s offered, the PIC not heard from\n", entry->pic.version); break;
    case PIC_CURRENT:
        pic_report_version(text, sizeof(text), running);
        output->printf("PIC: %s offered, up to date (%s)\n", entry->pic.version, text);
        break;
    case PIC_DUE:
        pic_report_version(text, sizeof(text), running);
        output->printf("PIC: %s offered, UPDATE AVAILABLE (runs %s)\n", entry->pic.version,
                       running != 0U ? text : "nothing");
        break;
    }
    switch (spl_due(entry, false, &running))
    {
    case SPL_NOT_OFFERED: break;
    case SPL_NOT_KNOWN:
        output->printf("SPL: %s offered, the PIC's SPL not heard from (its update asks)\n",
                       entry->pic_spl.version);
        break;
    case SPL_CURRENT:
        pic_report_version(text, sizeof(text), running);
        output->printf("SPL: %s offered, up to date (%s)\n", entry->pic_spl.version, text);
        break;
    case SPL_DUE:
        pic_report_version(text, sizeof(text), running);
        output->printf("SPL: %s offered, UPDATE AVAILABLE (runs %s)\n", entry->pic_spl.version,
                       running != 0U ? text : "none");
        break;
    }
}


// The last check's result and time, for STAT-UPDATE.
static void note_check(uint8_t result)
{
    uint32_t utc;

    check_result = result;
    // 0 if the time is not known: the PIC's menu sees a change all the same
    // when the check before had a time; one more if it had none.
    check_utc = esp_time_utc_now(&utc) ? utc : check_utc + 1U;
}


static uint32_t offered(const ManifestComponent *component)
{
    uint32_t version = 0;

    if (!component->present || !pic_file_version(component->version, &version))
    {
        return 0;
    }
    return version;
}


// What is offered, said: "update check", and the first part of "update
// install" and the daily check. (The PIC's files are staged by the
// operation's STAGE step, after this.)
static void note_offers(const ManifestEntry *entry, Stream *output)
{
    uint32_t running_version;

    available = esp_due(entry, false);
    pic_available = pic_due(entry, false, &running_version) == PIC_DUE ||
                    spl_due(entry, false, &running_version) == SPL_DUE;
    esp_offered = offered(&entry->esp);
    pic_offered = offered(&entry->pic);
    spl_offered = offered(&entry->pic_spl);
    note_check(available || pic_available ? SML_UPDATE_RESULT_AVAILABLE : SML_UPDATE_RESULT_CURRENT);
    print_offers(output, entry);
}


// Everything due, once the PIC's files are staged (Op). The PIC first while this ESP is
// talking to it (heard from, in its application or its SPL): the link is
// proven, and this ESP can update the PIC whatever the new ESP turns out to
// do. Then the ESP's, chained once the PIC's have ended (chain_service()),
// whatever their result: the ESP can always update itself. The ESP first
// only when the PIC's could not start (not heard from, its file not staged,
// or the application speaking an SML major this ESP does not): then the
// PIC's follow the restart, from the staged files, installed by the new ESP.
static void install_due(const ManifestEntry *entry, Stream *output)
{
    bool esp = esp_due(entry, false);

    if (pic_wanted(entry) && pic_heard)
    {
        pic_updates(entry, output);
        if (!esp)
        {
            return;
        }
        if (pass.active)
        {
            chained_esp = *entry;
            chained_unattended = op.unattended;
            chained_later = op.later;
            esp_after_pic = true;
            output->printf("ESP: %s follows the PIC's updates\n", entry->esp.version);
            return;
        }
    }
    if (esp)
    {
        install_esp_reported(output, entry, true, true);
        return;
    }
    if (pic_wanted(entry))
    {
        pic_updates(entry, output); // not heard from: SPL_NOT_KNOWN, or forced
        return;
    }
    output->printf("Update: nothing to install\n");
}


// ---- Operations ------------------------------------------------------------------
//
// Each command, the daily check, and the PIC's updates after an ESP update's
// restart is an operation (Op), run a step at a time from updater_poll()
// while the network task makes its requests:
//
//   FETCH  the manifest;
//   STAGE  the PIC's files it names that no slot holds, one at a time,
//          straight into picfw ("update check" too, so a failed install is
//          tried again without the network);
//   then what was asked, decided as it always was, from the staged files;
//   ESP    the ESP's image into the other OTA slot, if it is installed.
//
// One at a time: a command meanwhile is refused. Everything after the
// command's own first lines goes to the console (console_stream()): the
// stream the command came on (Telnet, an SML request) may be gone by then.

// After an ESP update's restart, without the files staged: the manifest
// again once the network is up, every 30 s until it comes, RESUME_TRIES
// times at most (resume_service()).
#define RESUME_WAIT_MS 30000U
#define RESUME_TRIES   5U

static PicStoreWriter writer; // big: not on the stack

static bool op_begin(OpKind kind, bool force, Stream *output)
{
    if (op.kind != OP_NONE)
    {
        output->printf("Update: one is under way\n");
        return false;
    }
    // A check only, while this image is unproven: nothing installed over the
    // image to fall back to, nor PIC files it would leave behind.
    if (kind != OP_CHECK && app_image_pending())
    {
        output->printf("Update: not until this ESP image is confirmed (\"esp\")\n");
        return false;
    }
    op = Op();
    op.kind = kind;
    op.force = force;
    op.step = STEP_FETCH;
    return true;
}


static void op_end(void)
{
    op.kind = OP_NONE;
    op.waiting = false;
}


static void download_prepare(const ManifestComponent *component, Sink sink, void *context)
{
    Download *download = &download_state;

    memset(download, 0, sizeof(*download));
    sha256_start(&download->sha);
    download->total = component->size;
    memcpy(download->expected, component->sha256, SHA256_BYTES);
    download->sink = sink;
    download->context = context;
}


static void op_fetched(const NetResult *done);
static void op_staged(const NetResult *done);
static void op_esp_done(const NetResult *done);

static void op_finished(const NetResult *done)
{
    switch (op.step)
    {
    case STEP_FETCH: op_fetched(done); break;
    case STEP_STAGE: op_staged(done); break;
    case STEP_ESP: op_esp_done(done); break;
    }
}


// The step's request handed to the network task: a body job for the
// manifest (max_body), else a download through download_sink, its body only
// with 200. One that cannot be started ends at once, as a request that
// failed.
static void op_job(const char *address, uint32_t timeout_ms, size_t max_body)
{
    NetJob job = NetJob();
    int length = snprintf(job.url, sizeof(job.url), "%s", address);

    last_address[0] = '\0';
    last_failure[0] = '\0';
    last_timing.have = false;
    job.ca = root_ca_pem;
    job.timeout_ms = timeout_ms;
    job.max_body = max_body;
    if (max_body == 0)
    {
        job.only_status = 200;
        job.sink = download_sink;
        job.context = &download_state;
    }
    op.percent = -1;
    if (length > 0 && (size_t)length < sizeof(job.url) && net_task_start(&job, &op.job))
    {
        op.waiting = true;
        return;
    }
    NetResult failed = NetResult();

    failed.get.result = length > 0 && (size_t)length < sizeof(job.url) ? NET_GET_NO_CONNECTION
                                                                       : NET_GET_BAD_URL;
    op_finished(&failed);
}


// The next of the PIC's files to stage, its download started. None left: on
// to what was asked (op_decide()).
static void op_decide(void);

static void op_stage_next(void)
{
    Stream *output = console_stream();

    while (op.stage != 0U)
    {
        bool spl = (op.stage & STAGE_APP) == 0U; // the application's first
        const ManifestComponent *component = spl ? &op.entry.pic_spl : &op.entry.pic;
        PicFileKind kind = spl ? PIC_FILE_SPL : PIC_FILE_APP;
        PicStoredFile file;
        PicStoreResult stored;
        uint32_t offered = 0;
        uint32_t running = pic_heard ? pic_version_heard : 0U;
        bool trusted;

        op.stage &= (uint8_t)~(spl ? STAGE_SPL : STAGE_APP);
        if (!pic_store_present() || pic_boot_updating() || !component->present ||
            !pic_file_version(component->version, &offered) ||
            pic_store_find(kind, offered, component->sha256, &file))
        {
            op.tries = 0;
            continue;
        }
        if (spl)
        {
            running = 0;
            (void)spl_running(&running, &trusted);
        }
        op.file_kind = kind;
        op.slot = pic_store_choose(kind, running);
        stored = pic_store_begin(&writer, kind, op.slot, component->size);
        if (stored != PIC_STORE_OK)
        {
            output->printf("%s: staging: %s\n", spl ? "SPL" : "PIC", pic_store_result_name(stored));
            continue;
        }
        if (spl)
        {
            output->printf("PIC: downloading SPL %s into SPL slot %u\n", component->version,
                           op.slot);
        }
        else
        {
            output->printf("PIC: downloading %s%s into slot %u\n", component->version,
                           offered == running ? ", the application it runs," : "", op.slot);
        }
        download_prepare(component, pic_sink, &writer);
        op_job(component->url, DOWNLOAD_IDLE_MS, 0);
        return;
    }
    op_decide();
}


// The ESP's image: the OTA slot made ready, then its download.
static void op_esp_finish(int result);

static void op_esp_start(void)
{
    if (!Update.begin(op.entry.esp.size))
    {
        op_esp_finish(RESULT_OTA_FAILED);
        return;
    }
    download_prepare(&op.entry.esp, esp_sink, NULL);
    op_job(op.entry.esp.url, DOWNLOAD_IDLE_MS, 0);
}


// The step's request started, once the network task is free (tzinfo's may
// be running: the next pass, then).
static void op_step(void)
{
    if (net_task_busy())
    {
        return;
    }
    switch (op.step)
    {
    case STEP_FETCH: op_job(url().c_str(), HTTP_TIMEOUT_MS, MANIFEST_MAX_BYTES); break;
    case STEP_STAGE: op_stage_next(); break;
    case STEP_ESP: op_esp_start(); break;
    }
}


// A download's progress, every 10%; none for a small file (an SPL's 8 KB
// arrives in a few TLS records, each its own uneven step).
#define PROGRESS_MIN_BYTES 65536U

static void op_progress(void)
{
    uint32_t total = download_state.total;
    uint32_t got = net_task_progress();
    int percent;

    if (total < PROGRESS_MIN_BYTES)
    {
        return;
    }
    if (got > total)
    {
        got = total;
    }
    percent = (int)(100ULL * got / total);
    if (percent / 10 != op.percent / 10)
    {
        console_printf("Downloading: %lu of %lu bytes (%d%%)\n", (unsigned long)got,
                       (unsigned long)total, percent);
        op.percent = percent;
    }
}


static void op_service(void)
{
    NetResult done;

    if (op.kind == OP_NONE)
    {
        return;
    }
    // Everything after the manifest's request looks at the slots: once
    // they are checked (pic_store_service()), a few ms after a restart.
    if (!op.waiting)
    {
        if (op.retry_wait)
        {
            if (millis() - op.retry_ms < DOWNLOAD_WAIT_MS)
            {
                return;
            }
            op.retry_wait = false;
        }
        // The manifest first, and with it every operation: not before the
        // clock is set (after an ESP restart alone, the PIC's time; else
        // NTP's), up to CLOCK_WAIT_MS, rather than fail at once.
        if (op.step == STEP_FETCH && !net_task_clock_ready())
        {
            if (!op.clock_wait)
            {
                op.clock_wait = true;
                op.clock_wait_ms = millis();
                console_printf("Update: waiting for the time, for the server's certificate\n");
            }
            if (millis() - op.clock_wait_ms < CLOCK_WAIT_MS)
            {
                return;
            }
        }
        if (op.step == STEP_FETCH || pic_store_settled())
        {
            op_step();
        }
        return;
    }
    if (op.step != STEP_FETCH)
    {
        op_progress();
    }
    if (!pic_store_settled() || !net_task_take(op.job, &done))
    {
        return;
    }
    op.waiting = false;
    op_finished(&done);
    net_task_release(&done);
}


// No manifest: a staged file for "update pic" and "update spl", and the
// count of tries after an ESP update's restart.
static void op_fetch_failed(void)
{
    Stream *output = console_stream();
    OpKind kind = op.kind;

    op_end();
    switch (kind)
    {
    case OP_PIC: install_offline(output, op.force); break;
    case OP_SPL: install_spl_offline(output, op.force); break;
    case OP_RESUME:
        if (resume_tries >= RESUME_TRIES)
        {
            resuming = false;
            console_printf("Update: the PIC's updates given up: \"update install\" to try again\n");
            later_schedule();
        }
        break;
    default: break;
    }
}


// The ESP's image asked for alone ("update esp").
static void op_esp_asked(void)
{
    Stream *output = console_stream();

    op_end();
    if (!op.entry.esp.present)
    {
        output->printf("ESP: nothing offered\n");
        return;
    }
    if (!esp_due(&op.entry, op.force))
    {
        output->printf("ESP: %s offered, %s (force to install it anyway)\n", op.entry.esp.version,
                       app_version_rejected(app_image_rejected(), op.entry.esp.version)
                           ? "rolled back from it before: skipped"
                           : "up to date");
        return;
    }
    install_esp_reported(output, &op.entry, op.force, false);
}


// The manifest: what is offered said, and which of the PIC's files to stage.
static void op_fetched(const NetResult *done)
{
    Stream *output = console_stream();
    int result = manifest_result(done, &op.entry);
    uint32_t running_version;

    if (result != RESULT_UPDATE_OK)
    {
        print_result(output, "Update server", result);
        note_check(SML_UPDATE_RESULT_FAILED);
        // Tried again here only when nobody waits for the answer, and not
        // after an ESP update's restart, which has its own tries.
        if (result != RESULT_NO_PROFILE)
        {
            if (op.kind == OP_AUTO && op.unattended)
            {
                if (op_retry("Manifest", "", result, last_failure))
                {
                    return;
                }
            }
            else
            {
                failure_note("Manifest", "", result, last_failure, 0);
            }
        }
        op_fetch_failed();
        return;
    }
    op_downloaded("Manifest", "");
    note_pic();
    switch (op.kind)
    {
    case OP_ESP: op_esp_asked(); return;
    case OP_RESUME:
        resuming = false;
        note_offers(&op.entry, output);
        op.stage = STAGE_APP | STAGE_SPL;
        break;
    case OP_PIC:
        switch (pic_due(&op.entry, op.force, &running_version))
        {
        case PIC_DUE:
        case PIC_CURRENT: op.stage = STAGE_APP; break;
        default: break;
        }
        break;
    case OP_SPL:
        switch (spl_due(&op.entry, op.force, &running_version))
        {
        case SPL_DUE:
        case SPL_NOT_KNOWN:
        case SPL_CURRENT: op.stage = STAGE_SPL; break;
        default: break;
        }
        break;
    default:
        note_offers(&op.entry, output);
        op.stage = STAGE_APP | STAGE_SPL;
        break;
    }
    op.step = STEP_STAGE;
}


// A file staged: kept if it is the version the manifest says.
static void op_staged(const NetResult *done)
{
    Stream *output = console_stream();
    bool spl = op.file_kind == PIC_FILE_SPL;
    const ManifestComponent *component = spl ? &op.entry.pic_spl : &op.entry.pic;
    const char *what = spl ? "SPL" : "PIC";
    int result = download_result(done);
    PicStoredFile file;
    PicStoreResult stored;
    uint32_t offered = 0;

    if (result != RESULT_UPDATE_OK)
    {
        char text[32];

        snprintf(text, sizeof(text), "%s: download", what);
        print_result(output, text, result);
        if (op_retry(what, component->version, result, last_failure))
        {
            op.stage |= spl ? STAGE_SPL : STAGE_APP;
        }
        return;
    }
    stored = pic_store_finish(&writer, component->sha256, &file);
    if (stored != PIC_STORE_OK)
    {
        output->printf("%s: staging: %s\n", what, pic_store_result_name(stored));
        // The bytes were the manifest's: the flash, or a file that is not a
        // PIC's, which will not change.
        if (op_retry(what, component->version,
                     stored == PIC_STORE_HEADER ? RESULT_OTA_FAILED : RESULT_WRITE_ERROR,
                     pic_store_result_name(stored)))
        {
            op.stage |= spl ? STAGE_SPL : STAGE_APP;
        }
        return;
    }
    op_downloaded(what, component->version);
    (void)pic_file_version(component->version, &offered);
    if (file.header.version != offered)
    {
        (void)pic_store_erase(op.file_kind, op.slot);
        output->printf("%s: the file holds another version than the manifest says: %sslot %u "
                       "emptied\n",
                       what, spl ? "SPL " : "", op.slot);
        return;
    }
    if (spl)
    {
        output->printf("PIC: SPL %s staged in SPL slot %u\n", component->version, op.slot);
    }
    else
    {
        output->printf("PIC: %s staged in slot %u\n", component->version, op.slot);
    }
}


// The files staged: what was asked, decided from them as before.
static void op_decide(void)
{
    Stream *output = console_stream();
    OpKind kind = op.kind;
    uint32_t running_version;

    op_end(); // op.entry kept: the ESP's install may start from it
    note_pic();
    switch (kind)
    {
    case OP_PULL:
    case OP_AUTO: install_due(&op.entry, output); break;
    case OP_RESUME:
        if (pic_wanted(&op.entry))
        {
            pic_updates(&op.entry, output);
        }
        break;
    case OP_PIC:
        switch (pic_due(&op.entry, op.force, &running_version))
        {
        case PIC_DUE: (void)install_pic(&op.entry, running_version, op.force, output); break;
        case PIC_NOT_OFFERED: output->printf("PIC: nothing offered\n"); break;
        case PIC_NOT_HEARD: output->printf("PIC: not heard from: its version is not known\n"); break;
        case PIC_CURRENT: output->printf("PIC: up to date (force to install it again)\n"); break;
        }
        break;
    case OP_SPL:
        switch (spl_due(&op.entry, op.force, &running_version))
        {
        case SPL_DUE:
        case SPL_NOT_KNOWN: (void)install_spl(&op.entry, op.force, output); break;
        case SPL_NOT_OFFERED: output->printf("SPL: nothing offered\n"); break;
        case SPL_CURRENT: output->printf("SPL: up to date (force to install it again)\n"); break;
        }
        break;
    default: break; // "update check": the offers said, the files staged
    }
}


// restart: at once once installed. then_pic: the PIC's updates follow the
// restart (updater_poll()). Started as an operation of its own (none runs:
// install_due() and chain_service() come after one has ended).
static void install_esp_reported(Stream *output, const ManifestEntry *entry, bool restart,
                                 bool then_pic)
{
    output->printf("ESP: installing %s%s\n", entry->esp.version,
                   !restart  ? ""
                   : then_pic ? ", then restarting; the PIC's updates follow"
                              : ", then restarting");
    if (restart && then_pic)
    {
        ResumeRecord record;
        PicStoredFile file;

        memset(&record, 0, sizeof(record));
        record.format = RESUME_FORMAT;
        if (entry->pic_spl.present && pic_file_version(entry->pic_spl.version, &record.spl_version) &&
            pic_store_find(PIC_FILE_SPL, record.spl_version, entry->pic_spl.sha256, &file))
        {
            record.parts |= RESUME_SPL;
            memcpy(record.spl_sha256, entry->pic_spl.sha256, SHA256_BYTES);
        }
        if (entry->pic.present && pic_file_version(entry->pic.version, &record.app_version) &&
            pic_store_find(PIC_FILE_APP, record.app_version, entry->pic.sha256, &file))
        {
            record.parts |= RESUME_APP;
            memcpy(record.app_sha256, entry->pic.sha256, SHA256_BYTES);
        }
        resume_save(&record);
    }
    if (entry != &op.entry)
    {
        op.entry = *entry;
    }
    op.kind = OP_ESP;
    op.step = STEP_ESP;
    op.waiting = false;
    op.tries = 0;
    op.retry_wait = false;
    op.restart = restart;
    op.then_pic = then_pic;
}


static void op_esp_done(const NetResult *done)
{
    int result = download_result(done);

    if (result == RESULT_UPDATE_OK && !Update.end())
    {
        result = RESULT_OTA_FAILED;
    }
    if (result == RESULT_UPDATE_OK)
    {
        // For the new image's check, and for this one if it comes back.
        app_image_note_install(op.entry.esp.version,
                               pic_link_in_spl() ||
                                   pic_link_get(SML_CLASS_STAT, SML_STAT_SYS, NULL,
                                                PIC_LINK_STATE_TIMEOUT_MS));
    }
    if (result != RESULT_UPDATE_OK)
    {
        Update.abort();
        if (op_retry("ESP", op.entry.esp.version, result, last_failure))
        {
            print_result(console_stream(), "ESP: download", result);
            return;
        }
    }
    else
    {
        op_downloaded("ESP", op.entry.esp.version);
    }
    op_esp_finish(result);
}


static void op_esp_finish(int result)
{
    Stream *output = console_stream();

    op_end();
    if (op.restart && op.then_pic && result != RESULT_UPDATE_OK)
    {
        resume_clear(); // not restarting: nothing to resume
    }
    print_result(output, "ESP update", result);
    if (result != RESULT_UPDATE_OK)
    {
        return;
    }
    available = false;
    if (op.restart)
    {
        output->printf("ESP: restarting\n");
        delay(1000);
        ESP.restart();
    }
    output->printf("Use \"esp reset\" to finish the update\n");
}


bool updater_check(Stream *output)
{
    print_version(output);
    return op_begin(OP_CHECK, false, output);
}


bool updater_check_auto(Stream *output)
{
    print_version(output);
    if (!user_prefs.fields.updater.flags.auto_enabled)
    {
        return op_begin(OP_CHECK, false, output);
    }
    if (pic_boot_updating() || app_after_spl || resuming || esp_after_pic || pass.active)
    {
        output->printf("Update: the PIC's updates are under way\n");
        return false;
    }
    return op_begin(OP_AUTO, false, output);
}


void updater_pull(Stream *output)
{
    print_version(output);
    if (pic_boot_updating() || app_after_spl || resuming || esp_after_pic || pass.active)
    {
        output->printf("Update: the PIC's updates are under way\n");
        return;
    }
    (void)op_begin(OP_PULL, false, output);
}


void updater_esp(Stream *output, bool force)
{
    print_version(output);
    (void)op_begin(OP_ESP, force, output);
}


void updater_spl(Stream *output, bool force)
{
    (void)op_begin(OP_SPL, force, output);
}


void updater_pic(Stream *output, bool force)
{
    (void)op_begin(OP_PIC, force, output);
}


// After an ESP update's restart: the PIC's updates from the files staged
// before it, once the PIC's application answers. Without its application's
// (its download failed, or gone since), the manifest again (OP_RESUME), and
// with it the download: an SPL staged, as it always is, is not enough.
static void resume_service(bool network_up)
{
    PicStoredFile spl_file;
    PicStoredFile app_file;
    bool have_spl;
    bool have_app;
    bool app_missing; // offered, and not staged
    Stream *output = console_stream();

    if (!resume_read)
    {
        resume_read = true;
        resuming = resume_take(&resume_record);
        resume_ms = millis();
        if (resuming)
        {
            console_printf("Update: the PIC's updates follow, once the PIC answers\n");
        }
    }
    if (!resuming || op.kind != OP_NONE || app_image_pending() || !pic_store_settled() ||
        pic_boot_updating() ||
        pic_link_in_spl() ||
        !pic_link_get(SML_CLASS_STAT, SML_STAT_SYS, NULL, PIC_LINK_STATE_TIMEOUT_MS))
    {
        return;
    }
    have_spl = (resume_record.parts & RESUME_SPL) != 0U &&
               pic_store_find(PIC_FILE_SPL, resume_record.spl_version, resume_record.spl_sha256,
                              &spl_file);
    have_app = (resume_record.parts & RESUME_APP) != 0U &&
               pic_store_find(PIC_FILE_APP, resume_record.app_version, resume_record.app_sha256,
                              &app_file);
    app_missing = resume_record.app_version != 0U && !have_app;
    if (have_app || (have_spl && !app_missing))
    {
        resuming = false;
        if (resume_record.spl_version != 0U && !have_spl)
        {
            later_schedule(); // the SPL's download failed
        }
        console_printf("Update: continuing with the PIC, from the staged files\n");
        pic_updates_from(have_spl ? &spl_file : NULL, have_app ? &app_file : NULL, output);
        return;
    }
    if (!network_up || millis() - resume_ms < RESUME_WAIT_MS)
    {
        return;
    }
    resume_ms = millis();
    resume_tries++;
    console_printf("Update: continuing with the PIC, from the update server\n");
    if (op_begin(OP_RESUME, false, output))
    {
        op.unattended = true;
    }
}


// Flash read a pass while the slots are checked after a restart: about 8 ms
// of CRC and SHA-256 (the whole application's took 0.6 s at once).
#define CHECK_BYTES_PER_PASS 4096U

void updater_poll(bool network_up)
{
    pic_store_service(CHECK_BYTES_PER_PASS);
    op_service();
    resume_service(network_up);
    chain_service();
}


void updater_service(bool have_local, uint32_t local_seconds)
{
    uint32_t day;
    bool due;

    if (later_pending && millis() - later_ms >= LATER_MS && !updater_is_running() &&
        !app_image_pending())
    {
        later_pending = false;
        if (user_prefs.fields.updater.flags.auto_enabled)
        {
            console_printf("Automatic update, again after one that missed something\n");
            if (op_begin(OP_AUTO, false, console_stream()))
            {
                op.unattended = true;
                op.later = true;
            }
        }
    }
    if (!have_local)
    {
        return;
    }
    due = update_time_due(local_seconds,
                          update_time_start_s(user_prefs.fields.updater.flags.auto_time,
                                              wifi_link_clock_id()),
                          &day);
    if (!day_known)
    {
        // Started within the hour after its time: skip today, it may be the
        // update.
        day_known = true;
        checked_day = due ? day : day - 1;
    }
    // One under way: tried again next minute, still in the hour.
    if (!user_prefs.fields.updater.flags.auto_enabled || app_image_pending() || checked_day == day ||
        !due || pic_boot_updating() || app_after_spl || resuming || esp_after_pic || pass.active ||
        op.kind != OP_NONE)
    {
        return;
    }
    checked_day = day;
    later_pending = false; // this is the one it would have been
    console_printf("Automatic update check\n");
    if (op_begin(OP_AUTO, false, console_stream()))
    {
        op.unattended = true;
    }
}


void updater_print_downloads(Stream *output, bool verbose)
{
    if (later_pending)
    {
        uint32_t gone_ms = millis() - later_ms;

        output->printf("update: something was missed: trying again in %lu min\n",
                       (unsigned long)(gone_ms < LATER_MS ? (LATER_MS - gone_ms) / 60000UL : 0UL));
    }
    if (!verbose)
    {
        return;
    }
    failure_load();
    if (failure.format != FAILURE_FORMAT)
    {
        output->printf("Last failed download: none\n");
        return;
    }
    output->printf("Last failed download: %s", failure.what);
    if (failure.utc != 0U)
    {
        output->printf(", ");
        time_print_utc(output, failure.utc);
    }
    if (failure.attempt != 0U)
    {
        output->printf(", try %u of %u", failure.attempt, DOWNLOAD_TRIES);
    }
    output->printf("%s\n  %s\n", failure.recovered ? ", downloaded since" : "", failure.reason);
}


bool updater_is_available(void)
{
    return available;
}


bool updater_pic_is_available(void)
{
    return pic_available;
}


void updater_status(SML_STAT_UPDATE_PAYLOAD *status)
{
    memset(status, 0, sizeof(*status));
    if (user_prefs.fields.updater.flags.auto_enabled)
    {
        status->flags |= SML_UPDATE_AUTO;
    }
    if (available)
    {
        status->flags |= SML_UPDATE_ESP_AVAILABLE;
    }
    if (pic_available)
    {
        status->flags |= SML_UPDATE_PIC_AVAILABLE;
    }
    if (app_image_rejected()[0] != '\0')
    {
        status->flags |= SML_UPDATE_ESP_ROLLED_BACK;
    }
    status->percent = SML_UPDATE_PERCENT_NONE;
    if (op.kind != OP_NONE)
    {
        status->state = op.step == STEP_FETCH   ? SML_UPDATE_CHECKING
                        : op.step == STEP_STAGE ? SML_UPDATE_DOWNLOADING
                                                : SML_UPDATE_INSTALLING_ESP;
        if (op.step != STEP_FETCH && op.waiting && download_state.total != 0U)
        {
            uint32_t got = net_task_progress();

            status->percent =
                (uint8_t)(100ULL * (got > download_state.total ? download_state.total : got) /
                          download_state.total);
        }
    }
    else if (pic_boot_updating() || app_after_spl || resuming || esp_after_pic || pass.active)
    {
        status->state = SML_UPDATE_INSTALLING_PIC;
    }
    status->result = check_result;
    status->auto_hour = (uint8_t)user_prefs.fields.updater.flags.auto_time;
    status->checked_utc = check_utc;
    status->esp_offered = esp_offered;
    status->pic_offered = pic_offered;
    status->spl_offered = spl_offered;
}


bool updater_is_running(void)
{
    return op.kind != OP_NONE || pic_boot_updating() || app_after_spl || resuming ||
           esp_after_pic || pass.active;
}
