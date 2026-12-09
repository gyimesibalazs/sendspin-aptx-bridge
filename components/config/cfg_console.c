/* Serial console; see include/cfg_console.h. */

#include "cfg_console.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cfg_settings.h"

static const char *TAG = "cfg_console";

#define REPLY_MAX       512
#define STATUS_LINE_MAX 1536
#define PROVIDER_MAX    320

typedef struct {
    cfg_status_fn_t fn;
    void *ctx;
} provider_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_started;
static esp_console_cmd_t s_pending[CFG_CONSOLE_MAX_PENDING_CMDS];
static int s_pending_n;
static provider_t s_providers[CFG_STATUS_MAX_PROVIDERS];
static int s_providers_n;

/* ------------------------------------------------------------------------ */

void cfg_console_reply(bool ok, const char *fmt, ...)
{
    char line[REPLY_MAX];
    size_t n = (size_t)snprintf(line, sizeof(line), "%s", ok ? "OK " : "ERR ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    /* One call per line, so log output from other tasks cannot split it. */
    printf("%s\n", line);
    fflush(stdout);
}

/* Joins argv[from..argc-1] with single spaces. */
static void join_args(int argc, char **argv, int from, char *out, size_t outlen)
{
    size_t n = 0;
    out[0] = '\0';
    for (int i = from; i < argc && n + 1 < outlen; ++i) {
        n += (size_t)snprintf(out + n, outlen - n, "%s%s", i > from ? " " : "", argv[i]);
    }
}

/* Answers a set attempt: "OK key=value" or "ERR reason". */
static int set_and_reply(const char *key, const char *value, const char *note)
{
    char msg[REPLY_MAX - 16];
    esp_err_t err = cfg_set_by_key(key, value, msg, sizeof(msg));
    if (err == ESP_OK) {
        cfg_console_reply(true, "%s%s", msg, note ? note : "");
    } else {
        cfg_console_reply(false, "%s", msg);
    }
    return 0;
}

static int show_key(const char *key)
{
    char buf[REPLY_MAX - 8];
    if (cfg_get_by_key(key, buf, sizeof(buf)) != ESP_OK) {
        cfg_console_reply(false, "unknown key '%s' (keys: hostname %s)", key, cfg_key_list());
    } else {
        cfg_console_reply(true, "%s", buf);
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Commands */

static void core_status(char *buf, size_t len, void *ctx)
{
    char name[CFG_PLAYER_NAME_MAX];
    char q[2 * CFG_PLAYER_NAME_MAX + 3];
    cfg_get_player_name(name);
    snprintf(buf, len, "name=%s codec=%s rate=%lu bits=%lu delay=%lu uptime=%llus heap=%u heap_min=%u psram=%u",
             cfg_quote(name, q, sizeof(q)), cfg_codec_name(cfg_get_codec()), (unsigned long)cfg_get_rate(),
             (unsigned long)cfg_get_bits(), (unsigned long)cfg_get_output_delay_ms(),
             (unsigned long long)(esp_timer_get_time() / 1000000),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static int cmd_status(int argc, char **argv)
{
    provider_t list[CFG_STATUS_MAX_PROVIDERS];
    int n;
    taskENTER_CRITICAL(&s_mux);
    n = s_providers_n;
    memcpy(list, s_providers, sizeof(list));
    taskEXIT_CRITICAL(&s_mux);

    char *line = malloc(STATUS_LINE_MAX);
    char *part = malloc(PROVIDER_MAX);
    if (line == NULL || part == NULL) {
        free(line);
        free(part);
        cfg_console_reply(false, "out of memory");
        return 0;
    }
    size_t used = (size_t)snprintf(line, STATUS_LINE_MAX, "OK");
    core_status(part, PROVIDER_MAX, NULL);
    used += (size_t)snprintf(line + used, STATUS_LINE_MAX - used, " %s", part);
    for (int i = 0; i < n && used + 1 < STATUS_LINE_MAX; ++i) {
        part[0] = '\0';
        list[i].fn(part, PROVIDER_MAX, list[i].ctx);
        if (part[0]) {
            used += (size_t)snprintf(line + used, STATUS_LINE_MAX - used, " %s", part);
        }
    }
    printf("%s\n", line);
    fflush(stdout);
    free(line);
    free(part);
    return 0;
}

static int cmd_get(int argc, char **argv)
{
    if (argc > 2) {
        cfg_console_reply(false, "usage: get [key]");
        return 0;
    }
    if (argc == 2) {
        return show_key(argv[1]);
    }
    char *buf = malloc(STATUS_LINE_MAX);
    if (buf == NULL) {
        cfg_console_reply(false, "out of memory");
        return 0;
    }
    cfg_format_all(buf, STATUS_LINE_MAX);
    printf("OK %s\n", buf);
    fflush(stdout);
    free(buf);
    return 0;
}

static int cmd_set(int argc, char **argv)
{
    /* A value is required; "" (an empty quoted argument) clears. */
    if (argc < 3) {
        cfg_console_reply(false, "usage: set <key> <value>, \"\" clears (keys: %s)", cfg_key_list());
        return 0;
    }
    char value[CFG_SPEAKER_NAME_MAX];
    join_args(argc, argv, 2, value, sizeof(value));
    return set_and_reply(argv[1], value, NULL);
}

static int cmd_wifi(int argc, char **argv)
{
    if (argc == 1) {
        char a[128], b[32];
        cfg_get_by_key("wifi_ssid", a, sizeof(a));
        cfg_get_by_key("wifi_password", b, sizeof(b));
        cfg_console_reply(true, "%s %s", a, b);
        return 0;
    }
    if (argc > 3) {
        cfg_console_reply(false, "usage: wifi <ssid> [password]; quote values with spaces: wifi \"My Net\" \"my pass\"");
        return 0;
    }
    const char *ssid = argv[1];
    const char *pass = argc == 3 ? argv[2] : "";
    if (!cfg_ssid_valid(ssid)) {
        cfg_console_reply(false, "SSID must be 1..32 bytes without control characters");
        return 0;
    }
    if (!cfg_password_valid(pass)) {
        cfg_console_reply(false, "password must be empty, 8..63 printable ASCII characters or 64 hex digits");
        return 0;
    }
    esp_err_t err = cfg_set_wifi(ssid, pass);
    if (err != ESP_OK) {
        cfg_console_reply(false, "storage error: %s", esp_err_to_name(err));
        return 0;
    }
    char a[128], b[32];
    cfg_get_by_key("wifi_ssid", a, sizeof(a));
    cfg_get_by_key("wifi_password", b, sizeof(b));
    cfg_console_reply(true, "%s %s (connecting)", a, b);
    return 0;
}

static int cmd_speaker(int argc, char **argv)
{
    char a[64], n[2 * CFG_SPEAKER_NAME_MAX + 32];
    if (argc == 1) {
        cfg_get_by_key("speaker_addr", a, sizeof(a));
        cfg_get_by_key("speaker_name", n, sizeof(n));
        cfg_console_reply(true, "%s %s", a, n);
        return 0;
    }
    char arg[CFG_SPEAKER_NAME_MAX];
    join_args(argc, argv, 1, arg, sizeof(arg));
    uint8_t addr[6];
    esp_err_t err;
    if (argc == 2 && strcmp(arg, "clear") == 0) {
        err = cfg_set_speaker(NULL, NULL);
    } else if (argc == 2 && cfg_bdaddr_parse(arg, addr)) {
        /* An address keeps the stored name (informative only once an
         * address is known). */
        err = cfg_set_speaker_addr(addr);
    } else if (cfg_speaker_name_valid(arg)) {
        /* A name replaces the target: drop the old speaker's address so the
         * connection manager searches for the name. */
        err = cfg_set_speaker(NULL, arg);
    } else {
        err = ESP_ERR_INVALID_ARG;
    }
    if (err == ESP_ERR_INVALID_ARG) {
        cfg_console_reply(false, "usage: speaker <aa:bb:cc:dd:ee:ff>|<name>|clear (name at most 248 bytes)");
        return 0;
    }
    if (err != ESP_OK) {
        cfg_console_reply(false, "storage error: %s", esp_err_to_name(err));
        return 0;
    }
    cfg_get_by_key("speaker_addr", a, sizeof(a));
    cfg_get_by_key("speaker_name", n, sizeof(n));
    cfg_console_reply(true, "%s %s", a, n);
    return 0;
}

static int cmd_codec(int argc, char **argv)
{
    if (argc == 1) {
        return show_key("codec");
    }
    if (argc != 2) {
        cfg_console_reply(false, "usage: codec auto|aptxhd|aptx|sbc");
        return 0;
    }
    return set_and_reply("codec", argv[1], NULL);
}

static int cmd_delay(int argc, char **argv)
{
    if (argc == 1) {
        return show_key("delay");
    }
    if (argc != 2) {
        cfg_console_reply(false, "usage: delay <0..5000 ms>");
        return 0;
    }
    return set_and_reply("delay", argv[1], NULL);
}

static int cmd_rate(int argc, char **argv)
{
    if (argc == 1) {
        return show_key("rate");
    }
    if (argc != 2) {
        cfg_console_reply(false, "usage: rate 44100|48000");
        return 0;
    }
    return set_and_reply("rate", argv[1], " (Sendspin client restarts, speaker link reconnects)");
}

static int cmd_bits(int argc, char **argv)
{
    if (argc == 1) {
        return show_key("bits");
    }
    if (argc != 2) {
        cfg_console_reply(false, "usage: bits 16|24");
        return 0;
    }
    return set_and_reply("bits", argv[1], " (Sendspin client restarts)");
}

static int cmd_transport(int argc, char **argv)
{
    if (argc == 1) {
        return show_key("transport");
    }
    if (argc != 2) {
        cfg_console_reply(false, "usage: transport auto|flac|pcm");
        return 0;
    }
    /* The Sendspin client offers its formats when a server connects, so the
     * player restarts its client to apply the change (see sendspin_player.h). */
    return set_and_reply("transport", argv[1], " (Sendspin client restarts)");
}

static int cmd_name(int argc, char **argv)
{
    if (argc == 1) {
        char a[2 * CFG_PLAYER_NAME_MAX + 16], h[48];
        cfg_get_by_key("name", a, sizeof(a));
        cfg_get_by_key("hostname", h, sizeof(h));
        cfg_console_reply(true, "%s %s", a, h);
        return 0;
    }
    char value[CFG_PLAYER_NAME_MAX + 64];
    join_args(argc, argv, 1, value, sizeof(value));
    char msg[REPLY_MAX - 16];
    if (cfg_set_by_key("name", value, msg, sizeof(msg)) != ESP_OK) {
        cfg_console_reply(false, "%s", msg);
        return 0;
    }
    char h[48];
    cfg_get_by_key("hostname", h, sizeof(h));
    cfg_console_reply(true, "%s %s", msg, h);
    return 0;
}

static void reboot_soon(void)
{
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static int cmd_factory_reset(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "confirm") != 0) {
        cfg_console_reply(false, "erases all bridge settings (Wi-Fi, name, speaker, codec, delay, volume, "
                          "Sendspin options; not the Sendspin pairings); "
                          "type: factory-reset confirm");
        return 0;
    }
    esp_err_t err = cfg_factory_reset();
    if (err != ESP_OK) {
        cfg_console_reply(false, "storage error: %s", esp_err_to_name(err));
        return 0;
    }
    cfg_console_reply(true, "settings erased, rebooting");
    reboot_soon();
    return 0;
}

static int cmd_reboot(int argc, char **argv)
{
    cfg_console_reply(true, "rebooting");
    reboot_soon();
    return 0;
}

static const esp_console_cmd_t s_builtin[] = {
    { .command = "status", .help = "One-line status of every component", .func = cmd_status },
    { .command = "get", .help = "Show one setting or all (password masked)", .hint = "[key]", .func = cmd_get },
    { .command = "set", .help = "Set a setting; \"\" clears it or restores the default. "
                                "Keys: wifi_ssid wifi_password name speaker_addr speaker_name codec delay ring volume "
                                "transport sendspin_buf sendspin_guest bt_afh bt_role rate bits",
      .hint = "<key> <value>", .func = cmd_set },
    { .command = "wifi", .help = "Show, or store Wi-Fi credentials and reconnect (quote values with spaces)",
      .hint = "[<ssid> [password]]", .func = cmd_wifi },
    { .command = "speaker", .help = "Show or set the target speaker: Bluetooth address, name to search for, or clear",
      .hint = "[<addr>|<name>|clear]", .func = cmd_speaker },
    { .command = "codec", .help = "Show or set the codec preference (auto: aptX HD, then aptX, then SBC)",
      .hint = "[auto|aptxhd|aptx|sbc]", .func = cmd_codec },
    { .command = "delay", .help = "Show or set the output delay in ms (0..5000)", .hint = "[ms]", .func = cmd_delay },
    { .command = "transport", .help = "Show or set the audio formats offered to Sendspin: FLAC and PCM, FLAC only, "
                                      "PCM only",
      .hint = "[auto|flac|pcm]", .func = cmd_transport },
    { .command = "rate", .help = "Show or set the sampling rate of the whole chain (Sendspin, pipe, Bluetooth)",
      .hint = "[44100|48000]", .func = cmd_rate },
    { .command = "bits", .help = "Show or set the sample width taken from Sendspin (24 reaches aptX HD only)",
      .hint = "[16|24]", .func = cmd_bits },
    { .command = "name", .help = "Show or set the player name (also the host name); \"\" restores the default",
      .hint = "[<player name>]", .func = cmd_name },
    { .command = "factory-reset", .help = "Erase the bridge settings and reboot", .hint = "confirm",
      .func = cmd_factory_reset },
    { .command = "reboot", .help = "Restart the device", .func = cmd_reboot },
};

/* ------------------------------------------------------------------------ */

esp_err_t cfg_console_register(const esp_console_cmd_t *cmd)
{
    if (cmd == NULL || cmd->command == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_mux);
    bool started = s_started;
    esp_err_t err = ESP_OK;
    if (!started) {
        if (s_pending_n < CFG_CONSOLE_MAX_PENDING_CMDS) {
            s_pending[s_pending_n++] = *cmd;
        } else {
            err = ESP_ERR_NO_MEM;
        }
    }
    taskEXIT_CRITICAL(&s_mux);
    if (started) {
        err = esp_console_cmd_register(cmd);
    }
    return err;
}

esp_err_t cfg_status_register(cfg_status_fn_t fn, void *ctx)
{
    if (fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    taskENTER_CRITICAL(&s_mux);
    if (s_providers_n < CFG_STATUS_MAX_PROVIDERS) {
        s_providers[s_providers_n].fn = fn;
        s_providers[s_providers_n].ctx = ctx;
        s_providers_n++;
        err = ESP_OK;
    }
    taskEXIT_CRITICAL(&s_mux);
    return err;
}

esp_err_t cfg_console_start(void)
{
    if (s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "bridge>";
    rc.task_stack_size = 6144;
    /* Longest useful line: "speaker" plus a quoted 248-byte name. */
    rc.max_cmdline_length = 512;
    rc.max_history_len = 16;

    esp_console_repl_t *repl = NULL;
    esp_err_t err = esp_console_new_repl_stdio(&rc, &repl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "console REPL: %s", esp_err_to_name(err));
        return err;
    }
    for (size_t i = 0; i < sizeof(s_builtin) / sizeof(s_builtin[0]); ++i) {
        err = esp_console_cmd_register(&s_builtin[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "command '%s': %s", s_builtin[i].command, esp_err_to_name(err));
            return err;
        }
    }

    /* Hand over queued registrations; later ones go straight through. */
    taskENTER_CRITICAL(&s_mux);
    s_started = true;
    int n = s_pending_n;
    s_pending_n = 0;
    taskEXIT_CRITICAL(&s_mux);
    for (int i = 0; i < n; ++i) {
        err = esp_console_cmd_register(&s_pending[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "command '%s': %s", s_pending[i].command, esp_err_to_name(err));
        }
    }

    err = esp_console_start_repl(repl);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "console ready; type 'help' for commands");
    }
    return err;
}
