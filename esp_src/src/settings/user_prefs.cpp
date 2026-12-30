#include "user_prefs.h"

#include <Preferences.h>
#include <string.h>

#include "../timing/temp_comp.h"
#include "../util/time_text.h"

#define NAMESPACE "CLOCK_PREFS"
#define KEY       "PREF_STRUCT"
#define NTP_KEY   "NTP_SERVERS"
#define ASYM_KEY  "NTP_ASYM"
#define DHCP_KEY  "NTP_DHCP"
#define IPV6_KEY  "WIFI_IPV6"
#define WIFI_KEY  "WIFI_ON"
#define OFFS_KEY  "NTP_OFFS"
#define TCO_KEY   "ESP_TCOMP"
#define ZONE_KEY  "TZ_ZONE"
#define ASSIST_KEY "ASSIST"

UserPrefs user_prefs;
UserPrefsNtp user_prefs_ntp;
int32_t user_prefs_ntp_asymmetry_us;
int32_t user_prefs_ntp_dhcp;
int32_t user_prefs_wifi_ipv6;
int32_t user_prefs_wifi_enabled;
int32_t user_prefs_ntp_offset_us[SMOL_TIME_SERVERS + 1];
UserPrefsTcomp user_prefs_esp_tcomp;
char user_prefs_tz_zone[TZ_ZONE_SIZE];
UserPrefsAssist user_prefs_assist;

static Preferences store;
static UserPrefs saved; // as last loaded or saved, to tell what is unsaved
static UserPrefsNtp saved_ntp;
static int32_t saved_asymmetry_us;
static int32_t saved_dhcp;
static int32_t saved_ipv6;
static int32_t saved_wifi;
static int32_t saved_offset_us[SMOL_TIME_SERVERS + 1];
static UserPrefsTcomp saved_tcomp;
static char saved_zone[TZ_ZONE_SIZE];
static UserPrefsAssist saved_assist;


// On, nothing set, nothing learnt.
static void tcomp_defaults(void)
{
    user_prefs_esp_tcomp.enabled = 1;
    user_prefs_esp_tcomp.set_ppb_per_c = TEMP_COMP_NOT_SET;
    user_prefs_esp_tcomp.learnt_ppb_per_c = 0;
    user_prefs_esp_tcomp.learnt_estimates = 0;
}
static const char *const ntp_defaults[SMOL_TIME_SERVERS] = NTP_SERVER_DEFAULTS;

static void assist_defaults(void)
{
    memset(&user_prefs_assist, 0, sizeof(user_prefs_assist));
    user_prefs_assist.remote = ASSIST_REMOTE_DEFAULT;
    user_prefs_set_string(user_prefs_assist.server, ASSIST_SERVER_DEFAULT);
    user_prefs_set_string(user_prefs_assist.path, ASSIST_PATH_DEFAULT);
}

void user_prefs_set_string(char *field, const char *value)
{
    memset(field, 0, USER_PREFS_STORED_STRING_SIZE);
    strlcpy(field, value != NULL ? value : "", USER_PREFS_MAX_STRING_SIZE + 1);
}


static bool string_ok(const char *field)
{
    return memchr(field, '\0', USER_PREFS_STORED_STRING_SIZE) != NULL;
}


bool user_prefs_tz_zone_valid(const char *name)
{
    size_t length = strnlen(name, TZ_ZONE_SIZE);
    size_t part = 0;
    size_t index;

    if (length == 0 || length >= TZ_ZONE_SIZE)
    {
        return false;
    }
    // TRUST: it goes into a URL's query unencoded but for '+': nothing
    // else that would need encoding, nothing that walks a path.
    for (index = 0; index <= length; index++)
    {
        char c = name[index];

        if (c == '/' || c == '\0')
        {
            if (part == 0 || (part == 1 && name[index - 1] == '.') ||
                (part == 2 && name[index - 1] == '.' && name[index - 2] == '.'))
            {
                return false;
            }
            part = 0;
            continue;
        }
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '+' || c == '-' || c == '.'))
        {
            return false;
        }
        part++;
    }
    return true;
}


char *user_prefs_ntp_server(int index)
{
    return index == 0 ? user_prefs.fields.ntp.server : user_prefs_ntp.server[index - 1];
}


void user_prefs_reset(void)
{
    UserPrefs *p = &user_prefs;

    memset(p->raw, 0, sizeof(p->raw));
    p->fields.header = USER_PREFS_HEADER_VALUE;
    p->fields.telnet.flags.enabled = TELNET_ENABLED_DEFAULT;
    p->fields.telnet.port = TELNET_PORT_DEFAULT;
    p->fields.ntp.interval = NTP_INTERVAL_DEFAULT;
    p->fields.rtzinfo.flags.enabled = TZINFO_ENABLED_DEFAULT;
    user_prefs_set_string(p->fields.rtzinfo.server, TZINFO_SERVER_DEFAULT);
    user_prefs_set_string(p->fields.rtzinfo.path, TZINFO_PATH_DEFAULT);
    p->fields.rtzinfo.interval = TZINFO_INTERVAL_DEFAULT;
    p->fields.rtzinfo.gnss_accuracy = TZINFO_GNSS_ACCURACY_DEFAULT;
    p->fields.updater.flags.auto_enabled = UPDATER_AUTO_ENABLED_DEFAULT;
    p->fields.updater.flags.auto_time = UPDATER_AUTO_HOUR_DEFAULT;
    user_prefs_set_string(p->fields.updater.server, UPDATER_SERVER_DEFAULT);
    user_prefs_set_string(p->fields.updater.path, UPDATER_PATH_DEFAULT);
    user_prefs_set_string(p->fields.updater.config, UPDATER_CONFIG_DEFAULT);
    user_prefs_ntp_asymmetry_us = NTP_ASYMMETRY_DEFAULT_US;
    user_prefs_ntp_dhcp = NTP_DHCP_DEFAULT;
    user_prefs_wifi_ipv6 = WIFI_IPV6_DEFAULT;
    user_prefs_wifi_enabled = WIFI_ENABLED_DEFAULT;
    memset(user_prefs_ntp_offset_us, 0, sizeof(user_prefs_ntp_offset_us));
    memset(user_prefs_tz_zone, 0, sizeof(user_prefs_tz_zone));
    assist_defaults();
    // The defaults keep what was learnt: it is this clock's, not a setting.
    user_prefs_esp_tcomp.enabled = 1;
    user_prefs_esp_tcomp.set_ppb_per_c = TEMP_COMP_NOT_SET;
    memset(&user_prefs_ntp, 0, sizeof(user_prefs_ntp));
    user_prefs_ntp.header = USER_PREFS_HEADER_VALUE;
    for (int index = 0; index < SMOL_TIME_SERVERS; index++)
    {
        user_prefs_set_string(user_prefs_ntp_server(index), ntp_defaults[index]);
    }
}


/*
 * A path that was once the default, moved to the default of now: 1 if it
 * was, else 0. The services moved under /smol/ in December 2026.
 *
 * WIRE: only while the server is the default one too. Someone's own server
 * may well serve the old path, and knows nothing of the new. A path or a
 * server set by hand is left alone.
 */
static unsigned move_path(Stream *output, const char *name, const char *server,
                          const char *server_default, char *path, const char *path_old,
                          const char *path_default)
{
    if (strcmp(server, server_default) != 0 || strcmp(path, path_old) != 0)
    {
        return 0;
    }
    output->printf("Settings: %s %s, now %s\n", name, path_old, path_default);
    user_prefs_set_string(path, path_default);
    return 1;
}


// The old defaults in the stored settings. After repair(): the strings are
// known to end. Returns the number moved.
static unsigned move_old_paths(Stream *output)
{
    UserPrefs *p = &user_prefs;
    unsigned moved = 0;

    moved += move_path(output, "rtzinfo.path", p->fields.rtzinfo.server, TZINFO_SERVER_DEFAULT,
                       p->fields.rtzinfo.path, "/smol_clock/api/v1/tzinfo", TZINFO_PATH_DEFAULT);
    moved += move_path(output, "assist.path", user_prefs_assist.server, ASSIST_SERVER_DEFAULT,
                       user_prefs_assist.path, "/smol_assist/api/v1/assist", ASSIST_PATH_DEFAULT);
    moved += move_path(output, "updater.path", p->fields.updater.server, UPDATER_SERVER_DEFAULT,
                       p->fields.updater.path, "/smol_clock/v2plus/manifest.json",
                       UPDATER_PATH_DEFAULT);
    // The format 1 manifest's, before that.
    moved += move_path(output, "updater.path", p->fields.updater.server, UPDATER_SERVER_DEFAULT,
                       p->fields.updater.path, "/smol_clock/v2plus/update.json",
                       UPDATER_PATH_DEFAULT);
    return moved;
}


// Puts each bad field back to its default. Returns the number repaired.
static unsigned repair(Stream *output)
{
    UserPrefs *p = &user_prefs;
    unsigned repaired = 0;

#define REPAIR(condition, name, action)                                   \
    if (!(condition))                                                     \
    {                                                                     \
        output->printf("Settings: %s invalid, default restored\n", name); \
        action;                                                           \
        repaired++;                                                       \
    }

    REPAIR(p->fields.telnet.port != 0, "telnet.port", p->fields.telnet.port = TELNET_PORT_DEFAULT);
    REPAIR(string_ok(p->fields.ntp.server) && p->fields.ntp.server[0] != '\0', "ntp.server",
           user_prefs_set_string(p->fields.ntp.server, ntp_defaults[0]));
    REPAIR(p->fields.ntp.interval >= SMOL_TIME_INTERVAL_MIN &&
               p->fields.ntp.interval <= SMOL_TIME_INTERVAL_MAX,
           "ntp.interval", p->fields.ntp.interval = NTP_INTERVAL_DEFAULT);
    REPAIR(user_prefs_ntp_asymmetry_us >= -SMOL_TIME_ASYMMETRY_MAX_US &&
               user_prefs_ntp_asymmetry_us <= SMOL_TIME_ASYMMETRY_MAX_US,
           "ntp.asymmetry", user_prefs_ntp_asymmetry_us = NTP_ASYMMETRY_DEFAULT_US);
    REPAIR(user_prefs_ntp_dhcp >= SMOL_TIME_DHCP_DISABLED &&
               user_prefs_ntp_dhcp <= SMOL_TIME_DHCP_PREFERRED,
           "ntp.dhcp", user_prefs_ntp_dhcp = NTP_DHCP_DEFAULT);
    REPAIR(user_prefs_wifi_ipv6 == 0 || user_prefs_wifi_ipv6 == 1, "wifi.ipv6",
           user_prefs_wifi_ipv6 = WIFI_IPV6_DEFAULT);
    REPAIR(user_prefs_wifi_enabled == 0 || user_prefs_wifi_enabled == 1, "wifi.enabled",
           user_prefs_wifi_enabled = WIFI_ENABLED_DEFAULT);
    for (int index = 0; index <= SMOL_TIME_SERVERS; index++)
    {
        REPAIR(user_prefs_ntp_offset_us[index] >= -SMOL_TIME_OFFSET_MAX_US &&
                   user_prefs_ntp_offset_us[index] <= SMOL_TIME_OFFSET_MAX_US,
               "ntp.offset", user_prefs_ntp_offset_us[index] = 0);
    }
    REPAIR((user_prefs_esp_tcomp.enabled == 0 || user_prefs_esp_tcomp.enabled == 1) &&
               (user_prefs_esp_tcomp.set_ppb_per_c == TEMP_COMP_NOT_SET ||
                (user_prefs_esp_tcomp.set_ppb_per_c >= -TEMP_COMP_MAX_PPB_PER_C &&
                 user_prefs_esp_tcomp.set_ppb_per_c <= TEMP_COMP_MAX_PPB_PER_C)) &&
               user_prefs_esp_tcomp.learnt_ppb_per_c >= -TEMP_COMP_MAX_PPB_PER_C &&
               user_prefs_esp_tcomp.learnt_ppb_per_c <= TEMP_COMP_MAX_PPB_PER_C &&
               user_prefs_esp_tcomp.learnt_estimates >= 0,
           "esp.tcomp", tcomp_defaults());
    REPAIR(string_ok(p->fields.rtzinfo.server) && p->fields.rtzinfo.server[0] != '\0',
           "rtzinfo.server",
           user_prefs_set_string(p->fields.rtzinfo.server, TZINFO_SERVER_DEFAULT));
    REPAIR(string_ok(p->fields.rtzinfo.path) && p->fields.rtzinfo.path[0] == '/', "rtzinfo.path",
           user_prefs_set_string(p->fields.rtzinfo.path, TZINFO_PATH_DEFAULT));
    REPAIR(p->fields.rtzinfo.interval >= TZINFO_INTERVAL_MIN &&
               p->fields.rtzinfo.interval <= TZINFO_INTERVAL_MAX,
           "rtzinfo.interval", p->fields.rtzinfo.interval = TZINFO_INTERVAL_DEFAULT);
    REPAIR(p->fields.rtzinfo.gnss_accuracy >= TZINFO_GNSS_ACCURACY_MIN &&
               p->fields.rtzinfo.gnss_accuracy <= TZINFO_GNSS_ACCURACY_MAX,
           "rtzinfo.gnss_accuracy", p->fields.rtzinfo.gnss_accuracy = TZINFO_GNSS_ACCURACY_DEFAULT);
    REPAIR(user_prefs_tz_zone[0] == '\0' || user_prefs_tz_zone_valid(user_prefs_tz_zone), "tz.zone",
           memset(user_prefs_tz_zone, 0, sizeof(user_prefs_tz_zone)));
    REPAIR((user_prefs_assist.remote == 0 || user_prefs_assist.remote == 1) &&
               string_ok(user_prefs_assist.server) && user_prefs_assist.server[0] != '\0' &&
               string_ok(user_prefs_assist.path) && user_prefs_assist.path[0] == '/',
           "assist", assist_defaults());
    REPAIR(string_ok(p->fields.updater.server) && p->fields.updater.server[0] != '\0',
           "updater.server",
           user_prefs_set_string(p->fields.updater.server, UPDATER_SERVER_DEFAULT));
    REPAIR(string_ok(p->fields.updater.path) && p->fields.updater.path[0] == '/', "updater.path",
           user_prefs_set_string(p->fields.updater.path, UPDATER_PATH_DEFAULT));
    REPAIR(string_ok(p->fields.updater.config), "updater.config",
           user_prefs_set_string(p->fields.updater.config, UPDATER_CONFIG_DEFAULT));
    REPAIR(p->fields.updater.flags.auto_time <= UPDATER_AUTO_HOUR_MAX, "updater.auto_time",
           p->fields.updater.flags.auto_time = UPDATER_AUTO_HOUR_DEFAULT);
    for (int index = 1; index < SMOL_TIME_SERVERS; index++)
    {
        char *server = user_prefs_ntp_server(index);

        REPAIR(string_ok(server), "ntp.server", user_prefs_set_string(server, ""));
    }
#undef REPAIR
    return repaired;
}


void user_prefs_init(Stream *output)
{
    size_t stored;
    size_t stored_ntp;
    unsigned repaired = 0;

    store.begin(NAMESPACE, true);
    stored = store.getBytesLength(KEY);
    if (stored == sizeof(user_prefs.raw))
    {
        store.getBytes(KEY, user_prefs.raw, sizeof(user_prefs.raw));
    }
    // Not stored (older firmware): the default, and nothing to repair.
    user_prefs_ntp_asymmetry_us =
        store.isKey(ASYM_KEY) ? store.getInt(ASYM_KEY, NTP_ASYMMETRY_DEFAULT_US) : NTP_ASYMMETRY_DEFAULT_US;
    user_prefs_ntp_dhcp = store.isKey(DHCP_KEY) ? store.getInt(DHCP_KEY, NTP_DHCP_DEFAULT) : (int32_t)NTP_DHCP_DEFAULT;
    user_prefs_wifi_ipv6 = store.isKey(IPV6_KEY) ? store.getInt(IPV6_KEY, WIFI_IPV6_DEFAULT) : (int32_t)WIFI_IPV6_DEFAULT;
    user_prefs_wifi_enabled =
        store.isKey(WIFI_KEY) ? store.getInt(WIFI_KEY, WIFI_ENABLED_DEFAULT) : (int32_t)WIFI_ENABLED_DEFAULT;
    // Not stored (older firmware) or another size: none.
    memset(user_prefs_ntp_offset_us, 0, sizeof(user_prefs_ntp_offset_us));
    if (store.getBytesLength(OFFS_KEY) == sizeof(user_prefs_ntp_offset_us))
    {
        store.getBytes(OFFS_KEY, user_prefs_ntp_offset_us, sizeof(user_prefs_ntp_offset_us));
    }
    // Not stored (older firmware) or another size (before learning): on,
    // nothing set or learnt.
    tcomp_defaults();
    if (store.getBytesLength(TCO_KEY) == sizeof(user_prefs_esp_tcomp))
    {
        store.getBytes(TCO_KEY, &user_prefs_esp_tcomp, sizeof(user_prefs_esp_tcomp));
    }
    // Not stored (older firmware) or another size: none pinned.
    memset(user_prefs_tz_zone, 0, sizeof(user_prefs_tz_zone));
    if (store.getBytesLength(ZONE_KEY) == sizeof(user_prefs_tz_zone))
    {
        store.getBytes(ZONE_KEY, user_prefs_tz_zone, sizeof(user_prefs_tz_zone));
    }
    // Not stored (older firmware) or another size: the defaults (remote on).
    assist_defaults();
    if (store.getBytesLength(ASSIST_KEY) == sizeof(user_prefs_assist))
    {
        store.getBytes(ASSIST_KEY, &user_prefs_assist, sizeof(user_prefs_assist));
    }
    stored_ntp = store.getBytesLength(NTP_KEY);
    if (stored_ntp == sizeof(user_prefs_ntp))
    {
        store.getBytes(NTP_KEY, &user_prefs_ntp, sizeof(user_prefs_ntp));
    }
    store.end();
    // Servers 2 to 4 not saved: from the defaults.
    if (stored_ntp != sizeof(user_prefs_ntp) || user_prefs_ntp.header != USER_PREFS_HEADER_VALUE)
    {
        memset(&user_prefs_ntp, 0, sizeof(user_prefs_ntp));
        user_prefs_ntp.header = USER_PREFS_HEADER_VALUE;
        for (int index = 1; index < SMOL_TIME_SERVERS; index++)
        {
            user_prefs_set_string(user_prefs_ntp_server(index), ntp_defaults[index]);
        }
        repaired++;
    }

    if (stored != sizeof(user_prefs.raw) || user_prefs.fields.header != USER_PREFS_HEADER_VALUE)
    {
        if (stored == sizeof(user_prefs.raw))
        {
            output->printf("Settings: from other firmware, defaults saved\n");
        }
        else
        {
            output->printf("Settings: none stored (%u bytes), defaults saved\n", (unsigned)stored);
        }
        user_prefs_reset();
        user_prefs_save();
        return;
    }
    repaired += repair(output);
    repaired += move_old_paths(output);
    if (repaired != 0)
    {
        user_prefs_save();
    }
    saved = user_prefs;
    saved_ntp = user_prefs_ntp;
    saved_asymmetry_us = user_prefs_ntp_asymmetry_us;
    saved_dhcp = user_prefs_ntp_dhcp;
    saved_ipv6 = user_prefs_wifi_ipv6;
    saved_wifi = user_prefs_wifi_enabled;
    memcpy(saved_offset_us, user_prefs_ntp_offset_us, sizeof(saved_offset_us));
    saved_tcomp = user_prefs_esp_tcomp;
    memcpy(saved_zone, user_prefs_tz_zone, sizeof(saved_zone));
    saved_assist = user_prefs_assist;
}


bool user_prefs_unsaved(void)
{
    return memcmp(saved.raw, user_prefs.raw, sizeof(saved.raw)) != 0 ||
           memcmp(&saved_ntp, &user_prefs_ntp, sizeof(saved_ntp)) != 0 ||
           saved_asymmetry_us != user_prefs_ntp_asymmetry_us || saved_dhcp != user_prefs_ntp_dhcp ||
           saved_ipv6 != user_prefs_wifi_ipv6 || saved_wifi != user_prefs_wifi_enabled ||
           memcmp(saved_offset_us, user_prefs_ntp_offset_us, sizeof(saved_offset_us)) != 0 ||
           memcmp(&saved_tcomp, &user_prefs_esp_tcomp, sizeof(saved_tcomp)) != 0 ||
           memcmp(saved_zone, user_prefs_tz_zone, sizeof(saved_zone)) != 0 ||
           memcmp(&saved_assist, &user_prefs_assist, sizeof(saved_assist)) != 0;
}


void user_prefs_save(void)
{
    store.begin(NAMESPACE, false);
    store.putBytes(KEY, user_prefs.raw, sizeof(user_prefs.raw));
    store.putBytes(NTP_KEY, &user_prefs_ntp, sizeof(user_prefs_ntp));
    store.putInt(ASYM_KEY, user_prefs_ntp_asymmetry_us);
    store.putInt(DHCP_KEY, user_prefs_ntp_dhcp);
    store.putInt(IPV6_KEY, user_prefs_wifi_ipv6);
    store.putInt(WIFI_KEY, user_prefs_wifi_enabled);
    store.putBytes(OFFS_KEY, user_prefs_ntp_offset_us, sizeof(user_prefs_ntp_offset_us));
    store.putBytes(TCO_KEY, &user_prefs_esp_tcomp, sizeof(user_prefs_esp_tcomp));
    store.putBytes(ZONE_KEY, user_prefs_tz_zone, sizeof(user_prefs_tz_zone));
    store.putBytes(ASSIST_KEY, &user_prefs_assist, sizeof(user_prefs_assist));
    store.end();
    memcpy(saved_zone, user_prefs_tz_zone, sizeof(saved_zone));
    saved_assist = user_prefs_assist;
    saved = user_prefs;
    saved_ntp = user_prefs_ntp;
    saved_asymmetry_us = user_prefs_ntp_asymmetry_us;
    saved_dhcp = user_prefs_ntp_dhcp;
    saved_ipv6 = user_prefs_wifi_ipv6;
    saved_wifi = user_prefs_wifi_enabled;
    memcpy(saved_offset_us, user_prefs_ntp_offset_us, sizeof(saved_offset_us));
    saved_tcomp = user_prefs_esp_tcomp;
}


void user_prefs_save_tcomp_learnt(void)
{
    saved_tcomp.learnt_ppb_per_c = user_prefs_esp_tcomp.learnt_ppb_per_c;
    saved_tcomp.learnt_estimates = user_prefs_esp_tcomp.learnt_estimates;
    store.begin(NAMESPACE, false);
    store.putBytes(TCO_KEY, &saved_tcomp, sizeof(saved_tcomp));
    store.end();
}


const char *user_prefs_ntp_dhcp_name(int32_t mode)
{
    switch (mode)
    {
        case SMOL_TIME_DHCP_DISABLED: return "disable";
        case SMOL_TIME_DHCP_PREFERRED: return "prefer";
        default: return "enable";
    }
}


void user_prefs_print(Stream *output)
{
    const UserPrefs *p = &user_prefs;

    output->printf("Settings: %s\n", user_prefs_unsaved() ? "NOT SAVED" : "saved");
    output->printf("  NTP: 0: DHCP's, %s; 1: %s", user_prefs_ntp_dhcp_name(user_prefs_ntp_dhcp),
                   p->fields.ntp.server);
    for (int index = 1; index < SMOL_TIME_SERVERS; index++)
    {
        if (user_prefs_ntp_server(index)[0] != '\0')
        {
            output->printf(", %d: %s", index + 1, user_prefs_ntp_server(index));
        }
    }
    output->printf("; interval %lu s; asymmetry %+ld us", (unsigned long)p->fields.ntp.interval,
                   (long)user_prefs_ntp_asymmetry_us);
    for (int index = 0; index <= SMOL_TIME_SERVERS; index++)
    {
        if (user_prefs_ntp_offset_us[index] != 0)
        {
            output->printf("; %d offset %+ld us", index, (long)user_prefs_ntp_offset_us[index]);
        }
    }
    output->printf("\n");
    output->printf("  TZ lookups: %s, https://%s%s, every ",
                   p->fields.rtzinfo.flags.enabled ? "ON" : "OFF", p->fields.rtzinfo.server,
                   p->fields.rtzinfo.path);
    time_print_duration(output, p->fields.rtzinfo.interval);
    if (user_prefs_tz_zone[0] != '\0')
    {
        output->printf(", zone %s pinned\n", user_prefs_tz_zone);
    }
    else if (p->fields.rtzinfo.gnss_accuracy < 0)
    {
        output->printf(", position NONE\n");
    }
    else
    {
        output->printf(", position %ld dp\n", (long)p->fields.rtzinfo.gnss_accuracy);
    }
    output->printf("  Updates: https://%s%s, profile %s, auto ", p->fields.updater.server,
                   p->fields.updater.path,
                   p->fields.updater.config[0] != '\0' ? p->fields.updater.config : "DEFAULT");
    if (p->fields.updater.flags.auto_enabled)
    {
        output->printf("%02u:00\n", p->fields.updater.flags.auto_time);
    }
    else
    {
        output->printf("OFF\n");
    }
    output->printf("  GNSS assistance: remote %s, https://%s%s\n", user_prefs_assist.remote ? "ON" : "OFF",
                   user_prefs_assist.server, user_prefs_assist.path);
    output->printf("  Wi-Fi: %s, IPv6 %s\n", user_prefs_wifi_enabled ? "ON" : "OFF",
                   user_prefs_wifi_ipv6 ? "ON" : "OFF");
    output->printf("  Telnet: start-up %s, port %u\n",
                   p->fields.telnet.flags.enabled ? "ON" : "OFF", p->fields.telnet.port);
    output->printf("  Crystal temperature compensation: %s", user_prefs_esp_tcomp.enabled ? "ON" : "OFF");
    if (user_prefs_esp_tcomp.set_ppb_per_c != TEMP_COMP_NOT_SET)
    {
        output->printf(", set %+ld ppb/C", (long)user_prefs_esp_tcomp.set_ppb_per_c);
    }
    if (user_prefs_esp_tcomp.learnt_estimates > 0)
    {
        output->printf(", learnt %+ld ppb/C (%ld estimates)",
                       (long)user_prefs_esp_tcomp.learnt_ppb_per_c,
                       (long)user_prefs_esp_tcomp.learnt_estimates);
    }
    output->printf("\n");
}
