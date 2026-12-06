#include "telnet_auth.h"

#include <stddef.h>
#include <string.h>

// A format 1 record is the start of this one.
static_assert(offsetof(TelnetAuthRecord, kind) == TELNET_AUTH_V1_BYTES, "format 1 layout");

// Crockford's base32: no I, L, O or U.
static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static TelnetAuthRecord record;
static TelnetPassword password_kind;
static uint32_t failures;
static uint32_t locked_ms; // when the latest lockout began

static void hash_of(const uint8_t salt[TELNET_SALT_BYTES], const char *password,
                    uint8_t hash[SHA256_BYTES])
{
    Sha256 sha;

    sha256_start(&sha);
    sha256_update(&sha, salt, TELNET_SALT_BYTES);
    sha256_update(&sha, password, strlen(password));
    sha256_finish(&sha, hash);
}


// Every byte compared, whatever the first difference.
static bool same(const uint8_t *a, const uint8_t *b, uint32_t length)
{
    uint8_t difference = 0;
    uint32_t index;

    for (index = 0; index < length; index++)
    {
        difference |= (uint8_t)(a[index] ^ b[index]);
    }
    return difference == 0;
}


// A made password as typed, as made: upper case, no dashes or spaces, I and
// L as 1, O as 0. Anything longer than a made one cannot be one.
static void normalise(const char *typed, char out[TELNET_MADE_CHARS + 2U])
{
    uint32_t length = 0;

    for (; *typed != '\0' && length <= TELNET_MADE_CHARS; typed++)
    {
        char c = *typed;

        if (c == '-' || c == ' ')
        {
            continue;
        }
        if (c >= 'a' && c <= 'z')
        {
            c = (char)(c - 'a' + 'A');
        }
        c = (c == 'I' || c == 'L') ? '1' : (c == 'O' ? '0' : c);
        out[length++] = c;
    }
    out[length] = '\0';
}


static void format_made(const char *made, char text[TELNET_MADE_TEXT])
{
    uint32_t out = 0;
    uint32_t index;

    for (index = 0; index < TELNET_MADE_CHARS; index++)
    {
        if (index != 0 && index % 4U == 0)
        {
            text[out++] = '-';
        }
        text[out++] = made[index];
    }
    text[out] = '\0';
}


void telnet_auth_init(void)
{
    failures = 0;
    memset(&record, 0, sizeof(record));
    password_kind = TELNET_PASSWORD_NONE;
    if (!telnet_auth_load(&record))
    {
        memset(&record, 0, sizeof(record));
        return;
    }
    if (record.format == 1U)
    {
        // Set by hand under the earlier firmware.
        record.format = TELNET_AUTH_FORMAT;
        record.kind = TELNET_AUTH_KIND_SET;
        memset(record.made, 0, sizeof(record.made));
        password_kind = TELNET_PASSWORD_SET;
    }
    else if (record.format == TELNET_AUTH_FORMAT && record.kind == TELNET_AUTH_KIND_SET)
    {
        password_kind = TELNET_PASSWORD_SET;
    }
    else if (record.format == TELNET_AUTH_FORMAT && record.kind == TELNET_AUTH_KIND_MADE &&
             memchr(record.made, '\0', sizeof(record.made)) != NULL &&
             strlen(record.made) == TELNET_MADE_CHARS)
    {
        password_kind = TELNET_PASSWORD_MADE;
    }
    else
    {
        memset(&record, 0, sizeof(record)); // not ours: none, made again at the start
    }
}


TelnetLogin telnet_auth_login(const char *password, uint32_t now_ms, uint32_t *detail)
{
    uint8_t hash[SHA256_BYTES];

    *detail = 0;
    if (password_kind == TELNET_PASSWORD_NONE)
    {
        return TELNET_LOGIN_NONE;
    }
    if (failures >= TELNET_LOGIN_GRACE && now_ms - locked_ms < TELNET_LOCKOUT_MS)
    {
        *detail = (TELNET_LOCKOUT_MS - (now_ms - locked_ms) + 999U) / 1000U;
        return TELNET_LOGIN_LOCKED;
    }
    if (password_kind == TELNET_PASSWORD_MADE)
    {
        char typed[TELNET_MADE_CHARS + 2U];

        normalise(password, typed);
        hash_of(record.salt, typed, hash);
    }
    else
    {
        hash_of(record.salt, password, hash);
    }
    if (same(hash, record.hash, SHA256_BYTES))
    {
        failures = 0;
        return TELNET_LOGIN_OK;
    }
    failures++;
    if (failures >= TELNET_LOGIN_GRACE)
    {
        locked_ms = now_ms;
    }
    else
    {
        *detail = TELNET_LOGIN_GRACE - failures;
    }
    return TELNET_LOGIN_WRONG;
}


bool telnet_auth_set(const char *password)
{
    size_t length = strlen(password);

    if (length < TELNET_PASSWORD_MIN || length > TELNET_PASSWORD_MAX)
    {
        return false;
    }
    memset(&record, 0, sizeof(record));
    record.format = TELNET_AUTH_FORMAT;
    record.kind = TELNET_AUTH_KIND_SET;
    telnet_auth_random(record.salt, TELNET_SALT_BYTES);
    hash_of(record.salt, password, record.hash);
    telnet_auth_save(&record);
    password_kind = TELNET_PASSWORD_SET;
    failures = 0;
    return true;
}


void telnet_auth_make(char text[TELNET_MADE_TEXT])
{
    uint8_t random[TELNET_MADE_CHARS];
    uint32_t index;

    memset(&record, 0, sizeof(record));
    record.format = TELNET_AUTH_FORMAT;
    record.kind = TELNET_AUTH_KIND_MADE;
    // 32 divides 256: five bits of each byte, every character equally likely.
    telnet_auth_random(random, sizeof(random));
    for (index = 0; index < TELNET_MADE_CHARS; index++)
    {
        record.made[index] = alphabet[random[index] & 0x1FU];
    }
    record.made[TELNET_MADE_CHARS] = '\0';
    telnet_auth_random(record.salt, TELNET_SALT_BYTES);
    hash_of(record.salt, record.made, record.hash);
    telnet_auth_save(&record);
    password_kind = TELNET_PASSWORD_MADE;
    failures = 0;
    format_made(record.made, text);
}


bool telnet_auth_ensure(char text[TELNET_MADE_TEXT])
{
    if (password_kind != TELNET_PASSWORD_NONE)
    {
        return false;
    }
    telnet_auth_make(text);
    return true;
}


TelnetPassword telnet_auth_password(void)
{
    return password_kind;
}


bool telnet_auth_made_text(char text[TELNET_MADE_TEXT])
{
    if (password_kind != TELNET_PASSWORD_MADE)
    {
        return false;
    }
    format_made(record.made, text);
    return true;
}


uint32_t telnet_auth_failures(void)
{
    return failures;
}
