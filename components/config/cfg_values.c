/* Value parsing and formatting; see include/cfg_values.h. No ESP-IDF
 * dependency: this file is also built by the host tests. */

#include "cfg_values.h"

#include <stdio.h>
#include <string.h>

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static char lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool is_ascii_alnum(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* Control characters: C0 and DEL. Bytes >= 0x80 are UTF-8 and allowed. */
static bool has_control_char(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x20 || *p == 0x7f) {
            return true;
        }
    }
    return false;
}

bool cfg_bdaddr_parse(const char *s, uint8_t addr[6])
{
    if (s == NULL || strlen(s) != CFG_BDADDR_STR_LEN - 1) {
        return false;
    }
    uint8_t tmp[6];
    char sep = 0;
    for (int i = 0; i < 6; ++i) {
        const char *p = s + i * 3;
        int hi = hex_digit(p[0]);
        int lo = hex_digit(p[1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        tmp[i] = (uint8_t)(hi << 4 | lo);
        if (i < 5) {
            char c = p[2];
            if (c != ':' && c != '-') {
                return false;
            }
            if (sep == 0) {
                sep = c;
            } else if (c != sep) {
                return false; /* mixed separators */
            }
        }
    }
    bool all_zero = true;
    bool all_ones = true;
    for (int i = 0; i < 6; ++i) {
        all_zero = all_zero && tmp[i] == 0x00;
        all_ones = all_ones && tmp[i] == 0xff;
    }
    if (all_zero || all_ones) {
        return false;
    }
    memcpy(addr, tmp, 6);
    return true;
}

char *cfg_bdaddr_format(const uint8_t addr[6], char out[CFG_BDADDR_STR_LEN])
{
    snprintf(out, CFG_BDADDR_STR_LEN, "%02x:%02x:%02x:%02x:%02x:%02x",
             addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    return out;
}

static const char *const s_codec_names[] = {
    [CFG_CODEC_AUTO] = "auto",
    [CFG_CODEC_APTX] = "aptx",
    [CFG_CODEC_SBC] = "sbc",
    [CFG_CODEC_APTXHD] = "aptxhd",
};

/* Other spellings accepted for aptX HD. */
static const char *const s_codec_aptxhd_aliases[] = { "aptx-hd", "aptx_hd", "hd" };

static bool equal_nocase(const char *a, const char *b)
{
    for (; *a && *b; ++a, ++b) {
        if (lower_ascii(*a) != lower_ascii(*b)) {
            return false;
        }
    }
    return *a == *b;
}

bool cfg_codec_parse(const char *s, cfg_codec_t *out)
{
    if (s == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(s_codec_names) / sizeof(s_codec_names[0]); ++i) {
        if (equal_nocase(s, s_codec_names[i])) {
            *out = (cfg_codec_t)i;
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(s_codec_aptxhd_aliases) / sizeof(s_codec_aptxhd_aliases[0]); ++i) {
        if (equal_nocase(s, s_codec_aptxhd_aliases[i])) {
            *out = CFG_CODEC_APTXHD;
            return true;
        }
    }
    return false;
}

const char *cfg_codec_name(cfg_codec_t c)
{
    if ((unsigned)c < sizeof(s_codec_names) / sizeof(s_codec_names[0])) {
        return s_codec_names[c];
    }
    return "?";
}

static const char *const s_transport_names[] = {
    [CFG_TRANSPORT_AUTO] = "auto",
    [CFG_TRANSPORT_FLAC] = "flac",
    [CFG_TRANSPORT_PCM] = "pcm",
};

bool cfg_transport_parse(const char *s, cfg_transport_t *out)
{
    if (s == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(s_transport_names) / sizeof(s_transport_names[0]); ++i) {
        if (equal_nocase(s, s_transport_names[i])) {
            *out = (cfg_transport_t)i;
            return true;
        }
    }
    return false;
}

const char *cfg_transport_name(cfg_transport_t t)
{
    if ((unsigned)t < sizeof(s_transport_names) / sizeof(s_transport_names[0])) {
        return s_transport_names[t];
    }
    return "?";
}

bool cfg_parse_bool(const char *s, bool *out)
{
    static const char *const on[] = { "on", "1", "yes", "true" };
    static const char *const off[] = { "off", "0", "no", "false" };
    if (s == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(on) / sizeof(on[0]); ++i) {
        if (equal_nocase(s, on[i])) {
            *out = true;
            return true;
        }
        if (equal_nocase(s, off[i])) {
            *out = false;
            return true;
        }
    }
    return false;
}

bool cfg_parse_uint(const char *s, uint32_t min, uint32_t max, uint32_t *out)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    uint64_t v = 0;
    for (const char *p = s; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > UINT32_MAX) {
            return false;
        }
    }
    if (v < min || v > max) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

bool cfg_ssid_valid(const char *s)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    return n >= 1 && n <= CFG_SSID_MAX - 1 && !has_control_char(s);
}

bool cfg_password_valid(const char *s)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    if (n == 0) {
        return true;
    }
    if (n == 64) {
        for (size_t i = 0; i < n; ++i) {
            if (hex_digit(s[i]) < 0) {
                return false;
            }
        }
        return true;
    }
    if (n < 8 || n > 63) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return true;
}

bool cfg_player_name_valid(const char *s)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    if (n == 0 || n > CFG_PLAYER_NAME_MAX - 1 || has_control_char(s)) {
        return false;
    }
    return s[0] != ' ' && s[n - 1] != ' ';
}

bool cfg_speaker_name_valid(const char *s)
{
    return s != NULL && strlen(s) <= CFG_SPEAKER_NAME_MAX - 1 && !has_control_char(s);
}

void cfg_default_player_name(const uint8_t mac[6], char out[CFG_PLAYER_NAME_MAX])
{
    snprintf(out, CFG_PLAYER_NAME_MAX, "aptx-bridge-%02x%02x", mac[4], mac[5]);
}

void cfg_hostname_from_name(const char *name, char out[CFG_HOSTNAME_MAX])
{
    size_t n = 0;
    bool pending_dash = false;
    for (const char *p = name ? name : ""; *p && n < CFG_HOSTNAME_MAX - 1; ++p) {
        if (is_ascii_alnum(*p)) {
            if (pending_dash && n > 0) {
                out[n++] = '-';
                if (n == CFG_HOSTNAME_MAX - 1) {
                    break;
                }
            }
            pending_dash = false;
            out[n++] = lower_ascii(*p);
        } else {
            pending_dash = true;
        }
    }
    while (n > 0 && out[n - 1] == '-') {
        --n;
    }
    out[n] = '\0';
    if (n == 0) {
        snprintf(out, CFG_HOSTNAME_MAX, "aptx-bridge");
    }
}

char *cfg_quote(const char *s, char *out, size_t outlen)
{
    if (outlen == 0) {
        return out;
    }
    if (outlen < 3) {
        out[0] = '\0';
        return out;
    }
    size_t n = 0;
    out[n++] = '"';
    /* Keep room for the closing quote and the NUL. */
    for (const char *p = s ? s : ""; *p; ++p) {
        size_t need = (*p == '"' || *p == '\\') ? 2 : 1;
        if (n + need > outlen - 2) {
            break;
        }
        if (need == 2) {
            out[n++] = '\\';
        }
        out[n++] = *p;
    }
    out[n++] = '"';
    out[n] = '\0';
    return out;
}
