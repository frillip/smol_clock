// telnet_auth.h's storage on the ESP: NVS namespace "telnet", key "auth".
// esp_fill_random() is the hardware RNG, truly random while the radio is on:
// setup() starts Wi-Fi (wifi_link_init) before telnet (telnet_init).
#include <Preferences.h>
#include <esp_random.h>
#include <string.h>

#include "telnet_auth.h"

#define AUTH_NAMESPACE "telnet"
#define AUTH_KEY       "auth"

bool telnet_auth_load(TelnetAuthRecord *record)
{
    Preferences store;
    bool found;

    size_t length;

    memset(record, 0, sizeof(*record));
    store.begin(AUTH_NAMESPACE, true);
    // This firmware's record, or the earlier one (its start).
    length = store.getBytesLength(AUTH_KEY);
    found = (length == sizeof(*record) || length == TELNET_AUTH_V1_BYTES) &&
            store.getBytes(AUTH_KEY, record, length) == length;
    store.end();
    return found;
}


void telnet_auth_save(const TelnetAuthRecord *record)
{
    Preferences store;

    store.begin(AUTH_NAMESPACE, false);
    store.putBytes(AUTH_KEY, record, sizeof(*record));
    store.end();
}


void telnet_auth_random(uint8_t *data, uint32_t length)
{
    esp_fill_random(data, length);
}
