/*
 * speaker_ctl: RFCOMM client for the speaker's vendor control channel and
 * the "spk" console command. See include/speaker_ctl.h; the frame format is
 * in spk_proto.c and docs/SPEAKER_PROTOCOL.md.
 *
 * Threads: the SPP and SDP callbacks run in the Bluedroid BTC task. They
 * only copy what arrives into the state below (under s_lock), cut frames
 * out of the received stream, log each frame, and set event bits. The
 * console task runs the queries: it starts SPP/SDP once, looks up the
 * control channel, opens the link, sends the requests and waits for the
 * replies. The idle timer (esp_timer task) only asks the stack to close the
 * link.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sdp_api.h"
#include "esp_spp_api.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "bt_source.h"
#include "cfg_console.h"
#include "speaker_ctl.h"
#include "spk_proto.h"

static const char *TAG = "spk";

/* Control service of the Motion+ (model A3116): the vendor's base UUID with
 * the model number in its last field. Listed in network (big-endian) order,
 * which is how Bluedroid's SDP compares 128-bit UUIDs. */
static const uint8_t k_ctrl_uuid_be[16] = {
    0x0c, 0xf1, 0x2d, 0x31, 0xfa, 0xc3, 0x45, 0x53,
    0xbd, 0x80, 0xd6, 0x83, 0x2e, 0x7b, 0x31, 0x16,
};

#define LOG_FRAMES        8
#define LOG_FRAME_MAX     256
#define SDP_TIMEOUT_MS    10000
#define OPEN_TIMEOUT_MS   10000
#define REPLY_TIMEOUT_MS  3000
#define INIT_TIMEOUT_MS   3000

#define EVT_SPP_INIT   BIT0
#define EVT_SDP_INIT   BIT1
#define EVT_SDP_DONE   BIT2
#define EVT_SPP_DISC   BIT3
#define EVT_OPEN       BIT4
#define EVT_CLOSE      BIT5
#define EVT_FRAME      BIT6

typedef struct {
    uint32_t seq;            /* 1, 2, ...: order of arrival */
    int64_t t_us;
    uint16_t cmd;
    uint16_t frame_len;      /* whole frame */
    uint16_t stored;         /* octets kept in data (frames longer than LOG_FRAME_MAX are cut) */
    uint8_t status;          /* spk_parse_t */
    bool trailer_is_sum;
    uint8_t data[LOG_FRAME_MAX];
} logged_frame_t;

typedef struct {
    spk_rx_t rx;
    uint8_t frame[SPK_FRAME_MAX];
    logged_frame_t log[LOG_FRAMES];
    uint32_t seq;                   /* sequence number of the last logged frame */
    char hex[LOG_FRAME_MAX * 3 + 1];/* BTC task: log line of one frame */
    char out[LOG_FRAME_MAX * 3 + 1];/* console task: printing */
    bt_source_stats_t st;
    logged_frame_t snap;            /* console task: copy of one logged frame */
} spk_state_t;

static spk_state_t *s;
static SemaphoreHandle_t s_lock;
static EventGroupHandle_t s_evt;
static esp_timer_handle_t s_idle_timer;

/* Under s_lock unless noted. */
static bool s_stack_up;           /* console task only */
static bool s_open;
static uint32_t s_handle;
static uint8_t s_open_scn;
static spk_csum_t s_csum = SPK_CSUM_NONE;
static uint32_t s_opens;

/* Results of the lookups, written by the callbacks before their event bit. */
static int s_sdp_scn;
static char s_sdp_name[33];
static int s_sdp_records;
static int s_sdp_status;
static uint8_t s_disc_num;
static uint8_t s_disc_scn[ESP_SPP_MAX_SCN];
static char s_disc_name[ESP_SPP_MAX_SCN][24];
static int s_disc_status;
static int s_open_status;

/* --- Callbacks (BTC task) ------------------------------------------------------------------ */

static void log_frame_locked(const spk_frame_t *f, spk_parse_t r)
{
    logged_frame_t *e = &s->log[s->seq % LOG_FRAMES];
    e->seq = ++s->seq;
    e->t_us = esp_timer_get_time();
    e->cmd = f->cmd;
    e->frame_len = (uint16_t)f->frame_len;
    e->stored = (uint16_t)(f->frame_len < LOG_FRAME_MAX ? f->frame_len : LOG_FRAME_MAX);
    e->status = (uint8_t)r;
    e->trailer_is_sum = f->trailer_is_sum;
    memcpy(e->data, s->frame, e->stored);
    spk_hex(e->data, e->stored, s->hex, sizeof(s->hex));
    ESP_LOGI(TAG, "rx cmd=%04x len=%u%s%s: %s", f->cmd, (unsigned)f->frame_len,
             r == SPK_PARSE_BAD_CSUM ? " BAD-SUM" : "", e->stored < f->frame_len ? " (cut)" : "", s->hex);
}

static void on_data(const uint8_t *data, size_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    spk_rx_push(&s->rx, data, len);
    bool any = false;
    for (;;) {
        spk_frame_t f;
        spk_parse_t r = spk_rx_next(&s->rx, s_csum, &f, s->frame, sizeof(s->frame));
        if (r == SPK_PARSE_NEED_MORE) {
            break;
        }
        log_frame_locked(&f, r);
        any = true;
    }
    xSemaphoreGive(s_lock);
    if (any) {
        xEventGroupSetBits(s_evt, EVT_FRAME);
    }
}

static void spp_cb(esp_spp_cb_event_t event, esp_spp_cb_param_t *p)
{
    switch (event) {
    case ESP_SPP_INIT_EVT:
        if (p->init.status == ESP_SPP_SUCCESS) {
            xEventGroupSetBits(s_evt, EVT_SPP_INIT);
        } else {
            ESP_LOGE(TAG, "SPP init failed: %d", p->init.status);
        }
        break;
    case ESP_SPP_DISCOVERY_COMP_EVT:
        s_disc_status = p->disc_comp.status;
        s_disc_num = 0;
        if (p->disc_comp.status == ESP_SPP_SUCCESS) {
            uint8_t n = p->disc_comp.scn_num < ESP_SPP_MAX_SCN ? p->disc_comp.scn_num : ESP_SPP_MAX_SCN;
            for (uint8_t i = 0; i < n; i++) {
                s_disc_scn[i] = p->disc_comp.scn[i];
                const char *nm = p->disc_comp.service_name[i];
                snprintf(s_disc_name[i], sizeof(s_disc_name[i]), "%s", nm ? nm : "");
            }
            s_disc_num = n;
        }
        xEventGroupSetBits(s_evt, EVT_SPP_DISC);
        break;
    case ESP_SPP_CL_INIT_EVT:
        if (p->cl_init.status != ESP_SPP_SUCCESS) {
            s_open_status = p->cl_init.status;
            xEventGroupSetBits(s_evt, EVT_CLOSE);
        }
        break;
    case ESP_SPP_OPEN_EVT:
        s_open_status = p->open.status;
        if (p->open.status == ESP_SPP_SUCCESS) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_open = true;
            s_handle = p->open.handle;
            s_opens++;
            spk_rx_reset(&s->rx);
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "control channel open (handle %" PRIu32 ")", p->open.handle);
            xEventGroupSetBits(s_evt, EVT_OPEN);
        } else {
            xEventGroupSetBits(s_evt, EVT_CLOSE);
        }
        break;
    case ESP_SPP_CLOSE_EVT:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool was_open = s_open && p->close.handle == s_handle;
        if (was_open) {
            s_open = false;
        }
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "control channel closed (%s, port status 0x%" PRIx32 ")",
                 p->close.async ? "by the speaker or link loss" : "by us", p->close.port_status);
        if (s_idle_timer) {
            esp_timer_stop(s_idle_timer);
        }
        xEventGroupSetBits(s_evt, EVT_CLOSE);
        break;
    case ESP_SPP_DATA_IND_EVT:
        if (p->data_ind.status == ESP_SPP_SUCCESS && p->data_ind.len > 0) {
            on_data(p->data_ind.data, p->data_ind.len);
        }
        break;
    default:
        break;
    }
}

static void sdp_cb(esp_sdp_cb_event_t event, esp_sdp_cb_param_t *p)
{
    switch (event) {
    case ESP_SDP_INIT_EVT:
        if (p->init.status == ESP_SDP_SUCCESS) {
            xEventGroupSetBits(s_evt, EVT_SDP_INIT);
        } else {
            ESP_LOGE(TAG, "SDP init failed: %d", p->init.status);
        }
        break;
    case ESP_SDP_SEARCH_COMP_EVT:
        s_sdp_status = p->search.status;
        s_sdp_records = p->search.record_count;
        s_sdp_scn = -1;
        s_sdp_name[0] = '\0';
        for (int i = 0; i < p->search.record_count; i++) {
            const esp_bluetooth_sdp_hdr_overlay_t *h = &p->search.records[i].hdr;
            if (h->rfcomm_channel_number > 0) {
                s_sdp_scn = h->rfcomm_channel_number;
                size_t n = h->service_name ? h->service_name_length : 0;
                if (n >= sizeof(s_sdp_name)) {
                    n = sizeof(s_sdp_name) - 1;
                }
                /* The name is not terminated and may end in padding: keep
                 * printable characters up to the first other one. */
                size_t k = 0;
                while (k < n && h->service_name[k] >= 0x20 && h->service_name[k] < 0x7F) {
                    s_sdp_name[k] = h->service_name[k];
                    k++;
                }
                s_sdp_name[k] = '\0';
                break;
            }
        }
        xEventGroupSetBits(s_evt, EVT_SDP_DONE);
        break;
    default:
        break;
    }
}

static void idle_timer_cb(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool open = s_open;
    uint32_t h = s_handle;
    xSemaphoreGive(s_lock);
    if (open) {
        ESP_LOGI(TAG, "idle for %d s: closing the control channel", CONFIG_SPEAKER_CTL_IDLE_S);
        esp_spp_disconnect(h);
    }
}

/* --- Query (console task) ------------------------------------------------------------------ */

static bool wait_bits(EventBits_t bits, uint32_t ms, EventBits_t *got)
{
    EventBits_t b = xEventGroupWaitBits(s_evt, bits, pdTRUE, pdFALSE, pdMS_TO_TICKS(ms));
    if (got) {
        *got = b;
    }
    return (b & bits) != 0;
}

static esp_err_t stack_up(void)
{
    if (s_stack_up) {
        return ESP_OK;
    }
    xEventGroupClearBits(s_evt, EVT_SPP_INIT | EVT_SDP_INIT);
    esp_err_t err = esp_spp_register_callback(spp_cb);
    if (err == ESP_OK) {
        /* Callback mode; basic L2CAP mode (what phones use towards the
         * speaker); a small transmit buffer, the requests are a few octets. */
        esp_spp_cfg_t cfg = { .mode = ESP_SPP_MODE_CB, .enable_l2cap_ertm = false, .tx_buffer_size = 256 };
        err = esp_spp_enhanced_init(&cfg);
    }
    if (err == ESP_OK && !wait_bits(EVT_SPP_INIT, INIT_TIMEOUT_MS, NULL)) {
        err = ESP_ERR_TIMEOUT;
    }
    if (err == ESP_OK) {
        err = esp_sdp_register_callback(sdp_cb);
    }
    if (err == ESP_OK) {
        err = esp_sdp_init();
    }
    if (err == ESP_OK && !wait_bits(EVT_SDP_INIT, INIT_TIMEOUT_MS, NULL)) {
        err = ESP_ERR_TIMEOUT;
    }
    if (err == ESP_OK) {
        s_stack_up = true;
    }
    return err;
}

/* SDP search for the control service; the UUID in the given octet order. */
static int sdp_lookup(const uint8_t *addr, bool reversed)
{
    esp_bt_uuid_t u = { .len = ESP_UUID_LEN_128 };
    for (int i = 0; i < 16; i++) {
        u.uuid.uuid128[i] = k_ctrl_uuid_be[reversed ? 15 - i : i];
    }
    xEventGroupClearBits(s_evt, EVT_SDP_DONE);
    esp_err_t err = esp_sdp_search_record((uint8_t *)addr, u);
    if (err != ESP_OK) {
        printf("spk: SDP search not started: %s\n", esp_err_to_name(err));
        return -1;
    }
    if (!wait_bits(EVT_SDP_DONE, SDP_TIMEOUT_MS, NULL)) {
        printf("spk: SDP search timed out\n");
        return -1;
    }
    printf("spk: SDP search (%s order): status %d, %d record(s)%s%s%s\n", reversed ? "reversed" : "network",
           s_sdp_status, s_sdp_records, s_sdp_scn > 0 ? ", service \"" : "", s_sdp_scn > 0 ? s_sdp_name : "",
           s_sdp_scn > 0 ? "\"" : "");
    return s_sdp_scn;
}

/* Diagnostics when the control service is not found: list the channels of
 * Serial Port records, the only other RFCOMM services the stack can list. */
static void spp_list(const uint8_t *addr)
{
    xEventGroupClearBits(s_evt, EVT_SPP_DISC);
    if (esp_spp_start_discovery((uint8_t *)addr) != ESP_OK || !wait_bits(EVT_SPP_DISC, SDP_TIMEOUT_MS, NULL)) {
        printf("spk: serial port discovery failed or timed out\n");
        return;
    }
    printf("spk: serial port discovery: status %d, %u channel(s)\n", s_disc_status, s_disc_num);
    for (uint8_t i = 0; i < s_disc_num; i++) {
        printf("spk:   channel %u \"%s\"\n", s_disc_scn[i], s_disc_name[i]);
    }
}

static esp_err_t open_link(const uint8_t *addr, int scn_override)
{
    /* Looked up at every open, never cached: the speaker does not keep its
     * control service on one RFCOMM channel (it moves between openings), and
     * a stale channel is refused. */
    int scn = scn_override;
    if (scn <= 0) {
        scn = sdp_lookup(addr, false);
        if (scn <= 0) {
            scn = sdp_lookup(addr, true);
        }
        if (scn <= 0) {
            spp_list(addr);
            return ESP_ERR_NOT_FOUND;
        }
    }
    printf("spk: opening RFCOMM channel %d\n", scn);
    xEventGroupClearBits(s_evt, EVT_OPEN | EVT_CLOSE);
    /* Authentication only: the A2DP link is already bonded and encrypted,
     * so this reuses its link key and never starts a new pairing. */
    esp_err_t err = esp_spp_connect(ESP_SPP_SEC_AUTHENTICATE, ESP_SPP_ROLE_MASTER, (uint8_t)scn, (uint8_t *)addr);
    if (err != ESP_OK) {
        return err;
    }
    EventBits_t got;
    if (!wait_bits(EVT_OPEN | EVT_CLOSE, OPEN_TIMEOUT_MS, &got)) {
        return ESP_ERR_TIMEOUT;
    }
    if (!(got & EVT_OPEN)) {
        printf("spk: channel %d refused or closed (status %d)\n", scn, s_open_status);
        return ESP_FAIL;
    }
    s_open_scn = (uint8_t)scn;
    return ESP_OK;
}

/* Index of the newest logged frame with sequence number > after and this
 * command, or -1. Under s_lock. */
static int find_frame_locked(uint32_t after, uint16_t cmd)
{
    int best = -1;
    uint32_t best_seq = 0;
    for (int i = 0; i < LOG_FRAMES; i++) {
        const logged_frame_t *e = &s->log[i];
        if (e->seq > after && e->cmd == cmd && e->seq > best_seq &&
            (e->status == SPK_PARSE_OK || e->status == SPK_PARSE_BAD_CSUM)) {
            best = i;
            best_seq = e->seq;
        }
    }
    return best;
}

/* Sends one read request and waits for the reply with the same command.
 * On success the reply is copied into s->snap. */
static esp_err_t request(uint16_t cmd, spk_csum_t csum)
{
    static uint8_t tx[16];
    size_t n = spk_build_read_request(cmd, csum, tx, sizeof(tx));
    if (n == 0) {
        return ESP_ERR_INVALID_ARG;   /* not a read request: never sent */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool open = s_open;
    uint32_t h = s_handle;
    uint32_t start = s->seq;
    xSemaphoreGive(s_lock);
    if (!open) {
        return ESP_ERR_INVALID_STATE;
    }
    spk_hex(tx, n, s->out, sizeof(s->out));
    printf("spk: tx %s\n", s->out);
    xEventGroupClearBits(s_evt, EVT_FRAME);
    esp_err_t err = esp_spp_write(h, (int)n, tx);
    if (err != ESP_OK) {
        return err;
    }
    int64_t deadline = esp_timer_get_time() + (int64_t)REPLY_TIMEOUT_MS * 1000;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int i = find_frame_locked(start, cmd);
        if (i >= 0) {
            s->snap = s->log[i];
        }
        bool still_open = s_open;
        xSemaphoreGive(s_lock);
        if (i >= 0) {
            return ESP_OK;
        }
        if (!still_open) {
            return ESP_ERR_INVALID_STATE;
        }
        int64_t left_ms = (deadline - esp_timer_get_time()) / 1000;
        if (left_ms <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        wait_bits(EVT_FRAME | EVT_CLOSE, (uint32_t)left_ms, NULL);
    }
}

static const uint8_t *snap_payload(size_t *len, spk_csum_t csum)
{
    size_t hdr = SPK_HDR_LEN, tail = (csum == SPK_CSUM_SUM8) ? 1 : 0;
    if (s->snap.stored < hdr + tail) {
        *len = 0;
        return NULL;
    }
    *len = s->snap.stored - hdr - tail;
    return &s->snap.data[hdr];
}

static void print_device_info(spk_csum_t csum)
{
    size_t plen;
    const uint8_t *pl = snap_payload(&plen, csum);
    spk_device_info_t di;
    if (!spk_decode_device_info(pl, plen, &di)) {
        printf("spk: device info: payload of %u octets is shorter than the known layout (%u)\n",
               (unsigned)plen, (unsigned)SPK_DEVINFO_MIN_LEN);
        return;
    }
    printf("spk: battery=%u/5 (about %u %%) volume=%u/16 firmware=%s serial=%s\n", di.battery_raw,
           di.battery_raw * 20u, di.volume_raw, di.firmware, di.serial);
    printf("spk: unknown octets [0]=%02x [3]=%02x [4]=%02x\n", di.unknown0, di.unknown3, di.unknown4);
    const char *pn = spk_eq_preset_name(di.eq_preset);
    printf("spk: eq preset=%u (%s)\n", di.eq_preset, pn ? pn : "unknown");
    int pos = 0;
    char line[160];
    pos += snprintf(line + pos, sizeof(line) - pos, "spk: eq custom curve:");
    for (unsigned i = 0; i < SPK_EQ_BANDS; i++) {
        int db;
        unsigned hz = spk_eq_band_hz(i);
        if (spk_eq_band_db(di.eq_band_raw[i], &db)) {
            pos += snprintf(line + pos, sizeof(line) - pos, " %u%s:%+d", hz >= 1000 ? hz / 1000 : hz,
                            hz >= 1000 ? "k" : "", db);
        } else {
            pos += snprintf(line + pos, sizeof(line) - pos, " %u%s:raw%02x", hz >= 1000 ? hz / 1000 : hz,
                            hz >= 1000 ? "k" : "", di.eq_band_raw[i]);
        }
    }
    printf("%s dB\n", line);
    if (di.extra_len) {
        spk_hex(pl + SPK_DEVINFO_MIN_LEN, di.extra_len, s->out, sizeof(s->out));
        printf("spk: %u octets after the known layout: %s\n", (unsigned)di.extra_len, s->out);
    }
}

static void print_snap(const char *what)
{
    spk_hex(s->snap.data, s->snap.stored, s->out, sizeof(s->out));
    printf("spk: %s frame (%u octets%s%s): %s\n", what, s->snap.frame_len,
           s->snap.trailer_is_sum ? ", last octet is the sum of the others" : "",
           s->snap.status == SPK_PARSE_BAD_CSUM ? ", BAD SUM" : "", s->out);
}

static void cmd_info(int scn_override, spk_csum_t csum)
{
    bt_source_get_stats(&s->st, false);
    if (!s->st.peer_valid ||
        (s->st.state != BT_SOURCE_STATE_CONNECTED && s->st.state != BT_SOURCE_STATE_STREAMING)) {
        cfg_console_reply(false, "spk: speaker not connected (state %s)", bt_source_state_name(s->st.state));
        return;
    }
    esp_err_t err = stack_up();
    if (err != ESP_OK) {
        cfg_console_reply(false, "spk: SPP/SDP start: %s", esp_err_to_name(err));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool open = s_open;
    bool csum_changed = s_csum != csum;
    s_csum = csum;
    if (csum_changed) {
        spk_rx_reset(&s->rx);
    }
    xSemaphoreGive(s_lock);
    if (open && scn_override > 0 && scn_override != s_open_scn) {
        cfg_console_reply(false, "spk: link open on channel %u; 'spk close' first", s_open_scn);
        return;
    }
    if (!open) {
        err = open_link(s->st.peer_addr, scn_override);
        if (err != ESP_OK) {
            cfg_console_reply(false, "spk: control channel not opened: %s", esp_err_to_name(err));
            return;
        }
    }
    esp_timer_stop(s_idle_timer);

    bool have_info = false, have_ext = false;
    err = request(SPK_CMD_DEVICE_INFO, csum);
    if (err == ESP_OK) {
        have_info = true;
        print_snap("device info");
        print_device_info(csum);
    } else {
        printf("spk: device info: %s\n", esp_err_to_name(err));
    }
    esp_err_t err2 = request(SPK_CMD_EXTENDED_INFO, csum);
    if (err2 == ESP_OK) {
        have_ext = true;
        print_snap("extended info");
        size_t plen;
        const uint8_t *pl = snap_payload(&plen, csum);
        spk_hex(pl, plen, s->out, sizeof(s->out));
        printf("spk: extended info payload (%u octets, layout unknown): %s\n", (unsigned)plen, s->out);
    } else {
        printf("spk: extended info: %s\n", esp_err_to_name(err2));
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool still_open = s_open;
    uint32_t frames = s->seq, skipped = s->rx.skipped;
    xSemaphoreGive(s_lock);
    if (still_open) {
        esp_timer_start_once(s_idle_timer, (uint64_t)CONFIG_SPEAKER_CTL_IDLE_S * 1000000ULL);
    }
    if (have_info || have_ext) {
        cfg_console_reply(true, "spk info: channel %u, device info %s, extended info %s, frames %" PRIu32
                          ", skipped octets %" PRIu32 "%s", s_open_scn, have_info ? "ok" : esp_err_to_name(err),
                          have_ext ? "ok" : esp_err_to_name(err2), frames, skipped,
                          still_open ? "" : ", link closed");
    } else {
        cfg_console_reply(false, "spk info: no reply (device info %s, extended info %s); 'spk raw' shows what "
                          "arrived", esp_err_to_name(err), esp_err_to_name(err2));
    }
}

static void cmd_raw(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t last = s->seq;
    xSemaphoreGive(s_lock);
    uint32_t first = last > LOG_FRAMES ? last - LOG_FRAMES + 1 : 1;
    int64_t now = esp_timer_get_time();
    unsigned shown = 0;
    for (uint32_t q = first; q <= last && last > 0; q++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s->snap = s->log[(q - 1) % LOG_FRAMES];
        xSemaphoreGive(s_lock);
        if (s->snap.seq != q) {
            continue;   /* overwritten meanwhile */
        }
        spk_hex(s->snap.data, s->snap.stored, s->out, sizeof(s->out));
        printf("spk: #%" PRIu32 " %.1f s ago cmd=%04x len=%u%s%s%s: %s\n", q,
               (double)(now - s->snap.t_us) / 1e6, s->snap.cmd, s->snap.frame_len,
               s->snap.trailer_is_sum ? " sum-trailer" : "",
               s->snap.status == SPK_PARSE_BAD_CSUM ? " BAD-SUM" : "",
               s->snap.stored < s->snap.frame_len ? " (cut)" : "", s->out);
        shown++;
    }
    cfg_console_reply(true, "spk raw: %u frame(s) shown, %" PRIu32 " received since boot", shown, last);
}

static void cmd_close(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool open = s_open;
    uint32_t h = s_handle;
    xSemaphoreGive(s_lock);
    if (!open) {
        cfg_console_reply(true, "spk: control channel not open");
        return;
    }
    esp_timer_stop(s_idle_timer);
    xEventGroupClearBits(s_evt, EVT_CLOSE);
    esp_err_t err = esp_spp_disconnect(h);
    if (err == ESP_OK && !wait_bits(EVT_CLOSE, OPEN_TIMEOUT_MS, NULL)) {
        err = ESP_ERR_TIMEOUT;
    }
    if (err == ESP_OK) {
        cfg_console_reply(true, "spk: control channel closed");
    } else {
        cfg_console_reply(false, "spk close: %s", esp_err_to_name(err));
    }
}

static int cmd_spk(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "";
    if (strcmp(sub, "info") == 0) {
        int scn = -1;
        spk_csum_t csum = SPK_CSUM_NONE;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "sum") == 0) {
                csum = SPK_CSUM_SUM8;
            } else if (strcmp(argv[i], "ch") == 0 && i + 1 < argc) {
                char *end;
                long v = strtol(argv[++i], &end, 10);
                if (*end != '\0' || v < 1 || v > 30) {
                    cfg_console_reply(false, "usage: spk info [ch 1..30] [sum]");
                    return 0;
                }
                scn = (int)v;
            } else {
                cfg_console_reply(false, "usage: spk info [ch 1..30] [sum]");
                return 0;
            }
        }
        cmd_info(scn, csum);
    } else if (strcmp(sub, "raw") == 0 && argc == 2) {
        cmd_raw();
    } else if (strcmp(sub, "close") == 0 && argc == 2) {
        cmd_close();
    } else {
        cfg_console_reply(false, "usage: spk info [ch N] [sum] | spk raw | spk close");
    }
    return 0;
}

static void spk_status(char *buf, size_t len, void *ctx)
{
    (void)ctx;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool open = s_open;
    uint32_t frames = s->seq, opens = s_opens;
    xSemaphoreGive(s_lock);
    snprintf(buf, len, "spk=%s spk_opens=%" PRIu32 " spk_frames=%" PRIu32, open ? "open" : "closed", opens, frames);
}

static const esp_console_cmd_t s_cmd = {
    .command = "spk",
    .help = "Speaker control channel, read-only: info [ch N] [sum] reads the settings; raw shows the last "
            "frames; close drops the channel",
    .hint = "info [ch N] [sum] | raw | close",
    .func = cmd_spk,
};

esp_err_t speaker_ctl_init(void)
{
    if (s != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s == NULL) {
        s = calloc(1, sizeof(*s));
    }
    s_lock = xSemaphoreCreateMutex();
    s_evt = xEventGroupCreate();
    if (s == NULL || s_lock == NULL || s_evt == NULL) {
        return ESP_ERR_NO_MEM;
    }
    spk_rx_reset(&s->rx);
    const esp_timer_create_args_t ta = { .callback = idle_timer_cb, .name = "spk_idle" };
    esp_err_t err = esp_timer_create(&ta, &s_idle_timer);
    if (err == ESP_OK) {
        err = cfg_console_register(&s_cmd);
    }
    if (err == ESP_OK) {
        err = cfg_status_register(spk_status, NULL);
    }
    return err;
}
