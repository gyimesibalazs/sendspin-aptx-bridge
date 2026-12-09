/*
 * Host tests for components/config: cfg_values (parsing, validation,
 * formatting) and cfg_settings (defaults, persistence, validation of stored
 * data, text interface, change notification, storage failures) on the
 * in-memory port in fake_port.c. Usage: test_config <test name>.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg_settings.h"
#include "cfg_values.h"
#include "fake_port.h"

void cfg_test_forget(void);

static int s_failures;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            s_failures++;                                                     \
        }                                                                     \
    } while (0)

#define CHECK_STR(a, b)                                                       \
    do {                                                                      \
        const char *a_ = (a), *b_ = (b);                                      \
        if (strcmp(a_, b_) != 0) {                                            \
            fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, a_, b_); \
            s_failures++;                                                     \
        }                                                                     \
    } while (0)

/* Fresh store, fresh module state, cfg_init() done. */
static void boot_clean(void)
{
    cfg_test_forget();
    fake_reset();
    CHECK(cfg_init() == ESP_OK);
}

/* Keeps the store, forgets RAM state: a reboot. */
static void reboot(void)
{
    cfg_test_forget();
    CHECK(cfg_init() == ESP_OK);
}

/* ------------------------------------------------------------------------ */
/* cfg_values */

static void test_bdaddr(void)
{
    uint8_t a[6];
    char s[CFG_BDADDR_STR_LEN];
    const uint8_t want[6] = { 0x00, 0x1a, 0x7d, 0xda, 0x71, 0x13 };

    CHECK(cfg_bdaddr_parse("00:1a:7d:da:71:13", a) && memcmp(a, want, 6) == 0);
    CHECK(cfg_bdaddr_parse("00:1A:7D:DA:71:13", a) && memcmp(a, want, 6) == 0);
    CHECK(cfg_bdaddr_parse("00-1a-7d-da-71-13", a) && memcmp(a, want, 6) == 0);
    CHECK_STR(cfg_bdaddr_format(want, s), "00:1a:7d:da:71:13");

    /* Round trip of every byte value position. */
    for (int v = 0; v < 256; ++v) {
        uint8_t in[6] = { (uint8_t)v, 0x11, 0x22, 0x33, 0x44, (uint8_t)(255 - v) };
        uint8_t out[6];
        CHECK(cfg_bdaddr_parse(cfg_bdaddr_format(in, s), out) && memcmp(in, out, 6) == 0);
    }

    uint8_t untouched[6] = { 1, 2, 3, 4, 5, 6 };
    memcpy(a, untouched, 6);
    const char *bad[] = {
        "", "00:1a:7d:da:71", "00:1a:7d:da:71:13:", "00:1a:7d:da:71:1", "001a7dda7113",
        "00:1a:7d:da:71:1g", "00:1a-7d:da:71:13", "00 1a 7d da 71 13", " 00:1a:7d:da:71:13",
        "00:1a:7d:da:71:13 ", "00:00:00:00:00:00", "ff:ff:ff:ff:ff:ff", "FF-FF-FF-FF-FF-FF",
        "0x:1a:7d:da:71:13",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        if (cfg_bdaddr_parse(bad[i], a)) {
            fprintf(stderr, "accepted bad address \"%s\"\n", bad[i]);
            s_failures++;
        }
    }
    CHECK(!cfg_bdaddr_parse(NULL, a));
    CHECK(memcmp(a, untouched, 6) == 0);
}

static void test_codec(void)
{
    cfg_codec_t c = CFG_CODEC_SBC;
    CHECK(cfg_codec_parse("auto", &c) && c == CFG_CODEC_AUTO);
    CHECK(cfg_codec_parse("aptx", &c) && c == CFG_CODEC_APTX);
    CHECK(cfg_codec_parse("aptX", &c) && c == CFG_CODEC_APTX);
    CHECK(cfg_codec_parse("SBC", &c) && c == CFG_CODEC_SBC);
    CHECK(cfg_codec_parse("aptxhd", &c) && c == CFG_CODEC_APTXHD);
    c = CFG_CODEC_SBC;
    CHECK(cfg_codec_parse("aptX-HD", &c) && c == CFG_CODEC_APTXHD);
    c = CFG_CODEC_SBC;
    CHECK(cfg_codec_parse("aptx_hd", &c) && c == CFG_CODEC_APTXHD);
    c = CFG_CODEC_SBC;
    CHECK(cfg_codec_parse("HD", &c) && c == CFG_CODEC_APTXHD);
    CHECK(!cfg_codec_parse("", &c));
    CHECK(!cfg_codec_parse("aac", &c));
    CHECK(!cfg_codec_parse("aptx hd", &c));
    CHECK(!cfg_codec_parse("aptxhd ", &c));
    CHECK(!cfg_codec_parse("h", &c));
    CHECK(!cfg_codec_parse("sbc ", &c));
    CHECK(!cfg_codec_parse("sb", &c));
    CHECK(!cfg_codec_parse(NULL, &c));
    CHECK_STR(cfg_codec_name(CFG_CODEC_AUTO), "auto");
    CHECK_STR(cfg_codec_name(CFG_CODEC_APTX), "aptx");
    CHECK_STR(cfg_codec_name(CFG_CODEC_SBC), "sbc");
    CHECK_STR(cfg_codec_name(CFG_CODEC_APTXHD), "aptxhd");
    /* Stored values keep their meaning: new codecs are appended. */
    CHECK(CFG_CODEC_AUTO == 0 && CFG_CODEC_APTX == 1 && CFG_CODEC_SBC == 2 && CFG_CODEC_APTXHD == 3);
    CHECK_STR(cfg_codec_name((cfg_codec_t)4), "?");
    CHECK_STR(cfg_codec_name((cfg_codec_t)7), "?");
}

static void test_transport_values(void)
{
    cfg_transport_t t = CFG_TRANSPORT_PCM;
    CHECK(cfg_transport_parse("auto", &t) && t == CFG_TRANSPORT_AUTO);
    CHECK(cfg_transport_parse("FLAC", &t) && t == CFG_TRANSPORT_FLAC);
    CHECK(cfg_transport_parse("pcm", &t) && t == CFG_TRANSPORT_PCM);
    CHECK(!cfg_transport_parse("", &t));
    CHECK(!cfg_transport_parse("opus", &t));
    CHECK(!cfg_transport_parse("fla", &t));
    CHECK(!cfg_transport_parse("pcm ", &t));
    CHECK(!cfg_transport_parse(NULL, &t));
    CHECK(t == CFG_TRANSPORT_PCM);
    CHECK_STR(cfg_transport_name(CFG_TRANSPORT_AUTO), "auto");
    CHECK_STR(cfg_transport_name(CFG_TRANSPORT_FLAC), "flac");
    CHECK_STR(cfg_transport_name(CFG_TRANSPORT_PCM), "pcm");
    CHECK_STR(cfg_transport_name((cfg_transport_t)7), "?");

    bool b = false;
    CHECK(cfg_parse_bool("on", &b) && b);
    CHECK(cfg_parse_bool("OFF", &b) && !b);
    CHECK(cfg_parse_bool("1", &b) && b);
    CHECK(cfg_parse_bool("0", &b) && !b);
    CHECK(cfg_parse_bool("Yes", &b) && b);
    CHECK(cfg_parse_bool("false", &b) && !b);
    CHECK(!cfg_parse_bool("", &b));
    CHECK(!cfg_parse_bool("o", &b));
    CHECK(!cfg_parse_bool("onn", &b));
    CHECK(!cfg_parse_bool("2", &b));
    CHECK(!cfg_parse_bool(NULL, &b));
    CHECK(!b);
}

static void test_uint(void)
{
    uint32_t v = 42;
    CHECK(cfg_parse_uint("0", 0, 5000, &v) && v == 0);
    CHECK(cfg_parse_uint("5000", 0, 5000, &v) && v == 5000);
    CHECK(cfg_parse_uint("0200", 0, 5000, &v) && v == 200);
    CHECK(cfg_parse_uint("4294967295", 0, UINT32_MAX, &v) && v == UINT32_MAX);
    v = 7;
    CHECK(!cfg_parse_uint("5001", 0, 5000, &v));
    CHECK(!cfg_parse_uint("49", 50, 2000, &v));
    CHECK(!cfg_parse_uint("", 0, 10, &v));
    CHECK(!cfg_parse_uint("-1", 0, 10, &v));
    CHECK(!cfg_parse_uint("+1", 0, 10, &v));
    CHECK(!cfg_parse_uint(" 1", 0, 10, &v));
    CHECK(!cfg_parse_uint("1 ", 0, 10, &v));
    CHECK(!cfg_parse_uint("200ms", 0, 5000, &v));
    CHECK(!cfg_parse_uint("1.5", 0, 10, &v));
    CHECK(!cfg_parse_uint("4294967296", 0, UINT32_MAX, &v));
    CHECK(!cfg_parse_uint("99999999999999999999", 0, UINT32_MAX, &v));
    CHECK(!cfg_parse_uint(NULL, 0, 10, &v));
    CHECK(v == 7);
}

static void test_wifi_values(void)
{
    CHECK(cfg_ssid_valid("a"));
    CHECK(cfg_ssid_valid("My Home Network"));
    CHECK(cfg_ssid_valid("12345678901234567890123456789012"));   /* 32 */
    CHECK(!cfg_ssid_valid("123456789012345678901234567890123")); /* 33 */
    CHECK(!cfg_ssid_valid(""));
    CHECK(!cfg_ssid_valid("tab\there"));
    CHECK(!cfg_ssid_valid(NULL));
    CHECK(cfg_ssid_valid("K\xc3\xa1v\xc3\xa9h\xc3\xa1z")); /* UTF-8 */

    CHECK(cfg_password_valid(""));
    CHECK(!cfg_password_valid("1234567"));
    CHECK(cfg_password_valid("12345678"));
    CHECK(cfg_password_valid("pass with spaces and \"quotes\""));
    CHECK(cfg_password_valid("123456789012345678901234567890123456789012345678901234567890123")); /* 63 */
    CHECK(cfg_password_valid("0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcdef")); /* 64 hex */
    CHECK(!cfg_password_valid("0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcdeg")); /* 64 non-hex */
    CHECK(!cfg_password_valid("0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789abcdef0")); /* 65 */
    CHECK(!cfg_password_valid("passw\xc3\xb6rd")); /* WPA passphrases are ASCII */
    CHECK(!cfg_password_valid("new\nline1"));
    CHECK(!cfg_password_valid(NULL));
}

static void test_names(void)
{
    CHECK(cfg_player_name_valid("Living Room"));
    CHECK(cfg_player_name_valid("x"));
    CHECK(cfg_player_name_valid("Nappali \xe2\x80\x93 hangfal"));
    CHECK(!cfg_player_name_valid(""));
    CHECK(!cfg_player_name_valid(" leading"));
    CHECK(!cfg_player_name_valid("trailing "));
    CHECK(!cfg_player_name_valid("bell\a"));
    CHECK(!cfg_player_name_valid("del\x7f"));
    CHECK(!cfg_player_name_valid(NULL));
    char n63[64], n64[65];
    memset(n63, 'a', 63);
    n63[63] = '\0';
    memset(n64, 'a', 64);
    n64[64] = '\0';
    CHECK(cfg_player_name_valid(n63));
    CHECK(!cfg_player_name_valid(n64));

    CHECK(cfg_speaker_name_valid(""));
    CHECK(cfg_speaker_name_valid("JBL Charge 5"));
    CHECK(!cfg_speaker_name_valid("a\x1b[2J"));
    char s248[249], s249[250];
    memset(s248, 'b', 248);
    s248[248] = '\0';
    memset(s249, 'b', 249);
    s249[249] = '\0';
    CHECK(cfg_speaker_name_valid(s248));
    CHECK(!cfg_speaker_name_valid(s249));

    char out[CFG_PLAYER_NAME_MAX];
    const uint8_t mac[6] = { 0x24, 0x0a, 0xc4, 0x12, 0xAB, 0x0D };
    cfg_default_player_name(mac, out);
    CHECK_STR(out, "aptx-bridge-ab0d");
    CHECK(cfg_player_name_valid(out));
}

static void test_hostname(void)
{
    char h[CFG_HOSTNAME_MAX];
    cfg_hostname_from_name("aptx-bridge-ab0d", h);
    CHECK_STR(h, "aptx-bridge-ab0d");
    cfg_hostname_from_name("Living Room", h);
    CHECK_STR(h, "living-room");
    cfg_hostname_from_name("  --Kitchen  &  Bath!!", h);
    CHECK_STR(h, "kitchen-bath");
    cfg_hostname_from_name("Nappali \xe2\x80\x93 hangfal", h);
    CHECK_STR(h, "nappali-hangfal");
    cfg_hostname_from_name("\xc3\xa9\xc3\xa9\xc3\xa9", h);
    CHECK_STR(h, "aptx-bridge");
    cfg_hostname_from_name("", h);
    CHECK_STR(h, "aptx-bridge");
    cfg_hostname_from_name(NULL, h);
    CHECK_STR(h, "aptx-bridge");
    /* 40 letters: cut to 32. */
    cfg_hostname_from_name("abcdefghijklmnopqrstuvwxyzabcdefghijklmn", h);
    CHECK_STR(h, "abcdefghijklmnopqrstuvwxyzabcdef");
    /* The cut lands right after a separator: no trailing dash. */
    cfg_hostname_from_name("abcdefghijklmnopqrstuvwxyzabcde fgh", h);
    CHECK_STR(h, "abcdefghijklmnopqrstuvwxyzabcde");
    cfg_hostname_from_name("abcdefghijklmnopqrstuvwxyzabcd efgh", h);
    CHECK_STR(h, "abcdefghijklmnopqrstuvwxyzabcd-e");
    CHECK(strlen(h) == 32);
}

static void test_quote(void)
{
    char q[64];
    CHECK_STR(cfg_quote("plain", q, sizeof(q)), "\"plain\"");
    CHECK_STR(cfg_quote("", q, sizeof(q)), "\"\"");
    CHECK_STR(cfg_quote(NULL, q, sizeof(q)), "\"\"");
    CHECK_STR(cfg_quote("a \"b\" c\\d", q, sizeof(q)), "\"a \\\"b\\\" c\\\\d\"");
    /* Truncation keeps the closing quote and never splits an escape. */
    char small[8];
    CHECK_STR(cfg_quote("abcdefghij", small, sizeof(small)), "\"abcde\"");
    CHECK_STR(cfg_quote("abcd\"ef", small, sizeof(small)), "\"abcd\"");
    CHECK_STR(cfg_quote("abc\"ef", small, sizeof(small)), "\"abc\\\"\"");
    char tiny[3];
    CHECK_STR(cfg_quote("abc", tiny, sizeof(tiny)), "\"\"");
    char two[2] = { 'x', 'x' };
    CHECK_STR(cfg_quote("abc", two, sizeof(two)), "");
}

/* ------------------------------------------------------------------------ */
/* cfg_settings */

static void test_defaults(void)
{
    const uint8_t mac[6] = { 0x24, 0x0a, 0xc4, 0x12, 0x34, 0x56 };
    fake_set_mac(mac);
    boot_clean();

    char ssid[CFG_SSID_MAX] = "x", pass[CFG_PASSWORD_MAX] = "x";
    CHECK(!cfg_get_wifi(ssid, pass));
    CHECK_STR(ssid, "");
    CHECK_STR(pass, "");
    char name[CFG_PLAYER_NAME_MAX];
    cfg_get_player_name(name);
    CHECK_STR(name, "aptx-bridge-3456");
    char host[CFG_HOSTNAME_MAX];
    cfg_get_hostname(host);
    CHECK_STR(host, "aptx-bridge-3456");
    uint8_t a[6];
    CHECK(!cfg_get_speaker_addr(a));
    char spk[CFG_SPEAKER_NAME_MAX] = "x";
    cfg_get_speaker_name(spk);
    CHECK_STR(spk, "");
    CHECK(cfg_get_codec() == CFG_CODEC_AUTO);
    CHECK(cfg_get_output_delay_ms() == CFG_DEFAULT_OUTPUT_DELAY_MS);
    CHECK(cfg_get_ring_ms() == CFG_DEFAULT_RING_MS);
    CHECK(cfg_get_volume() == CFG_DEFAULT_VOLUME);
    CHECK(cfg_get_transport() == CFG_TRANSPORT_AUTO);
    CHECK(cfg_get_sendspin_buf_kb() == 0);
    CHECK(!cfg_get_sendspin_guest());
    CHECK(cfg_get_bt_afh_auto());
    CHECK(cfg_get_bt_master());
    CHECK(cfg_get_rate() == 48000);
    CHECK(cfg_get_bits() == 24);
    CHECK(fake_write_count() == 0); /* loading defaults writes nothing */

    char all[1024];
    cfg_format_all(all, sizeof(all));
    CHECK_STR(all, "wifi_ssid=\"\" wifi_password=<none> name=\"aptx-bridge-3456\" "
                   "hostname=aptx-bridge-3456 speaker_addr=<none> speaker_name=\"\" codec=auto "
                   "delay=200 ring=200 volume=50 transport=auto sendspin_buf=0 sendspin_guest=off "
                   "bt_afh=auto bt_role=master rate=48000 bits=24");

    /* A second cfg_init() is a no-op. */
    CHECK(cfg_init() == ESP_OK);
}

static void test_persist(void)
{
    boot_clean();
    const uint8_t addr[6] = { 0x00, 0x1a, 0x7d, 0xda, 0x71, 0x13 };
    CHECK(cfg_set_wifi("Home Net", "secret pass 1") == ESP_OK);
    CHECK(cfg_set_player_name("Living Room") == ESP_OK);
    CHECK(cfg_set_speaker(addr, "JBL Charge 5") == ESP_OK);
    CHECK(cfg_set_codec(CFG_CODEC_SBC) == ESP_OK);
    CHECK(cfg_set_output_delay_ms(350) == ESP_OK);
    CHECK(cfg_set_ring_ms(300) == ESP_OK);
    CHECK(cfg_set_volume(0) == ESP_OK);

    reboot();
    char ssid[CFG_SSID_MAX], pass[CFG_PASSWORD_MAX];
    CHECK(cfg_get_wifi(ssid, pass));
    CHECK_STR(ssid, "Home Net");
    CHECK_STR(pass, "secret pass 1");
    char name[CFG_PLAYER_NAME_MAX];
    cfg_get_player_name(name);
    CHECK_STR(name, "Living Room");
    char host[CFG_HOSTNAME_MAX];
    cfg_get_hostname(host);
    CHECK_STR(host, "living-room");
    uint8_t a[6];
    CHECK(cfg_get_speaker_addr(a) && memcmp(a, addr, 6) == 0);
    char spk[CFG_SPEAKER_NAME_MAX];
    cfg_get_speaker_name(spk);
    CHECK_STR(spk, "JBL Charge 5");
    CHECK(cfg_get_codec() == CFG_CODEC_SBC);
    CHECK(cfg_get_output_delay_ms() == 350);
    CHECK(cfg_get_ring_ms() == 300);
    CHECK(cfg_get_volume() == 0);

    /* aptX HD is stored as its own value and survives a reboot. */
    CHECK(cfg_set_codec(CFG_CODEC_APTXHD) == ESP_OK);
    reboot();
    CHECK(cfg_get_codec() == CFG_CODEC_APTXHD);

    /* Open network, then back to the default name: both survive a reboot. */
    CHECK(cfg_set_wifi("Cafe", "") == ESP_OK);
    CHECK(cfg_set_player_name("") == ESP_OK);
    CHECK(!fake_has("name"));
    CHECK(!fake_has("wifi_pass"));
    reboot();
    CHECK(cfg_get_wifi(ssid, pass));
    CHECK_STR(ssid, "Cafe");
    CHECK_STR(pass, "");
    cfg_get_player_name(name);
    CHECK_STR(name, "aptx-bridge-3456");

    CHECK(cfg_clear_wifi() == ESP_OK);
    reboot();
    CHECK(!cfg_get_wifi(ssid, pass));
}

static void test_invalid_stored(void)
{
    cfg_test_forget();
    fake_reset();
    fake_put_str("wifi_ssid", "");               /* invalid SSID: empty */
    fake_put_str("wifi_pass", "short");          /* ignored with the SSID */
    fake_put_str("name", " bad name");           /* leading space */
    fake_put_blob("spk_addr", "\x01\x02\x03", 3); /* wrong size */
    fake_put_str("spk_name", "esc\x1b");         /* control character */
    fake_put_u32("codec", 7);
    fake_put_u32("delay_ms", 5001);
    fake_put_str("ring_ms", "300");              /* wrong type */
    fake_put_u32("volume", 101);
    CHECK(cfg_init() == ESP_OK);

    char ssid[CFG_SSID_MAX], pass[CFG_PASSWORD_MAX];
    CHECK(!cfg_get_wifi(ssid, pass));
    CHECK_STR(pass, "");
    char name[CFG_PLAYER_NAME_MAX];
    cfg_get_player_name(name);
    CHECK_STR(name, "aptx-bridge-3456");
    uint8_t a[6];
    CHECK(!cfg_get_speaker_addr(a));
    char spk[CFG_SPEAKER_NAME_MAX];
    cfg_get_speaker_name(spk);
    CHECK_STR(spk, "");
    CHECK(cfg_get_codec() == CFG_CODEC_AUTO);
    CHECK(cfg_get_output_delay_ms() == CFG_DEFAULT_OUTPUT_DELAY_MS);
    CHECK(cfg_get_ring_ms() == CFG_DEFAULT_RING_MS);
    CHECK(cfg_get_volume() == CFG_DEFAULT_VOLUME);

    /* The last codec value loads; one past it falls back to auto. */
    cfg_test_forget();
    fake_reset();
    fake_put_u32("codec", CFG_CODEC_APTXHD);
    CHECK(cfg_init() == ESP_OK);
    CHECK(cfg_get_codec() == CFG_CODEC_APTXHD);
    cfg_test_forget();
    fake_reset();
    fake_put_u32("codec", CFG_CODEC_APTXHD + 1);
    CHECK(cfg_init() == ESP_OK);
    CHECK(cfg_get_codec() == CFG_CODEC_AUTO);

    /* An all-zero address blob is "none", a too-long name falls back. */
    cfg_test_forget();
    fake_reset();
    fake_put_blob("spk_addr", "\0\0\0\0\0\0", 6);
    char longname[100];
    memset(longname, 'n', 99);
    longname[99] = '\0';
    fake_put_str("name", longname);
    fake_put_str("wifi_ssid", "Net");
    fake_put_str("wifi_pass", "1234567");        /* too short: password dropped */
    CHECK(cfg_init() == ESP_OK);
    CHECK(!cfg_get_speaker_addr(a));
    cfg_get_player_name(name);
    CHECK_STR(name, "aptx-bridge-3456");
    CHECK(cfg_get_wifi(ssid, pass));
    CHECK_STR(ssid, "Net");
    CHECK_STR(pass, "");
}

static void test_set_by_key(void)
{
    boot_clean();
    char msg[256];

    CHECK(cfg_set_by_key("delay", "250", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "delay=250");
    CHECK(cfg_set_by_key("delay", "5000", msg, sizeof(msg)) == ESP_OK);
    CHECK(cfg_set_by_key("delay", "0", msg, sizeof(msg)) == ESP_OK);
    CHECK(cfg_set_by_key("delay", "5001", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(strstr(msg, "0..5000") != NULL);
    CHECK(cfg_set_by_key("delay", "-5", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_by_key("delay", "", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_get_output_delay_ms() == 0);

    CHECK(cfg_set_by_key("ring", "49", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_by_key("ring", "2001", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_by_key("ring", "50", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "ring=50");

    CHECK(cfg_set_by_key("volume", "100", msg, sizeof(msg)) == ESP_OK);
    CHECK(cfg_set_by_key("volume", "101", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_get_volume() == 100);

    CHECK(cfg_set_by_key("codec", "APTX", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "codec=aptx");
    CHECK(cfg_set_by_key("codec", "aptx-hd", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "codec=aptxhd");
    CHECK(cfg_get_codec() == CFG_CODEC_APTXHD);
    CHECK(cfg_set_by_key("codec", "APTX", msg, sizeof(msg)) == ESP_OK);
    CHECK(cfg_set_by_key("codec", "ldac", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK_STR(msg, "codec must be auto, aptxhd, aptx or sbc");

    CHECK(cfg_set_by_key("name", "Kitchen \"Main\"", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "name=\"Kitchen \\\"Main\\\"\"");
    CHECK(cfg_set_by_key("name", "", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "name=\"aptx-bridge-3456\"");

    CHECK(cfg_set_by_key("speaker_addr", "AA:BB:CC:DD:EE:01", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "speaker_addr=aa:bb:cc:dd:ee:01");
    CHECK(cfg_set_by_key("speaker_addr", "AA:BB:CC:DD:EE", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_by_key("speaker_addr", "", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "speaker_addr=<none>");
    CHECK(cfg_set_by_key("speaker_name", "Bose Mini", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "speaker_name=\"Bose Mini\"");

    /* Password before SSID is refused; then SSID, then password. */
    CHECK(cfg_set_by_key("wifi_password", "abcdefgh", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(strstr(msg, "wifi_ssid first") != NULL);
    CHECK(cfg_set_by_key("wifi_ssid", "Net 5", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "wifi_ssid=\"Net 5\"");
    CHECK(cfg_set_by_key("wifi_password", "abcdefgh", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "wifi_password=<set>");
    CHECK(cfg_set_by_key("wifi_password", "abc", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    /* Changing the SSID keeps the password. */
    CHECK(cfg_set_by_key("wifi_ssid", "Net 6", msg, sizeof(msg)) == ESP_OK);
    char ssid[CFG_SSID_MAX], pass[CFG_PASSWORD_MAX];
    CHECK(cfg_get_wifi(ssid, pass));
    CHECK_STR(ssid, "Net 6");
    CHECK_STR(pass, "abcdefgh");
    /* Empty SSID clears both. */
    CHECK(cfg_set_by_key("wifi_ssid", "", msg, sizeof(msg)) == ESP_OK);
    CHECK(!cfg_get_wifi(ssid, pass));
    CHECK_STR(pass, "");

    CHECK(cfg_set_by_key("nope", "1", msg, sizeof(msg)) == ESP_ERR_NOT_FOUND);
    CHECK_STR(msg, "unknown key");
    CHECK(cfg_set_by_key("hostname", "x", msg, sizeof(msg)) == ESP_ERR_NOT_FOUND);
    CHECK(cfg_set_by_key(NULL, "x", msg, sizeof(msg)) == ESP_ERR_NOT_FOUND);
    CHECK(cfg_set_by_key("volume", "5", NULL, 0) == ESP_OK);

    char out[128];
    CHECK(cfg_get_by_key("volume", out, sizeof(out)) == ESP_OK);
    CHECK_STR(out, "volume=5");
    CHECK(cfg_get_by_key("hostname", out, sizeof(out)) == ESP_OK);
    CHECK_STR(out, "hostname=aptx-bridge-3456");
    CHECK(cfg_get_by_key("bogus", out, sizeof(out)) == ESP_ERR_NOT_FOUND);
    CHECK_STR(out, "");

    /* Every listed key is accepted by get. */
    char keys[256];
    snprintf(keys, sizeof(keys), "%s", cfg_key_list());
    for (char *k = strtok(keys, " "); k; k = strtok(NULL, " ")) {
        CHECK(cfg_get_by_key(k, out, sizeof(out)) == ESP_OK);
    }

    /* A small output buffer truncates without overrun. */
    char small[10];
    memset(small, 'z', sizeof(small));
    cfg_format_all(small, sizeof(small));
    CHECK(strlen(small) == sizeof(small) - 1);
}

static void test_secrets(void)
{
    boot_clean();
    const char *secret = "TopSecret-Passw0rd";
    CHECK(cfg_set_wifi("Net", secret) == ESP_OK);
    char buf[1024], msg[256];
    cfg_format_all(buf, sizeof(buf));
    CHECK(strstr(buf, secret) == NULL);
    CHECK(strstr(buf, "wifi_password=<set>") != NULL);
    CHECK(cfg_get_by_key("wifi_password", buf, sizeof(buf)) == ESP_OK);
    CHECK(strstr(buf, "Secret") == NULL);
    CHECK(cfg_set_by_key("wifi_password", "another-secret-1", msg, sizeof(msg)) == ESP_OK);
    CHECK(strstr(msg, "another") == NULL);
    CHECK(cfg_set_by_key("wifi_password", "bad", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(strstr(msg, "bad") == NULL);
}

static int s_events[CFG_KEY_ALL + 1];
static int s_events_b;

static void count_cb(cfg_key_t key, void *ctx)
{
    CHECK(ctx == &s_events);
    s_events[key]++;
}

/* A listener may call getters and setters (the lock is not held). */
static void reentrant_cb(cfg_key_t key, void *ctx)
{
    (void)ctx;
    s_events_b++;
    if (key == CFG_KEY_CODEC) {
        CHECK(cfg_get_codec() == CFG_CODEC_SBC);
        CHECK(cfg_set_volume(11) == ESP_OK);
    }
}

static void test_notify(void)
{
    boot_clean();
    memset(s_events, 0, sizeof(s_events));
    s_events_b = 0;
    CHECK(cfg_on_change(count_cb, &s_events) == ESP_OK);
    CHECK(cfg_on_change(reentrant_cb, NULL) == ESP_OK);
    CHECK(cfg_on_change(NULL, NULL) == ESP_ERR_INVALID_ARG);

    const uint8_t addr[6] = { 1, 2, 3, 4, 5, 6 };
    CHECK(cfg_set_wifi("Net", "12345678") == ESP_OK);
    CHECK(cfg_set_player_name("P") == ESP_OK);
    CHECK(cfg_set_speaker_addr(addr) == ESP_OK);
    CHECK(cfg_set_speaker_name("S") == ESP_OK);
    CHECK(cfg_set_codec(CFG_CODEC_SBC) == ESP_OK); /* reentrant_cb sets volume */
    CHECK(cfg_set_output_delay_ms(1) == ESP_OK);
    CHECK(cfg_set_ring_ms(100) == ESP_OK);
    CHECK(s_events[CFG_KEY_WIFI] == 1);
    CHECK(s_events[CFG_KEY_PLAYER_NAME] == 1);
    CHECK(s_events[CFG_KEY_SPEAKER] == 2);
    CHECK(s_events[CFG_KEY_CODEC] == 1);
    CHECK(s_events[CFG_KEY_VOLUME] == 1);
    CHECK(s_events[CFG_KEY_OUTPUT_DELAY] == 1);
    CHECK(s_events[CFG_KEY_RING] == 1);
    CHECK(s_events_b == 8);
    CHECK(cfg_get_volume() == 11);

    /* Rejected values notify nobody. */
    CHECK(cfg_set_ring_ms(10) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_codec((cfg_codec_t)9) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_codec((cfg_codec_t)4) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_wifi("", "12345678") == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_wifi("Net", "short") == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_player_name("bad\n") == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_output_delay_ms(5001) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_volume(101) == ESP_ERR_INVALID_ARG);
    const uint8_t zero[6] = { 0 };
    CHECK(cfg_set_speaker_addr(zero) == ESP_ERR_INVALID_ARG);
    CHECK(s_events_b == 8);

    /* The table fills up. */
    for (int i = 2; i < CFG_MAX_LISTENERS; ++i) {
        CHECK(cfg_on_change(reentrant_cb, NULL) == ESP_OK);
    }
    CHECK(cfg_on_change(reentrant_cb, NULL) == ESP_ERR_NO_MEM);
}

static void test_unchanged_no_write(void)
{
    boot_clean();
    memset(s_events, 0, sizeof(s_events));
    CHECK(cfg_on_change(count_cb, &s_events) == ESP_OK);
    const uint8_t addr[6] = { 1, 2, 3, 4, 5, 6 };
    CHECK(cfg_set_volume(30) == ESP_OK);
    CHECK(cfg_set_wifi("Net", "12345678") == ESP_OK);
    CHECK(cfg_set_speaker(addr, "S") == ESP_OK);
    CHECK(cfg_set_player_name("P") == ESP_OK);
    unsigned w = fake_write_count();
    int before = s_events[CFG_KEY_VOLUME] + s_events[CFG_KEY_WIFI] + s_events[CFG_KEY_SPEAKER] +
                 s_events[CFG_KEY_PLAYER_NAME] + s_events[CFG_KEY_CODEC] + s_events[CFG_KEY_OUTPUT_DELAY];

    CHECK(cfg_set_volume(30) == ESP_OK);
    CHECK(cfg_set_wifi("Net", "12345678") == ESP_OK);
    CHECK(cfg_set_speaker(addr, "S") == ESP_OK);
    CHECK(cfg_set_speaker_addr(addr) == ESP_OK);
    CHECK(cfg_set_speaker_name("S") == ESP_OK);
    CHECK(cfg_set_player_name("P") == ESP_OK);
    CHECK(cfg_set_codec(CFG_CODEC_AUTO) == ESP_OK);
    CHECK(cfg_set_output_delay_ms(CFG_DEFAULT_OUTPUT_DELAY_MS) == ESP_OK);
    CHECK(fake_write_count() == w);
    int after = s_events[CFG_KEY_VOLUME] + s_events[CFG_KEY_WIFI] + s_events[CFG_KEY_SPEAKER] +
                s_events[CFG_KEY_PLAYER_NAME] + s_events[CFG_KEY_CODEC] + s_events[CFG_KEY_OUTPUT_DELAY];
    CHECK(after == before);

    /* Default name when already default, clearing what is clear. */
    CHECK(cfg_set_player_name(NULL) == ESP_OK);
    w = fake_write_count();
    CHECK(cfg_set_player_name("") == ESP_OK);
    CHECK(fake_write_count() == w);
    CHECK(cfg_clear_wifi() == ESP_OK);
    w = fake_write_count();
    CHECK(cfg_clear_wifi() == ESP_OK);
    CHECK(fake_write_count() == w);
    CHECK(cfg_set_speaker(NULL, NULL) == ESP_OK);
    w = fake_write_count();
    CHECK(cfg_set_speaker(NULL, "") == ESP_OK);
    CHECK(cfg_set_speaker_addr(NULL) == ESP_OK);
    CHECK(fake_write_count() == w);
}

static void test_write_failure(void)
{
    boot_clean();
    memset(s_events, 0, sizeof(s_events));
    CHECK(cfg_on_change(count_cb, &s_events) == ESP_OK);
    CHECK(cfg_set_output_delay_ms(300) == ESP_OK);
    fake_fail_writes(0x1105); /* some NVS error */
    CHECK(cfg_set_output_delay_ms(400) == 0x1105);
    CHECK(cfg_get_output_delay_ms() == 300);
    CHECK(cfg_set_wifi("Net", "12345678") == 0x1105);
    CHECK(!cfg_get_wifi(NULL, NULL));
    char msg[128];
    CHECK(cfg_set_by_key("volume", "9", msg, sizeof(msg)) == 0x1105);
    CHECK(strncmp(msg, "storage error", 13) == 0);
    CHECK(cfg_get_volume() == CFG_DEFAULT_VOLUME);
    CHECK(cfg_factory_reset() == 0x1105);
    CHECK(cfg_get_output_delay_ms() == 300);
    CHECK(s_events[CFG_KEY_OUTPUT_DELAY] == 1);
    CHECK(s_events[CFG_KEY_WIFI] == 0);
    CHECK(s_events[CFG_KEY_ALL] == 0);
    fake_fail_writes(ESP_OK);
}

static void test_open_failure(void)
{
    cfg_test_forget();
    fake_reset();
    fake_put_u32("delay_ms", 900);
    fake_fail_open(0x1101);
    CHECK(cfg_init() == 0x1101);
    /* Defaults, nothing read from the unopened store. */
    CHECK(cfg_get_output_delay_ms() == CFG_DEFAULT_OUTPUT_DELAY_MS);
    char name[CFG_PLAYER_NAME_MAX];
    cfg_get_player_name(name);
    CHECK_STR(name, "aptx-bridge-3456");
    CHECK(cfg_set_output_delay_ms(100) == 0x1101);
    CHECK(cfg_get_output_delay_ms() == CFG_DEFAULT_OUTPUT_DELAY_MS);

    /* Setters before cfg_init() refuse. */
    cfg_test_forget();
    fake_reset();
    CHECK(cfg_set_volume(3) == ESP_ERR_INVALID_STATE);
}

static void test_speaker(void)
{
    boot_clean();
    const uint8_t a1[6] = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01 };
    uint8_t a[6];
    char n[CFG_SPEAKER_NAME_MAX];

    /* Address only, then a name for information: both kept. */
    CHECK(cfg_set_speaker_addr(a1) == ESP_OK);
    CHECK(cfg_set_speaker_name("Old Speaker") == ESP_OK);
    CHECK(cfg_get_speaker_addr(a) && memcmp(a, a1, 6) == 0);

    /* Choosing a speaker by name drops the old address. */
    CHECK(cfg_set_speaker(NULL, "New Speaker") == ESP_OK);
    CHECK(!cfg_get_speaker_addr(a));
    cfg_get_speaker_name(n);
    CHECK_STR(n, "New Speaker");
    CHECK(!fake_has("spk_addr"));

    /* The connection manager stores the address it found; name kept. */
    CHECK(cfg_set_speaker_addr(a1) == ESP_OK);
    cfg_get_speaker_name(n);
    CHECK_STR(n, "New Speaker");

    /* Clear both. */
    CHECK(cfg_set_speaker(NULL, NULL) == ESP_OK);
    CHECK(!cfg_get_speaker_addr(a));
    cfg_get_speaker_name(n);
    CHECK_STR(n, "");
    CHECK(!fake_has("spk_addr") && !fake_has("spk_name"));

    /* A 248-byte name round-trips through storage. */
    char longn[CFG_SPEAKER_NAME_MAX];
    memset(longn, 'q', CFG_SPEAKER_NAME_MAX - 1);
    longn[CFG_SPEAKER_NAME_MAX - 1] = '\0';
    CHECK(cfg_set_speaker_name(longn) == ESP_OK);
    reboot();
    cfg_get_speaker_name(n);
    CHECK_STR(n, longn);
}

static void test_factory_reset(void)
{
    boot_clean();
    CHECK(cfg_set_wifi("Net", "12345678") == ESP_OK);
    CHECK(cfg_set_player_name("P") == ESP_OK);
    CHECK(cfg_set_volume(1) == ESP_OK);
    memset(s_events, 0, sizeof(s_events));
    CHECK(cfg_on_change(count_cb, &s_events) == ESP_OK);
    CHECK(cfg_factory_reset() == ESP_OK);
    CHECK(s_events[CFG_KEY_ALL] == 1);
    CHECK(!cfg_get_wifi(NULL, NULL));
    CHECK(cfg_get_volume() == CFG_DEFAULT_VOLUME);
    char name[CFG_PLAYER_NAME_MAX];
    cfg_get_player_name(name);
    CHECK_STR(name, "aptx-bridge-3456");
    CHECK(!fake_has("wifi_ssid") && !fake_has("name") && !fake_has("volume"));
    reboot();
    CHECK(!cfg_get_wifi(NULL, NULL));
    CHECK(cfg_get_volume() == CFG_DEFAULT_VOLUME);
}

/* ------------------------------------------------------------------------ */

/* Transport, Sendspin buffer and unpaired access: validation, the text
 * interface, persistence, notification. */
static void test_sendspin_settings(void)
{
    boot_clean();
    memset(s_events, 0, sizeof(s_events));
    CHECK(cfg_on_change(count_cb, &s_events) == ESP_OK);

    CHECK(cfg_set_transport(CFG_TRANSPORT_PCM) == ESP_OK);
    CHECK(cfg_set_transport(CFG_TRANSPORT_PCM) == ESP_OK); /* unchanged: no event */
    CHECK(cfg_set_transport((cfg_transport_t)3) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_sendspin_buf_kb(64) == ESP_OK);
    CHECK(cfg_set_sendspin_buf_kb(15) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_sendspin_buf_kb(4097) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_sendspin_guest(true) == ESP_OK);
    CHECK(s_events[CFG_KEY_TRANSPORT] == 1);
    CHECK(s_events[CFG_KEY_SENDSPIN_BUF] == 1);
    CHECK(s_events[CFG_KEY_SENDSPIN_GUEST] == 1);

    char msg[128];
    CHECK(cfg_set_by_key("transport", "flac", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "transport=flac");
    CHECK(cfg_set_by_key("transport", "mp3", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK_STR(msg, "transport must be auto, flac or pcm");
    CHECK(cfg_set_by_key("sendspin_buf", "0", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "sendspin_buf=0");
    CHECK(cfg_set_by_key("sendspin_buf", "8", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_by_key("sendspin_buf", "2048", msg, sizeof(msg)) == ESP_OK);
    CHECK(cfg_set_by_key("sendspin_guest", "off", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "sendspin_guest=off");
    CHECK(cfg_set_by_key("sendspin_guest", "maybe", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_by_key("sendspin_guest", "on", msg, sizeof(msg)) == ESP_OK);

    reboot();
    CHECK(cfg_get_transport() == CFG_TRANSPORT_FLAC);
    CHECK(cfg_get_sendspin_buf_kb() == 2048);
    CHECK(cfg_get_sendspin_guest());

    /* Out-of-range stored values fall back to the defaults. */
    fake_put_u32("transport", 3);
    fake_put_u32("ss_buf_kb", 5);
    fake_put_u32("ss_guest", 2);
    reboot();
    CHECK(cfg_get_transport() == CFG_TRANSPORT_AUTO);
    CHECK(cfg_get_sendspin_buf_kb() == 0);
    CHECK(!cfg_get_sendspin_guest());

    /* A factory reset turns unpaired access off again. */
    CHECK(cfg_set_sendspin_guest(true) == ESP_OK);
    CHECK(cfg_factory_reset() == ESP_OK);
    CHECK(!cfg_get_sendspin_guest());
}

static void test_bt_link_settings(void)
{
    boot_clean();
    memset(s_events, 0, sizeof(s_events));
    CHECK(cfg_on_change(count_cb, &s_events) == ESP_OK);

    CHECK(cfg_set_bt_afh_auto(true) == ESP_OK); /* default: no write, no event */
    CHECK(cfg_set_bt_master(true) == ESP_OK);
    CHECK(fake_write_count() == 0);
    CHECK(s_events[CFG_KEY_BT_AFH] == 0);
    CHECK(s_events[CFG_KEY_BT_ROLE] == 0);

    char msg[128];
    CHECK(cfg_set_by_key("bt_afh", "off", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "bt_afh=off");
    CHECK(cfg_set_by_key("bt_afh", "on", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK_STR(msg, "bt_afh must be auto or off");
    CHECK(cfg_set_by_key("bt_role", "ANY", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "bt_role=any");
    CHECK(cfg_set_by_key("bt_role", "slave", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK_STR(msg, "bt_role must be master or any");
    CHECK(s_events[CFG_KEY_BT_AFH] == 1);
    CHECK(s_events[CFG_KEY_BT_ROLE] == 1);

    reboot();
    CHECK(!cfg_get_bt_afh_auto());
    CHECK(!cfg_get_bt_master());

    /* Out-of-range stored values fall back to the defaults. */
    fake_put_u32("bt_afh", 7);
    fake_put_u32("bt_master", 2);
    reboot();
    CHECK(cfg_get_bt_afh_auto());
    CHECK(cfg_get_bt_master());

    CHECK(cfg_set_bt_master(false) == ESP_OK);
    CHECK(cfg_set_bt_afh_auto(false) == ESP_OK);
    CHECK(cfg_factory_reset() == ESP_OK);
    CHECK(cfg_get_bt_afh_auto());
    CHECK(cfg_get_bt_master());
}

/* Without PSRAM the PCM ring lives in internal RAM: a smaller default. */
static void test_ring_default_board(void)
{
    cfg_test_forget();
    fake_reset();
    fake_set_psram(false);
    CHECK(cfg_init() == ESP_OK);
    CHECK(cfg_get_ring_ms() == CFG_DEFAULT_RING_MS_NO_PSRAM);
    /* A stored value wins on either board. */
    CHECK(cfg_set_ring_ms(300) == ESP_OK);
    reboot();
    CHECK(cfg_get_ring_ms() == 300);
    /* A factory reset restores the default of the board it runs on. */
    CHECK(cfg_factory_reset() == ESP_OK);
    CHECK(cfg_get_ring_ms() == CFG_DEFAULT_RING_MS_NO_PSRAM);

    boot_clean();
    CHECK(cfg_get_ring_ms() == CFG_DEFAULT_RING_MS);
}

/* rate and bits: values, persistence, events, per-board defaults. */
static void test_audio_format(void)
{
    boot_clean();
    memset(s_events, 0, sizeof(s_events));
    CHECK(cfg_on_change(count_cb, &s_events) == ESP_OK);
    CHECK(cfg_set_rate(48000) == ESP_OK); /* default: no write, no event */
    CHECK(cfg_set_bits(24) == ESP_OK);
    CHECK(fake_write_count() == 0);
    CHECK(s_events[CFG_KEY_RATE] == 0);

    char msg[128];
    CHECK(cfg_set_by_key("rate", "44100", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "rate=44100");
    CHECK(cfg_set_by_key("rate", "32000", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK_STR(msg, "rate must be 44100 or 48000");
    CHECK(cfg_set_by_key("rate", "44101", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_by_key("bits", "16", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "bits=16");
    CHECK(cfg_set_by_key("bits", "20", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK_STR(msg, "bits must be 16 or 24");
    CHECK(cfg_set_by_key("bits", "32", msg, sizeof(msg)) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_rate(96000) == ESP_ERR_INVALID_ARG);
    CHECK(cfg_set_bits(8) == ESP_ERR_INVALID_ARG);
    CHECK(s_events[CFG_KEY_RATE] == 1);
    CHECK(s_events[CFG_KEY_BITS] == 1);
    CHECK(cfg_get_by_key("rate", msg, sizeof(msg)) == ESP_OK);
    CHECK_STR(msg, "rate=44100");

    reboot();
    CHECK(cfg_get_rate() == 44100);
    CHECK(cfg_get_bits() == 16);

    /* Stored values that are not allowed fall back to the default. */
    fake_put_u32("rate_hz", 46000);
    fake_put_u32("bits", 20);
    reboot();
    CHECK(cfg_get_rate() == 48000);
    CHECK(cfg_get_bits() == 24);

    CHECK(cfg_set_rate(44100) == ESP_OK);
    CHECK(cfg_factory_reset() == ESP_OK);
    CHECK(cfg_get_rate() == 48000);

    /* Without PSRAM: 44.1 kHz / 16 bits; a stored value still wins. */
    cfg_test_forget();
    fake_reset();
    fake_set_psram(false);
    CHECK(cfg_init() == ESP_OK);
    CHECK(cfg_get_rate() == CFG_DEFAULT_RATE_NO_PSRAM);
    CHECK(cfg_get_bits() == CFG_DEFAULT_BITS_NO_PSRAM);
    CHECK(CFG_DEFAULT_RATE_NO_PSRAM == 44100 && CFG_DEFAULT_BITS_NO_PSRAM == 16);
    CHECK(cfg_set_rate(48000) == ESP_OK);
    CHECK(cfg_set_bits(24) == ESP_OK);
    reboot();
    CHECK(cfg_get_rate() == 48000);
    CHECK(cfg_get_bits() == 24);
    CHECK(cfg_factory_reset() == ESP_OK);
    CHECK(cfg_get_rate() == 44100);
    CHECK(cfg_get_bits() == 16);
    boot_clean();
}

typedef struct {
    const char *name;
    void (*fn)(void);
} test_t;

static const test_t s_tests[] = {
    { "bdaddr", test_bdaddr },
    { "codec", test_codec },
    { "transport_values", test_transport_values },
    { "uint", test_uint },
    { "wifi_values", test_wifi_values },
    { "names", test_names },
    { "hostname", test_hostname },
    { "quote", test_quote },
    { "defaults", test_defaults },
    { "persist", test_persist },
    { "invalid_stored", test_invalid_stored },
    { "set_by_key", test_set_by_key },
    { "secrets", test_secrets },
    { "notify", test_notify },
    { "unchanged_no_write", test_unchanged_no_write },
    { "write_failure", test_write_failure },
    { "open_failure", test_open_failure },
    { "speaker", test_speaker },
    { "factory_reset", test_factory_reset },
    { "sendspin_settings", test_sendspin_settings },
    { "bt_link_settings", test_bt_link_settings },
    { "ring_default_board", test_ring_default_board },
    { "audio_format", test_audio_format },
};

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <test>\n", argv[0]);
        return 2;
    }
    /* Fixed MAC for every test (test_defaults uses its own). */
    const uint8_t mac[6] = { 0x24, 0x0a, 0xc4, 0x12, 0x34, 0x56 };
    fake_set_mac(mac);
    for (size_t i = 0; i < sizeof(s_tests) / sizeof(s_tests[0]); ++i) {
        if (strcmp(argv[1], s_tests[i].name) == 0) {
            s_tests[i].fn();
            if (s_failures) {
                fprintf(stderr, "%s: %d check(s) failed\n", argv[1], s_failures);
                return 1;
            }
            printf("%s: ok\n", argv[1]);
            return 0;
        }
    }
    fprintf(stderr, "unknown test %s\n", argv[1]);
    return 2;
}
