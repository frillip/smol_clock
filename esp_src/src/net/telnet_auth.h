/*
 * The telnet console's password. Telnet is plaintext, so this keeps out the
 * casual, not the determined: the password crosses the network as typed.
 *
 *   telnet passwd <password>  sets it (a protected command; always from
 *                             the USB serial console, which needs no login)
 *   telnet passwd new         has the clock make a new one
 *   telnet login <password>   authorises this telnet connection until it
 *                             closes
 *
 * Until a connection logs in, commands that change anything are refused on
 * it (commands.cpp says which).
 *
 * There is no default password. The first time telnet starts with none
 * stored, the clock makes one (telnet_auth_make): TELNET_MADE_CHARS
 * characters of Crockford's base32 from the hardware random number
 * generator (60 bits), shown as XXXX-XXXX-XXXX on the USB serial console,
 * and again by `telnet` there (never over telnet). So a made password is
 * kept readable in NVS: anyone at the USB console can set a password
 * anyway, so it gives away nothing that console does not. A login with it
 * takes any case, with or without the dashes, and I, L and O as 1, 1 and 0.
 * One set with `telnet passwd` is kept only salted and hashed (SHA-256), as
 * typed.
 *
 * TELNET_LOGIN_GRACE wrong passwords in a row, then each further one locks
 * logins for TELNET_LOCKOUT_MS: commands run as normal meanwhile, only login
 * is refused. Shared by all connections, so reconnecting gains nothing. A
 * good login or a password change starts the count again.
 *
 * Portable: storage and randomness are the platform's (telnet_auth_load,
 * _save, _random), so the host tests run the rest.
 */
#ifndef TELNET_AUTH_H
#define TELNET_AUTH_H

#include <stdbool.h>
#include <stdint.h>

#include "../util/sha256.h"

#define TELNET_PASSWORD_MIN 4U
#define TELNET_PASSWORD_MAX 64U
#define TELNET_LOGIN_GRACE  5U
#define TELNET_LOCKOUT_MS   30000U

#define TELNET_MADE_CHARS 12U // 60 bits
#define TELNET_MADE_TEXT  15U // XXXX-XXXX-XXXX and its NUL

// Format 1: format, salt, hash (49 bytes), a password set by hand.
// Format 2 adds which kind it is and, for one the clock made, its text.
#define TELNET_AUTH_FORMAT    2U
#define TELNET_AUTH_V1_BYTES  49U
#define TELNET_SALT_BYTES     16U
#define TELNET_AUTH_KIND_SET  0U
#define TELNET_AUTH_KIND_MADE 1U

typedef struct
{
    uint8_t format;
    uint8_t salt[TELNET_SALT_BYTES];
    uint8_t hash[SHA256_BYTES]; // SHA-256 of the salt, then the password
    uint8_t kind;               // TELNET_AUTH_KIND_*
    char made[TELNET_MADE_CHARS + 1U]; // the made password, NUL-ended; empty for one set
} TelnetAuthRecord;

typedef enum
{
    TELNET_PASSWORD_NONE, // none yet: no login possible
    TELNET_PASSWORD_MADE, // made by the clock
    TELNET_PASSWORD_SET,  // set with telnet passwd
} TelnetPassword;

typedef enum
{
    TELNET_LOGIN_OK,
    TELNET_LOGIN_WRONG,  // detail: attempts left before the lockout, 0 if now locked
    TELNET_LOGIN_LOCKED, // detail: seconds until a login is taken again
    TELNET_LOGIN_NONE,   // there is no password yet
} TelnetLogin;

// At start-up: the stored password, if any.
void telnet_auth_init(void);

TelnetLogin telnet_auth_login(const char *password, uint32_t now_ms, uint32_t *detail);

// A new password, stored. False if its length is outside
// TELNET_PASSWORD_MIN..MAX. Starts the wrong-password count again.
bool telnet_auth_set(const char *password);
// A new password made by the clock, stored; its text as shown.
void telnet_auth_make(char text[TELNET_MADE_TEXT]);
// One made if there is none (telnet starting): true if made now, its text
// in text.
bool telnet_auth_ensure(char text[TELNET_MADE_TEXT]);

TelnetPassword telnet_auth_password(void);
// A made password's text as shown (XXXX-XXXX-XXXX); false for any other.
bool telnet_auth_made_text(char text[TELNET_MADE_TEXT]);
// Wrong passwords since the last good login or change.
uint32_t telnet_auth_failures(void);

// The platform's (telnet_auth_nvs.cpp on the ESP). load: a format 1 record
// (TELNET_AUTH_V1_BYTES) is read into the start of the record, the rest
// zero.
bool telnet_auth_load(TelnetAuthRecord *record);
void telnet_auth_save(const TelnetAuthRecord *record);
void telnet_auth_random(uint8_t *data, uint32_t length);

#endif // TELNET_AUTH_H
