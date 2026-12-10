/*
 * cfg_values: parsing, validation and formatting of setting values.
 *
 * Pure functions with no ESP-IDF dependency, shared by the settings store,
 * the serial console and other components (for example the Bluetooth
 * connection manager formatting a speaker address the same way the console
 * prints it). All functions are reentrant.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Buffer sizes, terminating NUL included. */
#define CFG_SSID_MAX           33   /* 802.11 SSID: 1..32 bytes */
#define CFG_PASSWORD_MAX       65   /* WPA passphrase 8..63, or 64 hex digits */
#define CFG_PLAYER_NAME_MAX    64   /* free text, 1..63 bytes (UTF-8 allowed) */
#define CFG_HOSTNAME_MAX       33   /* esp_netif accepts at most 32 characters */
#define CFG_SPEAKER_NAME_MAX   249  /* Bluetooth device name: up to 248 bytes */
#define CFG_BDADDR_STR_LEN     18   /* "xx:xx:xx:xx:xx:xx" + NUL */

#define CFG_OUTPUT_DELAY_MIN_MS   0
#define CFG_OUTPUT_DELAY_MAX_MS   5000
#define CFG_RING_MIN_MS           50
#define CFG_RING_MAX_MS           2000
#define CFG_VOLUME_MAX            100
#define CFG_RATE_44K              44100
#define CFG_RATE_48K              48000
/* Sendspin audio buffer in KiB; 0 means the Sendspin library's default. */
#define CFG_SENDSPIN_BUF_MIN_KB   16
#define CFG_SENDSPIN_BUF_MAX_KB   4096

/* Codec preference for the A2DP link. The values are stored: append only. */
typedef enum {
    CFG_CODEC_AUTO   = 0, /* best the speaker offers: aptX HD, then aptX, then SBC */
    CFG_CODEC_APTX   = 1, /* aptX, SBC when the speaker lacks it; aptX HD is not used */
    CFG_CODEC_SBC    = 2, /* SBC only, even when the speaker offers aptX or aptX HD */
    CFG_CODEC_APTXHD = 3, /* aptX HD, then aptX, then SBC (same order as auto) */
} cfg_codec_t;

#define CFG_CODEC_MAX CFG_CODEC_APTXHD

/* Codecs offered to the Sendspin server (at the rate and sample width of the
 * "rate" and "bits" settings, stereo). */
typedef enum {
    CFG_TRANSPORT_AUTO = 0, /* FLAC preferred, PCM as the alternative */
    CFG_TRANSPORT_FLAC = 1, /* FLAC only */
    CFG_TRANSPORT_PCM  = 2, /* uncompressed PCM only */
} cfg_transport_t;

/*
 * Bluetooth address "aa:bb:cc:dd:ee:ff" (':' or '-' separators, either
 * case). The all-zero and all-ones addresses are refused: neither can be a
 * speaker, and all-zero is what "no address stored" looks like elsewhere.
 * Returns true and fills addr[6] (most significant byte first, the order
 * esp_bd_addr_t uses) on success; addr is untouched on failure.
 */
bool cfg_bdaddr_parse(const char *s, uint8_t addr[6]);

/* Formats addr as lowercase "aa:bb:cc:dd:ee:ff"; out must hold
 * CFG_BDADDR_STR_LEN bytes. Returns out. */
char *cfg_bdaddr_format(const uint8_t addr[6], char out[CFG_BDADDR_STR_LEN]);

/* "auto", "aptx", "sbc", "aptxhd" (also "aptx-hd", "aptx_hd", "hd"),
 * case-insensitive. */
bool cfg_codec_parse(const char *s, cfg_codec_t *out);
/* Lowercase name; "?" for a value outside the enum. */
const char *cfg_codec_name(cfg_codec_t c);

/* "auto", "flac", "pcm", case-insensitive. */
bool cfg_transport_parse(const char *s, cfg_transport_t *out);
/* Lowercase name; "?" for a value outside the enum. */
const char *cfg_transport_name(cfg_transport_t t);

/* "on", "off", "1", "0", "yes", "no", "true", "false", case-insensitive. */
bool cfg_parse_bool(const char *s, bool *out);

/*
 * Unsigned decimal integer within [min, max]: digits only, no sign, no
 * spaces, no suffix. Returns false on any other input or when out of range.
 */
bool cfg_parse_uint(const char *s, uint32_t min, uint32_t max, uint32_t *out);

/* SSID: 1..32 bytes. Any byte value except NUL is legal in 802.11, but
 * control characters are refused because they cannot be typed back on the
 * console. */
bool cfg_ssid_valid(const char *s);

/* Password: empty (open network), 8..63 printable ASCII characters (WPA
 * passphrase), or exactly 64 hex digits (pre-shared key). */
bool cfg_password_valid(const char *s);

/* Player name: 1..63 bytes, no control characters, no leading or trailing
 * space. UTF-8 is accepted as is (not validated beyond the above). */
bool cfg_player_name_valid(const char *s);

/* Speaker name: 0..248 bytes, no control characters. Empty means none. */
bool cfg_speaker_name_valid(const char *s);

/* Default player name derived from the station MAC: "aptx-bridge-xxxx",
 * xxxx being the last two MAC bytes in lowercase hex. out must hold
 * CFG_PLAYER_NAME_MAX bytes. */
void cfg_default_player_name(const uint8_t mac[6], char out[CFG_PLAYER_NAME_MAX]);

/*
 * DHCP/mDNS host name derived from a player name: ASCII letters and digits
 * are kept (lowercased), every run of other bytes becomes one '-', leading
 * and trailing '-' are dropped, the result is cut to 32 characters. A name
 * with nothing usable gives "aptx-bridge". out must hold CFG_HOSTNAME_MAX
 * bytes.
 */
void cfg_hostname_from_name(const char *name, char out[CFG_HOSTNAME_MAX]);

/*
 * Writes s as a double-quoted string, escaping '"' and '\' with a backslash,
 * so the console output can be parsed back (and pasted back into the console,
 * whose argument splitter understands the same escapes). Truncates to fit;
 * the result is always NUL-terminated and quoted when outlen >= 3.
 * Returns out.
 */
char *cfg_quote(const char *s, char *out, size_t outlen);

#ifdef __cplusplus
}
#endif
