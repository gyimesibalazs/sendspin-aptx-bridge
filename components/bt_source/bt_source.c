/*
 * bt_source: Bluetooth bring-up, connection manager, stream control, AVRCP.
 *
 * Every Bluedroid callback copies what it needs into a message for the
 * bt_source task; that task alone owns the state below, calls the stack's
 * control functions, opens and closes encoders (they allocate) and starts and
 * stops the stream task. Callbacks therefore never block the stack's task.
 *
 * Connection manager:
 *   - target known by address (set by the application, or remembered from
 *     an earlier inquiry): page it; on failure wait with back-off
 *     (BACKOFF_MIN_MS doubling to BACKOFF_MAX_MS) and page again, forever;
 *   - no address: inquiry, matching the reported name against the target
 *     name (case-insensitive substring); after the first successful
 *     connection the address is remembered;
 *   - a connection the speaker opens is taken if it is the target (or, while
 *     searching by name, a bonded device); others are dropped;
 *   - connectable always (so the speaker can reconnect to us), discoverable
 *     only during an explicit pairing window.
 *
 * Codec preference and stream endpoints: the stack takes the lowest matching
 * SEID when we initiate, so the codecs the preference allows are registered
 * best first (aptX HD, aptX) and every remaining SEID carries SBC:
 *   auto, aptxhd   aptX HD, aptX, SBC
 *   aptx           aptX, SBC, SBC
 *   sbc            SBC, SBC, SBC
 * A codec the preference excludes is not registered at all, so a speaker
 * that opens the connection itself cannot pick it either. Every endpoint
 * offers the pipe's sampling rate only (44.1 or 48 kHz): the pipeline does
 * not resample, so a configuration at another rate would play at the wrong
 * speed. A pipe at a new rate therefore needs new endpoints, which the stack
 * only takes without a link: the link is dropped and connected again. Every SEID is
 * registered explicitly: the stack pre-fills unregistered ones with its
 * default SBC endpoint, which offers configurations our encoder does not
 * implement.
 * Endpoints can only be registered while no link exists; a change on a live
 * link goes through esp_a2d_source_set_pref_mcc() with the stream suspended,
 * and the endpoints follow at the next disconnect. A codec whose endpoint was
 * missing when the link was opened is reached by reconnecting instead.
 */

#include <ctype.h>
#include <inttypes.h>
#include <string.h>

#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_coexist.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bt_source_priv.h"

static const char *TAG = "bt_source";

#define TASK_STACK          4096
#define TASK_PRIO           8
#define TASK_CORE           0
#define QUEUE_LEN           24
#define TICK_MS             100

#define BACKOFF_MIN_MS      2000
#define BACKOFF_MAX_MS      30000
#define INQUIRY_LEN         10        /* x 1.28 s */
#define INQUIRY_PAUSE_MS    5000
#define MEDIA_START_DELAY_MS 300
#define MEDIA_TIMEOUT_MS    5000
#define START_FAILS_RECONNECT 8
#define RSSI_PERIOD_MS      5000
#define AUTH_FAILS_UNBOND   3
#define PAGING_TIMEOUT_MS   45000     /* no connection result at all: start over */
#define STALL_MS            3000      /* stream running, nothing accepted by the stack */
#define BOOT_PAGE_DELAY_MS  4000      /* give a speaker that lost us a chance to reconnect first */
#define INCOMING_GRACE_MS   10000     /* the speaker's own connection is coming up: do not page */

/* AVRCP transaction labels */
#define TL_GET_CAPS         0
#define TL_RN_VOLUME        1
#define TL_SET_VOLUME       2

typedef enum {
    M_IDLE = 0,       /* nothing to connect to */
    M_WAIT,           /* waiting until next_try_us */
    M_INQUIRY,
    M_PAGING,         /* connect issued or incoming connection in progress */
    M_CONNECTED,
    M_DISCONNECTING,
} mstate_t;

typedef enum {
    MEDIA_IDLE = 0,
    MEDIA_STARTING,
    MEDIA_STARTED,
    MEDIA_STOPPING,
} media_t;

typedef enum {
    MSG_A2D = 0,
    MSG_AVRC_CT,
    MSG_AVRC_TG,
    MSG_DISC_RES,
    MSG_DISC_STATE,
    MSG_AUTH,
    MSG_SNK_CAPS,
    MSG_SET_TARGET,
    MSG_SCAN,
    MSG_PAIRING,
    MSG_DISCONNECT,
    MSG_STREAM,
    MSG_CODEC_PREF,
    MSG_ACL,
    MSG_LINK_CFG,
    MSG_LINK_INFO,
    MSG_PIPE,
} msg_type_t;

/* The AVRCP controller events bt_source handles, reduced to the fields it
 * reads. The stack's own parameter union is sized for its largest event
 * (metadata and player-application responses), several hundred bytes, and
 * every slot of the task queue would pay for it in internal RAM. */
typedef struct {
    esp_avrc_conn_hdl_t conn_hdl;
    bool connected;            /* CONNECTION_STATE */
    uint32_t feat_mask;        /* REMOTE_FEATURES */
    uint16_t tg_feat_flag;
    esp_avrc_rn_evt_cap_mask_t evt_set; /* GET_RN_CAPABILITIES_RSP */
    uint8_t event_id;          /* CHANGE_NOTIFY */
    uint8_t volume;            /* CHANGE_NOTIFY (volume), SET_ABSOLUTE_VOLUME_RSP */
} avrc_ct_msg_t;

typedef struct {
    msg_type_t type;
    int event;
    union {
        esp_a2d_cb_param_t a2d;
        avrc_ct_msg_t ct;
        esp_avrc_tg_cb_param_t tg;
        struct {
            uint8_t bda[6];
            char name[BT_SOURCE_NAME_MAX];
            int8_t rssi;
            uint32_t cod;
        } disc;
        struct {
            uint8_t bda[6];
            int stat;
        } auth;
        struct {
            uint8_t bda[6];
            bool up;
        } acl;
        struct {
            bool has_aptx;
            bool has_aptx_hd;
            bool has_sbc;
        } caps;
        struct {
            uint8_t addr[6];
            bool has_addr;
            char name[BT_SOURCE_NAME_MAX];
        } target;
        uint32_t u32;
        bool b;
        audio_pipe_t *pipe;
    };
} msg_t;

static struct {
    QueueHandle_t q;
    TaskHandle_t task;
    portMUX_TYPE lock;            /* fields read by API functions from other tasks */
    bt_source_event_cb_t event_cb;
    void *event_ctx;

    char device_name[BT_SOURCE_NAME_MAX];
    char target_name[BT_SOURCE_NAME_MAX];
    uint8_t target_addr[6];
    bool target_addr_valid;
    uint8_t mem_addr[6];          /* remembered from an inquiry (own NVS entry) */
    bool mem_valid;
    char mem_name[BT_SOURCE_NAME_MAX];
    uint8_t found_addr[6];        /* inquiry hit being connected */
    bool found_valid;
    char found_name[BT_SOURCE_NAME_MAX];

    mstate_t m;
    media_t media;
    bool a2d_ready;               /* profile up */
    bool seps_dirty;              /* endpoints do not match the preference yet */
    int seps_pending;             /* registrations in flight */
    bt_source_codec_pref_t pref;
    uint32_t rate;                /* sampling rate of the pipe; the endpoints offer it */
    unsigned pipe_bits;           /* sample width of the pipe */
    SemaphoreHandle_t pipe_done;  /* bt_source_set_pipe() waits on it */
    const esp_a2d_mcc_t *seps[ESP_A2D_MAX_SEPS]; /* capability last registered per SEID */

    int64_t next_try_us;
    int64_t paging_since_us;
    int64_t page_not_before_us;
    uint32_t stall_pkts;          /* packets_sent at the last check */
    int64_t stall_since_us;       /* last time packets_sent moved */   /* paging deferred until then (see start_attempt) */
    uint32_t backoff_ms;
    bool fast_retry;              /* reconnect right away (our own disconnect for a codec change) */

    uint8_t peer[6];
    bool peer_valid;
    esp_a2d_conn_hdl_t conn;
    uint16_t mtu;
    bool peer_has_aptx;
    bool peer_has_aptx_hd;

    esp_a2d_mcc_t cfg_mcc;
    bool cfg_valid;
    esp_a2d_mcc_t enc_mcc;
    const codec_ops_t *ops;
    codec_enc_t *enc;
    codec_plan_t plan;
    uint16_t payload_max;
    uint8_t sbc_bitpool;

    bool want_stream;
    int64_t next_start_us;
    int64_t media_deadline_us;
    int start_failures;
    bool switch_pending;          /* codec switch waits for the stream to be suspended */
    esp_a2d_mcc_t switch_mcc;
    bool reconfig_pending;        /* set_pref_mcc in flight */

    esp_avrc_conn_hdl_t avrc_hdl;
    bool abs_vol;

    int64_t next_rssi_us;
    int8_t rssi;
    bool rssi_valid;
    int64_t discoverable_until_us;
    int auth_fails;
    uint8_t auth_fail_addr[6];
    uint8_t seen[16][6];          /* devices already logged in this inquiry */
    unsigned seen_n;

    bt_source_state_t reported;
    uint32_t connects, disconnects, connect_attempts;
} m = {
    .lock = portMUX_INITIALIZER_UNLOCKED,
};

/* --- helpers ---------------------------------------------------------------- */

#define BDA_FMT "%02x:%02x:%02x:%02x:%02x:%02x"
#define BDA_ARG(a) (a)[0], (a)[1], (a)[2], (a)[3], (a)[4], (a)[5]

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void post(const msg_t *msg)
{
    if (m.q == NULL || xQueueSend(m.q, msg, pdMS_TO_TICKS(50)) != pdTRUE) {
        ESP_LOGE(TAG, "event queue full, message %d/%d lost", msg->type, msg->event);
    }
}

static void emit(const bt_source_event_t *evt)
{
    if (m.event_cb != NULL) {
        m.event_cb(evt, m.event_ctx);
    }
}

static bool name_matches(const char *name, const char *pattern)
{
    if (pattern == NULL || pattern[0] == '\0' || name == NULL) {
        return false;
    }
    size_t nl = strlen(name), pl = strlen(pattern);
    for (size_t i = 0; i + pl <= nl; i++) {
        size_t j = 0;
        while (j < pl && tolower((unsigned char)name[i + j]) == tolower((unsigned char)pattern[j])) {
            j++;
        }
        if (j == pl) {
            return true;
        }
    }
    return false;
}

static bool current_target(uint8_t out[6])
{
    if (m.target_addr_valid) {
        memcpy(out, m.target_addr, 6);
        return true;
    }
    if (m.mem_valid) {
        memcpy(out, m.mem_addr, 6);
        return true;
    }
    return false;
}

static bool is_bonded(const uint8_t addr[6])
{
    int n = esp_bt_gap_get_bond_device_num();
    if (n <= 0) {
        return false;
    }
    if (n > 8) {
        n = 8;
    }
    esp_bd_addr_t list[8];
    if (esp_bt_gap_get_bond_device_list(&n, list) != ESP_OK) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (memcmp(list[i], addr, 6) == 0) {
            return true;
        }
    }
    return false;
}

static void log_bonded(void)
{
    int n = esp_bt_gap_get_bond_device_num();
    esp_bd_addr_t list[8];
    if (n > 8) {
        n = 8;
    }
    if (n <= 0 || esp_bt_gap_get_bond_device_list(&n, list) != ESP_OK) {
        ESP_LOGI(TAG, "no paired devices stored");
        return;
    }
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "paired device %d: " BDA_FMT, i, BDA_ARG(list[i]));
    }
}

static void mcc_hex(const esp_a2d_mcc_t *mcc, char *out, size_t cap)
{
    const uint8_t *b = (const uint8_t *)mcc;
    size_t len = 1 + ESP_A2D_CIE_LEN_SBC;
    if (mcc->type == ESP_A2D_MCT_NON_A2DP) {
        uint8_t vl = mcc->cie.vendor_info.value_len;
        if (vl > ESP_A2D_CIE_VENDOR_VALUE_LEN_MAX) {
            vl = ESP_A2D_CIE_VENDOR_VALUE_LEN_MAX;
        }
        len = 1 + 7 + vl;
    } else if (mcc->type == ESP_A2D_MCT_M24) {
        len = 1 + ESP_A2D_CIE_LEN_M24;
    } else if (mcc->type == ESP_A2D_MCT_ATRAC) {
        len = 1 + ESP_A2D_CIE_LEN_ATRAC;
    }
    size_t o = 0;
    out[0] = '\0';
    for (size_t i = 0; i < len && o + 4 < cap; i++) {
        o += (size_t)snprintf(out + o, cap - o, "%s%02X", i ? " " : "", b[i]);
    }
}

static bt_source_codec_t codec_of_ops(const codec_ops_t *ops)
{
    if (ops == NULL) {
        return BT_SOURCE_CODEC_NONE;
    }
    if (ops == &codec_aptx_ops) {
        return BT_SOURCE_CODEC_APTX;
    }
#if CODEC_APTX_HD_ENABLED
    if (ops == &codec_aptx_hd_ops) {
        return BT_SOURCE_CODEC_APTX_HD;
    }
#endif
    if (ops == &codec_sbc_ops) {
        return BT_SOURCE_CODEC_SBC;
    }
    return BT_SOURCE_CODEC_NONE;
}

static bt_source_codec_t codec_of(const esp_a2d_mcc_t *mcc)
{
    return codec_of_ops(codec_for_mcc(mcc));
}

/*
 * The vendor codecs a preference allows, best first; SBC is always the last
 * resort and not listed. Returns the count.
 */
static unsigned pref_ranking(bt_source_codec_pref_t pref, const codec_ops_t *out[2])
{
    unsigned n = 0;
    switch (pref) {
    case BT_SOURCE_CODEC_PREF_AUTO:
    case BT_SOURCE_CODEC_PREF_APTX_HD:
#if CODEC_APTX_HD_ENABLED
        out[n++] = &codec_aptx_hd_ops;
#endif
        out[n++] = &codec_aptx_ops;
        break;
    case BT_SOURCE_CODEC_PREF_APTX:
        out[n++] = &codec_aptx_ops;
        break;
    case BT_SOURCE_CODEC_PREF_SBC:
        break;
    }
    return n;
}

static bool peer_has(const codec_ops_t *ops)
{
#if CODEC_APTX_HD_ENABLED
    if (ops == &codec_aptx_hd_ops) {
        return m.peer_has_aptx_hd;
    }
#endif
    return ops == &codec_aptx_ops && m.peer_has_aptx;
}

/* The single-valued SBC configuration we ask for when switching a live link to SBC. */
static void sbc_pref_mcc(esp_a2d_mcc_t *mcc)
{
    memset(mcc, 0, sizeof(*mcc));
    mcc->type = ESP_A2D_MCT_SBC;
    mcc->cie.sbc_info.samp_freq = m.rate == CODEC_RATE_48K ? ESP_A2D_SBC_CIE_SF_48K : ESP_A2D_SBC_CIE_SF_44K;
    mcc->cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
    mcc->cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_16;
    mcc->cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
    mcc->cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
    mcc->cie.sbc_info.min_bitpool = codec_sbc_ops.local_caps->cie.sbc_info.min_bitpool;
    mcc->cie.sbc_info.max_bitpool = codec_sbc_ops.local_caps->cie.sbc_info.max_bitpool;
}

/* --- state reporting ---------------------------------------------------------- */

static bt_source_state_t compute_state(void)
{
    switch (m.m) {
    case M_IDLE:
        return BT_SOURCE_STATE_IDLE;
    case M_INQUIRY:
        return BT_SOURCE_STATE_SCANNING;
    case M_WAIT: {
        uint8_t a[6];
        return current_target(a) ? BT_SOURCE_STATE_CONNECTING : BT_SOURCE_STATE_SCANNING;
    }
    case M_PAGING:
        return BT_SOURCE_STATE_CONNECTING;
    case M_CONNECTED:
    case M_DISCONNECTING:
        return (m.media == MEDIA_STARTED && bt_stream_running()) ? BT_SOURCE_STATE_STREAMING
                                                                 : BT_SOURCE_STATE_CONNECTED;
    }
    return BT_SOURCE_STATE_IDLE;
}

static void update_state(void)
{
    bt_source_state_t st = compute_state();
    if (st == m.reported) {
        return;
    }
    portENTER_CRITICAL(&m.lock);
    m.reported = st;
    portEXIT_CRITICAL(&m.lock);
    ESP_LOGI(TAG, "state: %s", bt_source_state_name(st));
    bt_source_event_t evt = { .id = BT_SOURCE_EVT_STATE, .state = st };
    emit(&evt);
}

/* --- encoder ---------------------------------------------------------------------- */

/*
 * Tell the Wi-Fi/Bluetooth coexistence scheduler whether A2DP audio is
 * flowing. With the hint the radio arbitration favours the audio link while
 * Wi-Fi is active, which shortens the stalls that Wi-Fi activity causes on
 * the link; without it the scheduler treats the link as ordinary traffic.
 *
 * While streaming, a coexistence preference can also be applied
 * (bt_source_set_coex_pref(); default balanced, the ESP-IDF default). It
 * shifts air time between the Wi-Fi link and the audio link; neither
 * direction removes the congestion an active Wi-Fi link causes on the audio
 * link, so it is a diagnostic setting. Outside streaming the preference is
 * balanced.
 */
static volatile esp_coex_prefer_t s_coex_streaming_pref = ESP_COEX_PREFER_BALANCE;
static volatile bool s_coex_streaming;

static void coex_hint(bool streaming)
{
    s_coex_streaming = streaming;
    if (streaming) {
        esp_coex_status_bit_clear(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_PAUSED);
        esp_coex_status_bit_set(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_STREAMING);
        esp_coex_preference_set(s_coex_streaming_pref);
    } else {
        esp_coex_status_bit_clear(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_STREAMING);
        esp_coex_status_bit_set(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_PAUSED);
        esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
    }
}

void bt_source_set_coex_pref(bt_source_coex_pref_t pref)
{
    s_coex_streaming_pref = pref == BT_SOURCE_COEX_WIFI      ? ESP_COEX_PREFER_WIFI
                          : pref == BT_SOURCE_COEX_BALANCE   ? ESP_COEX_PREFER_BALANCE
                                                             : ESP_COEX_PREFER_BT;
    if (s_coex_streaming) {
        esp_coex_preference_set(s_coex_streaming_pref);
    }
}

bt_source_coex_pref_t bt_source_coex_pref(void)
{
    esp_coex_prefer_t p = s_coex_streaming_pref;
    return p == ESP_COEX_PREFER_WIFI ? BT_SOURCE_COEX_WIFI
         : p == ESP_COEX_PREFER_BALANCE ? BT_SOURCE_COEX_BALANCE : BT_SOURCE_COEX_BT;
}

/* Also covers a start the stream task has not picked up yet. */
static void stop_stream_task(void)
{
    bt_stream_stop();
    coex_hint(false);
}

static void close_encoder(void)
{
    stop_stream_task();
    if (m.enc != NULL) {
        m.ops->close(m.enc);
    }
    portENTER_CRITICAL(&m.lock);
    m.enc = NULL;
    m.ops = NULL;
    m.payload_max = 0;
    m.sbc_bitpool = 0;
    portEXIT_CRITICAL(&m.lock);
}

static void open_encoder(void)
{
    if (!m.cfg_valid || m.mtu == 0) {
        return;
    }
    if (m.enc != NULL && memcmp(&m.enc_mcc, &m.cfg_mcc, sizeof(m.cfg_mcc)) == 0) {
        return;
    }
    close_encoder();

    char hex[64];
    mcc_hex(&m.cfg_mcc, hex, sizeof(hex));
    const codec_ops_t *ops = codec_for_mcc(&m.cfg_mcc);
    if (ops == NULL) {
        ESP_LOGE(TAG, "negotiated configuration has no encoder: %s", hex);
        return;
    }
    uint32_t cfg_rate = codec_cfg_rate(&m.cfg_mcc);
    if (cfg_rate != m.rate) {
        ESP_LOGE(TAG, "negotiated configuration %s is at %u Hz, the audio at %u Hz: not used", hex,
                 (unsigned)cfg_rate, (unsigned)m.rate);
        return;
    }
    codec_enc_t *enc = NULL;
    esp_err_t err = ops->open(&m.cfg_mcc, &enc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s encoder open failed for %s: %s", ops->name, hex, esp_err_to_name(err));
        return;
    }
    uint16_t pmax = codec_payload_max(ops, m.mtu);
    codec_plan_t plan;
    err = ops->packet_plan(enc, pmax, &plan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s packet plan failed for payload limit %u: %s", ops->name, pmax, esp_err_to_name(err));
        ops->close(enc);
        return;
    }

    uint8_t bitpool = 0;
    if (m.cfg_mcc.type == ESP_A2D_MCT_SBC) {
        bitpool = m.cfg_mcc.cie.sbc_info.max_bitpool;
        if (bitpool > codec_sbc_ops.local_caps->cie.sbc_info.max_bitpool) {
            bitpool = codec_sbc_ops.local_caps->cie.sbc_info.max_bitpool;
        }
    }

    portENTER_CRITICAL(&m.lock);
    m.ops = ops;
    m.enc = enc;
    m.plan = plan;
    m.enc_mcc = m.cfg_mcc;
    m.payload_max = pmax;
    m.sbc_bitpool = bitpool;
    portEXIT_CRITICAL(&m.lock);

    char pat[96];
    size_t o = 0;
    pat[0] = '\0';
    for (unsigned i = 0; i < plan.len && o + 8 < sizeof(pat); i++) {
        o += (size_t)snprintf(pat + o, sizeof(pat) - o, "%s%u", i ? "," : "", plan.pattern[i]);
    }
    uint32_t us0 = (uint32_t)(((uint64_t)plan.pattern[0] * 1000000u) / plan.rate_hz);
    ESP_LOGI(TAG, "encoder %s (%s): %" PRIu32 " Hz, %u-bit input, audio_mtu %u, payload limit %u, "
                  "plan frames/packet [%s], max payload %u, max frames %u, %" PRIu32 " us per %u-frame packet",
             ops->name, hex, plan.rate_hz, bt_stream_enc_bits(ops, m.pipe_bits), m.mtu, pmax, pat,
             plan.max_payload, plan.max_frames, us0, plan.pattern[0]);
    if (bitpool) {
        ESP_LOGI(TAG, "SBC bitpool %u (speaker range %u..%u)", bitpool,
                 m.cfg_mcc.cie.sbc_info.min_bitpool, m.cfg_mcc.cie.sbc_info.max_bitpool);
    }

    bt_source_event_t evt = { .id = BT_SOURCE_EVT_CODEC };
    evt.codec.codec = codec_of(&m.cfg_mcc);
    evt.codec.audio_mtu = m.mtu;
    evt.codec.payload_max = pmax;
    evt.codec.frames_per_packet = plan.pattern[0];
    evt.codec.packet_us = us0;
    evt.codec.sbc_bitpool = bitpool;
    evt.codec.rate_hz = plan.rate_hz;
    evt.codec.enc_bits = (uint8_t)bt_stream_enc_bits(ops, m.pipe_bits);
    emit(&evt);
}

/* --- endpoints ---------------------------------------------------------------------- */

/*
 * Endpoint set for a preference: its vendor codecs best first on the lowest
 * SEIDs, SBC on all others. The highest SEID always carries SBC, so A2DP's
 * mandatory SBC endpoint is there whatever the preference.
 */
static void seps_for_pref(bt_source_codec_pref_t pref, const esp_a2d_mcc_t *out[ESP_A2D_MAX_SEPS])
{
    const codec_ops_t *rank[2];
    unsigned n = pref_ranking(pref, rank);
    for (unsigned i = 0; i < ESP_A2D_MAX_SEPS; i++) {
        out[i] = codec_local_caps((i < n && i + 1 < ESP_A2D_MAX_SEPS) ? rank[i] : &codec_sbc_ops, m.rate);
    }
}

static const char *caps_name(const esp_a2d_mcc_t *caps)
{
    return bt_source_codec_name(codec_of(caps));
}

static void register_seps(void)
{
    const esp_a2d_mcc_t *want[ESP_A2D_MAX_SEPS];
    seps_for_pref(m.pref, want);
    /*
     * Highest SEID (SBC) first: the stack refuses a vendor registration that
     * would replace the last SBC endpoint, and an earlier set may have had
     * SBC on a lower SEID only.
     */
    for (int i = ESP_A2D_MAX_SEPS - 1; i >= 0; i--) {
        esp_err_t e = esp_a2d_source_register_stream_endpoint((uint8_t)i, want[i]);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "endpoint registration SEID %d not accepted: %s", i, esp_err_to_name(e));
            m.seps_pending = ESP_A2D_MAX_SEPS - 1 - i;
            m.seps_dirty = true;
            return;
        }
    }
    m.seps_pending = ESP_A2D_MAX_SEPS;
    memcpy(m.seps, want, sizeof(m.seps));
    char txt[64];
    size_t o = 0;
    txt[0] = '\0';
    for (unsigned i = 0; i < ESP_A2D_MAX_SEPS && o + 16 < sizeof(txt); i++) {
        o += (size_t)snprintf(txt + o, sizeof(txt) - o, "%sSEID %u %s", i ? ", " : "", i, caps_name(want[i]));
    }
    ESP_LOGI(TAG, "registering endpoints at %" PRIu32 " Hz: %s", m.rate, txt);
}

/* Whether the registered endpoints are the set of the preference (auto and aptxhd share one). */
static bool seps_match_pref(void)
{
    const esp_a2d_mcc_t *want[ESP_A2D_MAX_SEPS];
    seps_for_pref(m.pref, want);
    return memcmp(want, m.seps, sizeof(want)) == 0;
}

/* Whether caps was among the endpoints registered (those the current link was opened with). */
static bool seps_offer(const esp_a2d_mcc_t *caps)
{
    for (unsigned i = 0; i < ESP_A2D_MAX_SEPS; i++) {
        if (m.seps[i] == caps) {
            return true;
        }
    }
    return false;
}

/* --- connection manager ----------------------------------------------------------------- */

static void schedule_retry(uint32_t delay_ms)
{
    m.m = M_WAIT;
    m.next_try_us = now_us() + (int64_t)delay_ms * 1000;
}

static void retry_with_backoff(void)
{
    uint32_t d = m.fast_retry ? 500 : m.backoff_ms;
    m.fast_retry = false;
    schedule_retry(d);
    ESP_LOGI(TAG, "next connection attempt in %" PRIu32 " ms", d);
    m.backoff_ms = m.backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : m.backoff_ms * 2;
}

static void start_inquiry(void)
{
    m.found_valid = false;
    m.seen_n = 0;
    esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, INQUIRY_LEN, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "inquiry start failed: %s", esp_err_to_name(err));
        schedule_retry(INQUIRY_PAUSE_MS);
        return;
    }
    m.m = M_INQUIRY;
    ESP_LOGI(TAG, "searching for a speaker named like \"%s\"", m.target_name);
}

static void page(const uint8_t addr[6])
{
    esp_bd_addr_t a;
    memcpy(a, addr, 6);
    m.connect_attempts++;
    esp_err_t err = esp_a2d_source_connect(a);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect to " BDA_FMT " failed: %s", BDA_ARG(addr), esp_err_to_name(err));
        retry_with_backoff();
        return;
    }
    memcpy(m.peer, addr, 6);
    m.peer_valid = true;
    m.m = M_PAGING;
    m.paging_since_us = now_us();
    ESP_LOGI(TAG, "connecting to " BDA_FMT, BDA_ARG(addr));
}

static void start_attempt(void)
{
    if (!m.a2d_ready || m.seps_pending > 0) {
        schedule_retry(TICK_MS);
        return;
    }
    if (m.seps_dirty || !seps_match_pref()) {
        register_seps();
        schedule_retry(TICK_MS);
        return;
    }
    uint8_t a[6];
    if (current_target(a)) {
        /*
         * A speaker that was streaming from us pages us itself after our
         * restart or a link loss. If we page it at the same moment, the two
         * connection attempts collide and the controller can be left with a
         * half-open link that blocks every further attempt until it times
         * out. So paging waits while the speaker may be reconnecting.
         */
        int64_t wait = m.page_not_before_us - now_us();
        if (wait > 0) {
            schedule_retry((uint32_t)(wait / 1000) + 1);
            return;
        }
        page(a);
    } else if (m.target_name[0] != '\0') {
        start_inquiry();
    } else {
        m.m = M_IDLE;
    }
}

static bool accept_peer(const uint8_t addr[6])
{
    uint8_t t[6];
    if (current_target(t)) {
        return memcmp(t, addr, 6) == 0;
    }
    if (m.found_valid && memcmp(m.found_addr, addr, 6) == 0) {
        return true;
    }
    return m.discoverable_until_us > now_us() || is_bonded(addr);
}

static void request_media_start(void)
{
    esp_err_t err = esp_a2d_media_ctrl_by_handle(m.conn, ESP_A2D_MEDIA_CTRL_START);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "media start request failed: %s", esp_err_to_name(err));
        m.next_start_us = now_us() + 1000000;
        return;
    }
    m.media = MEDIA_STARTING;
    m.media_deadline_us = now_us() + (int64_t)MEDIA_TIMEOUT_MS * 1000;
    ESP_LOGI(TAG, "media start requested");
}

static void request_media_suspend(void)
{
    stop_stream_task();
    esp_err_t err = esp_a2d_media_ctrl_by_handle(m.conn, ESP_A2D_MEDIA_CTRL_SUSPEND);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "media suspend request failed: %s", esp_err_to_name(err));
    }
    m.media = MEDIA_STOPPING;
    m.media_deadline_us = now_us() + (int64_t)MEDIA_TIMEOUT_MS * 1000;
    ESP_LOGI(TAG, "media suspend requested");
}

static void start_failed(const char *why)
{
    m.media = MEDIA_IDLE;
    m.start_failures++;
    uint32_t d = 1000u * (uint32_t)(m.start_failures < 5 ? m.start_failures : 5);
    m.next_start_us = now_us() + (int64_t)d * 1000;
    ESP_LOGW(TAG, "media start failed (%s), attempt %d, next in %" PRIu32 " ms", why, m.start_failures, d);
    if (m.start_failures >= START_FAILS_RECONNECT) {
        ESP_LOGW(TAG, "stream does not start; reconnecting");
        m.start_failures = 0;
        esp_a2d_source_disconnect_by_handle(m.conn);
        m.m = M_DISCONNECTING;
    }
}

static void do_codec_switch(void)
{
    m.switch_pending = false;
    char hex[64];
    mcc_hex(&m.switch_mcc, hex, sizeof(hex));
    esp_err_t err = esp_a2d_source_set_pref_mcc(m.conn, &m.switch_mcc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_pref_mcc(%s) failed: %s; reconnecting instead", hex, esp_err_to_name(err));
        m.fast_retry = true;
        esp_a2d_source_disconnect_by_handle(m.conn);
        m.m = M_DISCONNECTING;
        return;
    }
    m.reconfig_pending = true;
    ESP_LOGI(TAG, "reconfiguring the link to %s", hex);
}

/*
 * Bring the running link in line with the preference: the best codec of the
 * preference's ranking the speaker has, else SBC.
 */
static void apply_pref_on_link(void)
{
    if (m.m != M_CONNECTED || !m.cfg_valid) {
        return;
    }
    const codec_ops_t *cur = codec_for_mcc(&m.cfg_mcc);
    const codec_ops_t *rank[2];
    unsigned n = pref_ranking(m.pref, rank);
    const codec_ops_t *target = &codec_sbc_ops;
    for (unsigned i = 0; i < n; i++) {
        if (cur == rank[i] || peer_has(rank[i])) {
            target = rank[i];
            break;
        }
        if (!seps_offer(codec_local_caps(rank[i], m.rate))) {
            /*
             * The link was opened without this endpoint, so the stack never
             * looked at the speaker's matching one and cannot configure it:
             * whether the speaker has it is only known after reconnecting
             * with it offered. The endpoints follow the preference at the
             * disconnect, so this happens at most once per change.
             */
            ESP_LOGI(TAG, "%s wanted on a link opened without it; reconnecting", rank[i]->name);
            m.fast_retry = true;
            stop_stream_task();
            esp_a2d_source_disconnect_by_handle(m.conn);
            m.m = M_DISCONNECTING;
            return;
        }
        /* offered, and the speaker does not have it: next in the ranking */
    }
    if (cur == target) {
        return;
    }
    if (target == &codec_sbc_ops) {
        sbc_pref_mcc(&m.switch_mcc);
    } else {
        m.switch_mcc = *codec_local_caps(target, m.rate);
    }
    m.switch_pending = true;
    if (m.media == MEDIA_STARTED || m.media == MEDIA_STARTING) {
        request_media_suspend();
    } else if (m.media == MEDIA_IDLE) {
        do_codec_switch();
    }
}

static void link_down(void)
{
    close_encoder();
    m.media = MEDIA_IDLE;
    m.cfg_valid = false;
    m.mtu = 0;
    m.reconfig_pending = false;
    m.switch_pending = false;
    m.peer_has_aptx = false;
    m.peer_has_aptx_hd = false;
    m.start_failures = 0;
    portENTER_CRITICAL(&m.lock);
    m.conn = ESP_A2D_INVALID_CONN_HDL;
    m.rssi_valid = false;
    portEXIT_CRITICAL(&m.lock);
    bt_link_reset_info();
    if (!seps_match_pref()) {
        m.seps_dirty = true;
    }
}

static void tick(void)
{
    int64_t now = now_us();

    if (m.discoverable_until_us != 0 && now >= m.discoverable_until_us) {
        m.discoverable_until_us = 0;
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
        ESP_LOGI(TAG, "pairing window closed");
    }
    if (!m.a2d_ready) {
        return;
    }

    switch (m.m) {
    case M_IDLE: {
        uint8_t a[6];
        if (current_target(a) || m.target_name[0] != '\0') {
            start_attempt();
        }
        break;
    }
    case M_WAIT:
        if (now >= m.next_try_us) {
            start_attempt();
        }
        break;
    case M_PAGING:
        /* The stack normally reports a failed page as a disconnection; if no
         * result arrives at all the manager would wait forever. */
        if (now - m.paging_since_us > (int64_t)PAGING_TIMEOUT_MS * 1000) {
            ESP_LOGW(TAG, "no connection result; starting over");
            retry_with_backoff();
        }
        break;
    case M_CONNECTED:
        if (m.want_stream && m.media == MEDIA_IDLE && m.enc != NULL && !m.reconfig_pending &&
            !m.switch_pending && now >= m.next_start_us) {
            request_media_start();
        } else if (!m.want_stream && (m.media == MEDIA_STARTED || m.media == MEDIA_STARTING)) {
            request_media_suspend();
        } else if (m.media == MEDIA_STARTING && now > m.media_deadline_us) {
            start_failed("no answer");
        } else if (m.media == MEDIA_STOPPING && now > m.media_deadline_us) {
            ESP_LOGW(TAG, "no answer to the suspend request");
            m.media = MEDIA_IDLE;
            if (m.switch_pending) {
                do_codec_switch();
            }
        }
        if (m.media == MEDIA_STARTED && bt_stream_running()) {
            /*
             * A link that stops taking audio while staying connected keeps
             * the speaker silent until the controller gives up on it, which
             * can take much longer than reconnecting. Every send then fails
             * with a full queue; if none has been accepted for STALL_MS,
             * drop the link and connect again.
             */
            bt_source_stats_t ss;
            bt_stream_get_stats(&ss, false);
            if (ss.packets_sent != m.stall_pkts || m.stall_since_us == 0) {
                m.stall_pkts = ss.packets_sent;
                m.stall_since_us = now;
            } else if (now - m.stall_since_us > (int64_t)STALL_MS * 1000) {
                ESP_LOGW(TAG, "the link takes no audio (%" PRIu32 " sends refused); reconnecting",
                         ss.send_fail_full);
                m.stall_since_us = 0;
                m.fast_retry = true;
                stop_stream_task();
                esp_a2d_source_disconnect_by_handle(m.conn);
                m.m = M_DISCONNECTING;
                break;
            }
        } else {
            m.stall_since_us = 0;
        }
        if (now >= m.next_rssi_us && m.peer_valid) {
            m.next_rssi_us = now + (int64_t)RSSI_PERIOD_MS * 1000;
            esp_bt_gap_read_rssi_delta(m.peer);
            bt_link_poll(m.peer);
        }
        break;
    default:
        break;
    }
    update_state();
}

/* --- A2DP events ------------------------------------------------------------------------ */

static void on_conn_state(const esp_a2d_cb_param_t *p)
{
    const uint8_t *bda = p->conn_stat.remote_bda;

    switch (p->conn_stat.state) {
    case ESP_A2D_CONNECTION_STATE_CONNECTING:
        if (m.m != M_PAGING) {
            ESP_LOGI(TAG, "incoming connection from " BDA_FMT, BDA_ARG(bda));
            if (m.m == M_INQUIRY) {
                esp_bt_gap_cancel_discovery();
            }
            memcpy(m.peer, bda, 6);
            m.peer_valid = true;
            m.m = M_PAGING;
            m.paging_since_us = now_us();
        }
        break;

    case ESP_A2D_CONNECTION_STATE_CONNECTED:
        memcpy(m.peer, bda, 6);
        m.peer_valid = true;
        portENTER_CRITICAL(&m.lock);
        m.conn = p->conn_stat.conn_hdl;
        portEXIT_CRITICAL(&m.lock);
        m.mtu = p->conn_stat.audio_mtu;
        ESP_LOGI(TAG, "connected to " BDA_FMT ", conn %u, audio_mtu %u", BDA_ARG(bda),
                 p->conn_stat.conn_hdl, p->conn_stat.audio_mtu);
        if (!accept_peer(bda)) {
            ESP_LOGW(TAG, "not the target speaker; disconnecting");
            esp_a2d_source_disconnect_by_handle(m.conn);
            m.m = M_DISCONNECTING;
            break;
        }
        m.m = M_CONNECTED;
        m.connects++;
        m.backoff_ms = BACKOFF_MIN_MS;
        m.auth_fails = 0;
        m.media = MEDIA_IDLE;
        m.start_failures = 0;
        m.next_start_us = now_us() + (int64_t)MEDIA_START_DELAY_MS * 1000;
        m.next_rssi_us = now_us() + 1000000;
        if (m.found_valid && memcmp(m.found_addr, bda, 6) == 0 && !m.target_addr_valid) {
            memcpy(m.mem_addr, bda, 6);
            strlcpy(m.mem_name, m.found_name, sizeof(m.mem_name));
            m.mem_valid = true;
            m.found_valid = false;
            bt_nvs_store_peer(bda, m.mem_name);
            ESP_LOGI(TAG, "remembering " BDA_FMT " (\"%s\")", BDA_ARG(bda), m.mem_name);
            bt_source_event_t evt = { .id = BT_SOURCE_EVT_PEER_FOUND };
            memcpy(evt.peer.addr, bda, 6);
            strlcpy(evt.peer.name, m.mem_name, sizeof(evt.peer.name));
            emit(&evt);
        }
        bt_link_on_connected(m.peer);
        open_encoder();
        apply_pref_on_link();
        break;

    case ESP_A2D_CONNECTION_STATE_DISCONNECTING:
        ESP_LOGI(TAG, "disconnecting from " BDA_FMT, BDA_ARG(bda));
        if (m.m == M_CONNECTED) {
            stop_stream_task();
            m.m = M_DISCONNECTING;
        }
        break;

    case ESP_A2D_CONNECTION_STATE_DISCONNECTED: {
        bool was_up = (m.m == M_CONNECTED || m.m == M_DISCONNECTING);
        ESP_LOGI(TAG, "disconnected from " BDA_FMT " (%s)", BDA_ARG(bda),
                 p->conn_stat.disc_rsn == ESP_A2D_DISC_RSN_NORMAL ? "normal" : "link loss");
        if (was_up) {
            m.disconnects++;
        }
        link_down();
        if (m.m == M_INQUIRY) {
            break;  /* an incoming attempt failed while we keep searching */
        }
        retry_with_backoff();
        break;
    }
    }
}

static void on_audio_cfg(const esp_a2d_cb_param_t *p)
{
    char hex[64];
    mcc_hex(&p->audio_cfg.mcc, hex, sizeof(hex));
    ESP_LOGI(TAG, "negotiated configuration: %s (%s)", hex, bt_source_codec_name(codec_of(&p->audio_cfg.mcc)));
    m.cfg_mcc = p->audio_cfg.mcc;
    m.cfg_valid = true;
    if (m.m == M_CONNECTED) {
        /* reconfiguration of a live link */
        stop_stream_task();
        m.media = MEDIA_IDLE;
        open_encoder();
        m.next_start_us = now_us() + (int64_t)MEDIA_START_DELAY_MS * 1000;
    }
}

static void on_media_ack(const esp_a2d_cb_param_t *p)
{
    esp_a2d_media_ctrl_t cmd = p->media_ctrl_stat.cmd;
    esp_a2d_media_ctrl_ack_t st = p->media_ctrl_stat.status;
    ESP_LOGI(TAG, "media ack: cmd %d status %d", cmd, st);
    if (cmd == ESP_A2D_MEDIA_CTRL_START && m.media == MEDIA_STARTING && st != ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
        start_failed(st == ESP_A2D_MEDIA_CTRL_ACK_BUSY ? "busy" : "refused");
    } else if (cmd == ESP_A2D_MEDIA_CTRL_SUSPEND && m.media == MEDIA_STOPPING &&
               st != ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
        ESP_LOGW(TAG, "suspend refused; retrying");
        m.media = MEDIA_STARTED;
        m.media_deadline_us = now_us() + 1000000;
        request_media_suspend();
    }
}

static void on_audio_state(const esp_a2d_cb_param_t *p)
{
    if (p->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
        ESP_LOGI(TAG, "audio stream started");
        m.media = MEDIA_STARTED;
        m.start_failures = 0;
        if (!m.want_stream || m.switch_pending) {
            request_media_suspend();
            return;
        }
        if (m.enc == NULL) {
            ESP_LOGE(TAG, "stream started without an encoder; suspending");
            request_media_suspend();
            return;
        }
        bt_stream_params_t sp = {
            .ops = m.ops,
            .enc = m.enc,
            .plan = m.plan,
            .conn = m.conn,
        };
        bt_stream_start(&sp);
        coex_hint(true);
    } else {
        bool ours = (m.media == MEDIA_STOPPING);
        ESP_LOGI(TAG, "audio stream suspended (%s)", ours ? "by us" : "by the speaker");
        stop_stream_task();
        m.media = MEDIA_IDLE;
        m.next_start_us = now_us() + (ours ? (int64_t)MEDIA_START_DELAY_MS * 1000 : 1000000);
        if (m.switch_pending) {
            do_codec_switch();
        }
    }
}

static void on_a2d(int event, const esp_a2d_cb_param_t *p)
{
    switch (event) {
    case ESP_A2D_PROF_STATE_EVT:
        if (p->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) {
            esp_err_t err = esp_a2d_source_register_vendor_codec_ops(&codec_vendor_ops);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "vendor codec ops not registered: %s", esp_err_to_name(err));
            }
            m.a2d_ready = true;
            m.page_not_before_us = now_us() + (int64_t)BOOT_PAGE_DELAY_MS * 1000;
            m.seps_dirty = true;
            ESP_LOGI(TAG, "A2DP source ready");
            log_bonded();
            start_attempt();
        }
        break;
    case ESP_A2D_SEP_REG_STATE_EVT:
        ESP_LOGI(TAG, "endpoint SEID %u registration: %d", p->a2d_sep_reg_stat.seid, p->a2d_sep_reg_stat.reg_state);
        if (m.seps_pending > 0) {
            m.seps_pending--;
        }
        if (p->a2d_sep_reg_stat.reg_state != ESP_A2D_SEP_REG_SUCCESS) {
            m.seps_dirty = true;
        } else if (m.seps_pending == 0) {
            m.seps_dirty = false;
        }
        break;
    case ESP_A2D_CONNECTION_STATE_EVT:
        on_conn_state(p);
        break;
    case ESP_A2D_AUDIO_CFG_EVT:
        on_audio_cfg(p);
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        on_media_ack(p);
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        on_audio_state(p);
        break;
    case ESP_A2D_SRC_SET_PREF_MCC_EVT:
        ESP_LOGI(TAG, "set_pref_mcc result: %d", p->a2d_set_pref_mcc_stat.set_status);
        m.reconfig_pending = false;
        if (p->a2d_set_pref_mcc_stat.set_status != ESP_BT_STATUS_SUCCESS && m.m == M_CONNECTED) {
            ESP_LOGW(TAG, "the speaker refused the reconfiguration; reconnecting with new endpoints");
            m.fast_retry = true;
            esp_a2d_source_disconnect_by_handle(m.conn);
            m.m = M_DISCONNECTING;
        }
        m.next_start_us = now_us() + (int64_t)MEDIA_START_DELAY_MS * 1000;
        break;
    case ESP_A2D_REPORT_SNK_CODEC_CAPS_EVT: {
        char hex[64];
        mcc_hex(&p->a2d_report_snk_codec_caps_stat.mcc, hex, sizeof(hex));
        ESP_LOGI(TAG, "speaker endpoint chosen, its capability: %s", hex);
        break;
    }
    case ESP_A2D_REPORT_SNK_DELAY_VALUE_EVT:
        ESP_LOGI(TAG, "speaker delay report: %u.%u ms", p->a2d_report_delay_value_stat.delay_value / 10,
                 p->a2d_report_delay_value_stat.delay_value % 10);
        break;
    default:
        ESP_LOGD(TAG, "A2DP event %d", event);
        break;
    }
}

/* --- AVRCP events ----------------------------------------------------------------------- */

static uint8_t vol_to_pct(uint8_t v127)
{
    return (uint8_t)(((unsigned)(v127 > 127 ? 127 : v127) * 100u + 63u) / 127u);
}

static void set_abs_vol(bool on)
{
    portENTER_CRITICAL(&m.lock);
    bool changed = m.abs_vol != on;
    m.abs_vol = on;
    portEXIT_CRITICAL(&m.lock);
    if (changed) {
        bt_source_event_t evt = { .id = BT_SOURCE_EVT_ABS_VOLUME, .abs_volume_supported = on };
        emit(&evt);
    }
}

static void on_avrc_ct(int event, const avrc_ct_msg_t *p)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "AVRCP controller %s", p->connected ? "connected" : "disconnected");
        portENTER_CRITICAL(&m.lock);
        m.avrc_hdl = p->connected ? p->conn_hdl : ESP_AVRC_INVALID_CONN_HDL;
        portEXIT_CRITICAL(&m.lock);
        if (p->connected) {
            esp_avrc_ct_send_get_rn_capabilities_cmd_by_handle(p->conn_hdl, TL_GET_CAPS);
        } else {
            set_abs_vol(false);
        }
        break;
    case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
        ESP_LOGI(TAG, "AVRCP speaker features 0x%" PRIx32 ", target flags 0x%x", p->feat_mask,
                 p->tg_feat_flag);
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT: {
        esp_avrc_rn_evt_cap_mask_t caps = p->evt_set;
        bool vol = esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &caps, ESP_AVRC_RN_VOLUME_CHANGE);
        ESP_LOGI(TAG, "AVRCP speaker notifications 0x%x, absolute volume %s", caps.bits, vol ? "yes" : "no");
        set_abs_vol(vol);
        if (vol) {
            esp_avrc_ct_send_register_notification_cmd_by_handle(p->conn_hdl, TL_RN_VOLUME,
                                                                 ESP_AVRC_RN_VOLUME_CHANGE, 0);
        }
        break;
    }
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        if (p->event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            uint8_t pct = vol_to_pct(p->volume);
            ESP_LOGI(TAG, "speaker volume %u/127 (%u %%)", p->volume, pct);
            bt_source_event_t evt = { .id = BT_SOURCE_EVT_REMOTE_VOLUME, .volume = pct };
            emit(&evt);
            /* a notification is one-shot: register again for the next change */
            esp_avrc_ct_send_register_notification_cmd_by_handle(p->conn_hdl, TL_RN_VOLUME,
                                                                 ESP_AVRC_RN_VOLUME_CHANGE, 0);
        }
        break;
    case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT: {
        uint8_t pct = vol_to_pct(p->volume);
        ESP_LOGI(TAG, "speaker set volume to %u/127 (%u %%)", p->volume, pct);
        bt_source_event_t evt = { .id = BT_SOURCE_EVT_REMOTE_VOLUME, .volume = pct };
        emit(&evt);
        break;
    }
    default:
        ESP_LOGD(TAG, "AVRCP controller event %d", event);
        break;
    }
}

static void on_avrc_tg(int event, const esp_avrc_tg_cb_param_t *p)
{
    switch (event) {
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "AVRCP target %s", p->conn_stat.connected ? "connected" : "disconnected");
        break;
    case ESP_AVRC_TG_REMOTE_FEATURES_EVT:
        ESP_LOGI(TAG, "AVRCP speaker as controller: features 0x%" PRIx32 ", flags 0x%x", p->rmt_feats.feat_mask,
                 p->rmt_feats.ct_feat_flag);
        break;
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT: {
        ESP_LOGI(TAG, "speaker button 0x%02x %s", p->psth_cmd.key_code,
                 p->psth_cmd.key_state ? "released" : "pressed");
        if (p->psth_cmd.key_state != 0) {
            break;
        }
        bt_source_button_t b;
        switch (p->psth_cmd.key_code) {
        case ESP_AVRC_PT_CMD_PLAY:     b = BT_SOURCE_BUTTON_PLAY; break;
        case ESP_AVRC_PT_CMD_PAUSE:    b = BT_SOURCE_BUTTON_PAUSE; break;
        case ESP_AVRC_PT_CMD_STOP:     b = BT_SOURCE_BUTTON_STOP; break;
        case ESP_AVRC_PT_CMD_FORWARD:  b = BT_SOURCE_BUTTON_NEXT; break;
        case ESP_AVRC_PT_CMD_BACKWARD: b = BT_SOURCE_BUTTON_PREVIOUS; break;
        case ESP_AVRC_PT_CMD_VOL_UP:   b = BT_SOURCE_BUTTON_VOLUME_UP; break;
        case ESP_AVRC_PT_CMD_VOL_DOWN: b = BT_SOURCE_BUTTON_VOLUME_DOWN; break;
        default: return;
        }
        bt_source_event_t evt = { .id = BT_SOURCE_EVT_BUTTON, .button = b };
        emit(&evt);
        break;
    }
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT: {
        uint8_t pct = vol_to_pct(p->set_abs_vol.volume);
        ESP_LOGI(TAG, "speaker sent absolute volume %u/127", p->set_abs_vol.volume);
        bt_source_event_t evt = { .id = BT_SOURCE_EVT_REMOTE_VOLUME, .volume = pct };
        emit(&evt);
        break;
    }
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
        ESP_LOGI(TAG, "speaker registered for notification %u", p->reg_ntf.event_id);
        break;
    default:
        ESP_LOGD(TAG, "AVRCP target event %d", event);
        break;
    }
}

/* --- GAP and API messages --------------------------------------------------------------------- */

static void on_disc_res(const msg_t *msg)
{
    if (m.m != M_INQUIRY) {
        return;
    }
    bool match = name_matches(msg->disc.name, m.target_name);
    /* one line per device and inquiry; the controller reports a device several times */
    for (unsigned i = 0; i < m.seen_n; i++) {
        if (memcmp(m.seen[i], msg->disc.bda, 6) == 0 && !match) {
            return;
        }
    }
    if (m.seen_n < sizeof(m.seen) / sizeof(m.seen[0]) && msg->disc.name[0] != '\0') {
        memcpy(m.seen[m.seen_n++], msg->disc.bda, 6);
    }
    ESP_LOGI(TAG, "found " BDA_FMT " \"%s\" cod 0x%06" PRIx32 " rssi %d%s", BDA_ARG(msg->disc.bda), msg->disc.name,
             msg->disc.cod, msg->disc.rssi, match ? "  <- target" : "");
    if (match && !m.found_valid) {
        memcpy(m.found_addr, msg->disc.bda, 6);
        strlcpy(m.found_name, msg->disc.name, sizeof(m.found_name));
        m.found_valid = true;
        esp_bt_gap_cancel_discovery();
    }
}

static void on_disc_state(bool started)
{
    if (started || m.m != M_INQUIRY) {
        return;
    }
    if (m.found_valid) {
        page(m.found_addr);
    } else {
        ESP_LOGI(TAG, "speaker not found; searching again in %d s", INQUIRY_PAUSE_MS / 1000);
        schedule_retry(INQUIRY_PAUSE_MS);
    }
}

static void on_auth(const msg_t *msg)
{
    if (msg->auth.stat == ESP_BT_STATUS_SUCCESS) {
        m.auth_fails = 0;
        return;
    }
    if (memcmp(m.auth_fail_addr, msg->auth.bda, 6) != 0) {
        memcpy(m.auth_fail_addr, msg->auth.bda, 6);
        m.auth_fails = 0;
    }
    if (++m.auth_fails >= AUTH_FAILS_UNBOND && is_bonded(msg->auth.bda)) {
        esp_bd_addr_t a;
        memcpy(a, msg->auth.bda, 6);
        ESP_LOGW(TAG, "authentication with " BDA_FMT " keeps failing: removing the stored pairing; "
                      "the speaker has to be in pairing mode for the next attempt", BDA_ARG(a));
        esp_bt_gap_remove_bond_device(a);
        m.auth_fails = 0;
    }
}

static void on_acl(const msg_t *msg)
{
    uint8_t t[6];
    if (!current_target(t) || memcmp(t, msg->acl.bda, 6) != 0) {
        return;
    }
    if (msg->acl.up && (m.m == M_WAIT || m.m == M_IDLE)) {
        /* not our page: the speaker is connecting to us */
        m.page_not_before_us = now_us() + (int64_t)INCOMING_GRACE_MS * 1000;
        ESP_LOGI(TAG, "the speaker is connecting to us; not paging for %d s", INCOMING_GRACE_MS / 1000);
    } else if (!msg->acl.up && m.m != M_CONNECTED && m.m != M_PAGING) {
        m.page_not_before_us = 0;
    }
}

/*
 * A new pipe (bt_source task). The stream task is stopped first, so it no
 * longer reads the old pipe when the caller frees it. Same rate: the
 * stream restarts at once with the new pipe (a new sample width only
 * changes what the encoder is fed). New rate: the endpoints must change,
 * so a live link is dropped and connected again with them.
 */
static void set_pipe(audio_pipe_t *pipe)
{
    bool was_running = bt_stream_running();
    stop_stream_task();
    bt_stream_set_pipe(pipe);
    uint32_t rate = pipe != NULL ? audio_pipe_rate(pipe) : m.rate;
    portENTER_CRITICAL(&m.lock);
    m.pipe_bits = pipe != NULL ? audio_pipe_bits(pipe) : 16;
    portEXIT_CRITICAL(&m.lock);
    if (rate != m.rate) {
        ESP_LOGI(TAG, "audio now at %" PRIu32 " Hz (was %" PRIu32 " Hz)", rate, m.rate);
        portENTER_CRITICAL(&m.lock);
        m.rate = rate;
        portEXIT_CRITICAL(&m.lock);
        if (!seps_match_pref()) {
            m.seps_dirty = true;
        }
        if (m.m == M_CONNECTED) {
            ESP_LOGI(TAG, "reconnecting with endpoints at %" PRIu32 " Hz", rate);
            m.fast_retry = true;
            esp_a2d_source_disconnect_by_handle(m.conn);
            m.m = M_DISCONNECTING;
        }
        return;
    }
    if (was_running && m.media == MEDIA_STARTED && m.enc != NULL && m.want_stream && !m.switch_pending) {
        bt_stream_params_t sp = {
            .ops = m.ops,
            .enc = m.enc,
            .plan = m.plan,
            .conn = m.conn,
        };
        bt_stream_start(&sp);
        coex_hint(true);
    }
    ESP_LOGI(TAG, "pipe replaced: %" PRIu32 " Hz, %u-bit", rate, m.pipe_bits);
}

static void drop_link_if_connected(void)
{
    if (m.m == M_CONNECTED) {
        stop_stream_task();
        esp_a2d_source_disconnect_by_handle(m.conn);
        m.m = M_DISCONNECTING;
    }
}

static void on_api(const msg_t *msg)
{
    switch (msg->type) {
    case MSG_SET_TARGET: {
        m.target_addr_valid = msg->target.has_addr;
        if (msg->target.has_addr) {
            memcpy(m.target_addr, msg->target.addr, 6);
        }
        strlcpy(m.target_name, msg->target.name, sizeof(m.target_name));
        ESP_LOGI(TAG, "target: %s" BDA_FMT " name \"%s\"", msg->target.has_addr ? "" : "(no address) ",
                 BDA_ARG(msg->target.addr), m.target_name);
        uint8_t t[6];
        bool have = current_target(t);
        if ((m.m == M_CONNECTED) && (!have || memcmp(t, m.peer, 6) != 0)) {
            drop_link_if_connected();
        } else if (m.m == M_INQUIRY) {
            esp_bt_gap_cancel_discovery();
            schedule_retry(0);
        } else if (m.m == M_IDLE || m.m == M_WAIT) {
            schedule_retry(0);
            m.backoff_ms = BACKOFF_MIN_MS;
        }
        break;
    }
    case MSG_SCAN:
        bt_nvs_forget_peer();
        m.mem_valid = false;
        m.found_valid = false;
        ESP_LOGI(TAG, "forgot the remembered address; searching by name");
        if (m.m == M_CONNECTED && !m.target_addr_valid) {
            drop_link_if_connected();
        } else if (m.m == M_IDLE || m.m == M_WAIT) {
            schedule_retry(0);
        }
        break;
    case MSG_PAIRING:
        if (msg->u32 == 0) {
            m.discoverable_until_us = 0;
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            ESP_LOGI(TAG, "pairing window closed");
        } else {
            m.discoverable_until_us = now_us() + (int64_t)msg->u32 * 1000000;
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            ESP_LOGI(TAG, "discoverable as \"%s\" for %" PRIu32 " s", m.device_name, msg->u32);
        }
        break;
    case MSG_DISCONNECT:
        if (m.m == M_CONNECTED) {
            ESP_LOGI(TAG, "disconnecting on request");
            drop_link_if_connected();
        }
        break;
    case MSG_STREAM:
        m.want_stream = msg->b;
        ESP_LOGI(TAG, "audio %s", msg->b ? "wanted" : "not wanted");
        if (msg->b) {
            m.next_start_us = now_us();
            m.start_failures = 0;
        }
        break;
    case MSG_LINK_CFG:
        bt_link_apply_tx_power();
        bt_link_apply_afh();
        if (m.m == M_CONNECTED) {
            bt_link_apply_pkt_types(m.peer);
            bt_link_apply_role(m.peer);
        }
        break;
    case MSG_LINK_INFO:
        if (m.m == M_CONNECTED) {
            bt_link_log_info(m.peer);
        } else {
            ESP_LOGI(TAG, "no link");
        }
        break;
    case MSG_PIPE:
        set_pipe(msg->pipe);
        xSemaphoreGive(m.pipe_done);
        break;
    case MSG_CODEC_PREF:
        m.pref = (bt_source_codec_pref_t)msg->u32;
        ESP_LOGI(TAG, "codec preference: %s", bt_source_codec_pref_name(m.pref));
        if (!seps_match_pref()) {
            m.seps_dirty = true;
        }
        apply_pref_on_link();
        break;
    default:
        break;
    }
}

static void bt_source_task(void *arg)
{
    (void)arg;
    msg_t msg;
    for (;;) {
        if (xQueueReceive(m.q, &msg, pdMS_TO_TICKS(TICK_MS)) == pdTRUE) {
            switch (msg.type) {
            case MSG_A2D:        on_a2d(msg.event, &msg.a2d); break;
            case MSG_AVRC_CT:    on_avrc_ct(msg.event, &msg.ct); break;
            case MSG_AVRC_TG:    on_avrc_tg(msg.event, &msg.tg); break;
            case MSG_DISC_RES:   on_disc_res(&msg); break;
            case MSG_DISC_STATE: on_disc_state(msg.b); break;
            case MSG_AUTH:       on_auth(&msg); break;
            case MSG_ACL:        on_acl(&msg); break;
            case MSG_SNK_CAPS:
                m.peer_has_aptx = msg.caps.has_aptx;
                m.peer_has_aptx_hd = msg.caps.has_aptx_hd;
                /* the list normally precedes the connection; if it follows, act on it now */
                if (!m.switch_pending && !m.reconfig_pending) {
                    apply_pref_on_link();
                }
                break;
            default:             on_api(&msg); break;
            }
        }
        tick();
    }
}

/* --- stack callbacks (Bluetooth task context) ---------------------------------------------------- */

static void log_all_sink_caps(const esp_a2d_cb_param_t *p)
{
    const struct a2d_report_snk_all_codec_caps_param *c = &p->a2d_report_snk_all_codec_caps_stat;
    msg_t msg = { .type = MSG_SNK_CAPS };
    ESP_LOGI(TAG, "speaker endpoints usable by this stack: %u", c->sep_num);
    for (unsigned i = 0; i < c->sep_num; i++) {
        const esp_a2d_mcc_t *mcc = &c->sep_mcc[i].mcc;
        char hex[64];
        mcc_hex(mcc, hex, sizeof(hex));
        const char *kind = "other";
        if (mcc->type == ESP_A2D_MCT_SBC) {
            kind = "SBC";
            msg.caps.has_sbc = true;
        } else if (mcc->type == ESP_A2D_MCT_M24) {
            kind = "AAC";
        } else if (mcc->type == ESP_A2D_MCT_NON_A2DP) {
            const codec_ops_t *ops = codec_for_mcc(mcc);
            kind = ops != NULL ? ops->name : "vendor";
            if (ops == &codec_aptx_ops) {
                msg.caps.has_aptx = true;
            }
#if CODEC_APTX_HD_ENABLED
            if (ops == &codec_aptx_hd_ops) {
                msg.caps.has_aptx_hd = true;
            }
#endif
        }
        ESP_LOGI(TAG, "  speaker SEID %u: %s  [%s]", c->sep_mcc[i].seid, kind, hex);
        if (mcc->type == ESP_A2D_MCT_SBC) {
            const esp_a2d_cie_sbc_t *s = &mcc->cie.sbc_info;
            ESP_LOGI(TAG, "    SBC sf 0x%x ch 0x%x blocks 0x%x subbands 0x%x alloc 0x%x bitpool %u..%u",
                     s->samp_freq, s->ch_mode, s->block_len, s->num_subbands, s->alloc_mthd, s->min_bitpool,
                     s->max_bitpool);
        } else if (mcc->type == ESP_A2D_MCT_NON_A2DP) {
            const esp_a2d_cie_vendor_t *v = &mcc->cie.vendor_info;
            ESP_LOGI(TAG, "    vendor %02X %02X %02X %02X codec %02X %02X, %u value octets, first 0x%02x",
                     v->vendor_id[0], v->vendor_id[1], v->vendor_id[2], v->vendor_id[3], v->codec_id[0],
                     v->codec_id[1], v->value_len, v->value_len ? v->value[0] : 0);
        }
    }
    post(&msg);
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    if (event == ESP_A2D_REPORT_SNK_ALL_CODEC_CAPS_EVT) {
        /* the endpoint array is freed when this callback returns */
        log_all_sink_caps(param);
        return;
    }
    msg_t msg = { .type = MSG_A2D, .event = event };
    msg.a2d = *param;
    post(&msg);
}

static void avrc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    msg_t msg = { .type = MSG_AVRC_CT, .event = event };
    avrc_ct_msg_t *c = &msg.ct;
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        c->connected = param->conn_stat.connected;
        c->conn_hdl = param->conn_stat.conn_hdl;
        break;
    case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
        c->feat_mask = param->rmt_feats.feat_mask;
        c->tg_feat_flag = param->rmt_feats.tg_feat_flag;
        c->conn_hdl = param->rmt_feats.conn_hdl;
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
        c->evt_set = param->get_rn_caps_rsp.evt_set;
        c->conn_hdl = param->get_rn_caps_rsp.conn_hdl;
        break;
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        c->event_id = param->change_ntf.event_id;
        c->volume = param->change_ntf.event_parameter.volume;
        c->conn_hdl = param->change_ntf.conn_hdl;
        break;
    case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT:
        c->volume = param->set_volume_rsp.volume;
        c->conn_hdl = param->set_volume_rsp.conn_hdl;
        break;
    default:
        break;
    }
    post(&msg);
}

static void avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    msg_t msg = { .type = MSG_AVRC_TG, .event = event };
    msg.tg = *param;
    post(&msg);
}

static void disc_res_to_msg(const esp_bt_gap_cb_param_t *param, msg_t *msg)
{
    memcpy(msg->disc.bda, param->disc_res.bda, 6);
    msg->disc.rssi = -128;
    for (int i = 0; i < param->disc_res.num_prop; i++) {
        const esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
        switch (p->type) {
        case ESP_BT_GAP_DEV_PROP_COD:
            msg->disc.cod = *(const uint32_t *)p->val;
            break;
        case ESP_BT_GAP_DEV_PROP_RSSI:
            msg->disc.rssi = *(const int8_t *)p->val;
            break;
        case ESP_BT_GAP_DEV_PROP_BDNAME:
            if (msg->disc.name[0] == '\0') {
                size_t n = (size_t)p->len < sizeof(msg->disc.name) - 1 ? (size_t)p->len : sizeof(msg->disc.name) - 1;
                memcpy(msg->disc.name, p->val, n);
                msg->disc.name[n] = '\0';
            }
            break;
        case ESP_BT_GAP_DEV_PROP_EIR: {
            uint8_t len = 0;
            uint8_t *n = esp_bt_gap_resolve_eir_data(p->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
            if (n == NULL) {
                n = esp_bt_gap_resolve_eir_data(p->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
            }
            if (n != NULL) {
                size_t c = len < sizeof(msg->disc.name) - 1 ? len : sizeof(msg->disc.name) - 1;
                memcpy(msg->disc.name, n, c);
                msg->disc.name[c] = '\0';
            }
            break;
        }
        default:
            break;
        }
    }
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        msg_t msg = { .type = MSG_DISC_RES };
        disc_res_to_msg(param, &msg);
        post(&msg);
        break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT: {
        msg_t msg = { .type = MSG_DISC_STATE, .b = param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED };
        post(&msg);
        break;
    }
    case ESP_BT_GAP_AUTH_CMPL_EVT: {
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "paired/authenticated with " BDA_FMT " \"%s\"", BDA_ARG(param->auth_cmpl.bda),
                     param->auth_cmpl.device_name);
        } else {
            ESP_LOGW(TAG, "authentication with " BDA_FMT " failed: status %d", BDA_ARG(param->auth_cmpl.bda),
                     param->auth_cmpl.stat);
        }
        msg_t msg = { .type = MSG_AUTH };
        memcpy(msg.auth.bda, param->auth_cmpl.bda, 6);
        msg.auth.stat = param->auth_cmpl.stat;
        post(&msg);
        break;
    }
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin;
        uint8_t len = param->pin_req.min_16_digit ? 16 : 4;
        memset(pin, '0', sizeof(pin));
        ESP_LOGI(TAG, "legacy pairing: answering PIN with %u zeros", len);
        esp_bt_gap_pin_reply(param->pin_req.bda, true, len, pin);
        break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "pairing confirmation %06" PRIu32 " accepted", param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "pairing passkey %06" PRIu32, param->key_notif.passkey);
        break;
    case ESP_BT_GAP_KEY_REQ_EVT:
        ESP_LOGW(TAG, "speaker asks for a passkey; answering 000000");
        esp_bt_gap_ssp_passkey_reply(param->key_req.bda, true, 0);
        break;
    case ESP_BT_GAP_READ_RSSI_DELTA_EVT:
        portENTER_CRITICAL(&m.lock);
        m.rssi_valid = param->read_rssi_delta.stat == ESP_BT_STATUS_SUCCESS;
        m.rssi = param->read_rssi_delta.rssi_delta;
        portEXIT_CRITICAL(&m.lock);
        break;
    case ESP_BT_GAP_ACL_PKT_TYPE_CHANGED_EVT:
    case ESP_BT_GAP_SET_AFH_CHANNELS_EVT:
        bt_link_on_gap(event, param);
        break;
    case ESP_BT_GAP_MODE_CHG_EVT:
        ESP_LOGI(TAG, "link power mode %d", param->mode_chg.mode);
        break;
    case ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT: {
        ESP_LOGI(TAG, "ACL to " BDA_FMT " up, status 0x%x", BDA_ARG(param->acl_conn_cmpl_stat.bda),
                 param->acl_conn_cmpl_stat.stat);
        if (param->acl_conn_cmpl_stat.stat == ESP_BT_STATUS_SUCCESS) {
            msg_t msg = { .type = MSG_ACL };
            memcpy(msg.acl.bda, param->acl_conn_cmpl_stat.bda, 6);
            msg.acl.up = true;
            post(&msg);
        }
        break;
    }
    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT: {
        ESP_LOGI(TAG, "ACL to " BDA_FMT " down, reason 0x%x", BDA_ARG(param->acl_disconn_cmpl_stat.bda),
                 param->acl_disconn_cmpl_stat.reason);
        msg_t msg = { .type = MSG_ACL };
        memcpy(msg.acl.bda, param->acl_disconn_cmpl_stat.bda, 6);
        msg.acl.up = false;
        post(&msg);
        break;
    }
    default:
        ESP_LOGD(TAG, "GAP event %d", event);
        break;
    }
}

/* --- public API ----------------------------------------------------------------------------------------- */

#define RETURN_ON_ERR(expr)                                              \
    do {                                                                 \
        esp_err_t err_ = (expr);                                         \
        if (err_ != ESP_OK) {                                            \
            ESP_LOGE(TAG, "%s: %s", #expr, esp_err_to_name(err_));       \
            return err_;                                                 \
        }                                                                \
    } while (0)

/* Internal heap after each start-up step: on a board without PSRAM the
 * radio stacks take most of it, and this shows which step leaves how much. */
static void init_heap_log(const char *step)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG, "heap after %s: internal free %u largest %u", step, (unsigned)heap_caps_get_free_size(caps),
             (unsigned)heap_caps_get_largest_free_block(caps));
}

esp_err_t bt_source_init(const bt_source_config_t *cfg)
{
    if (cfg == NULL || m.q != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    m.event_cb = cfg->event_cb;
    m.event_ctx = cfg->event_ctx;
    strlcpy(m.device_name, cfg->device_name ? cfg->device_name : BT_SOURCE_DEFAULT_DEVICE_NAME,
            sizeof(m.device_name));
    strlcpy(m.target_name, cfg->target_name ? cfg->target_name : "", sizeof(m.target_name));
    if (cfg->target_addr != NULL) {
        memcpy(m.target_addr, cfg->target_addr, 6);
        m.target_addr_valid = true;
    }
    m.pref = cfg->codec_pref > BT_SOURCE_CODEC_PREF_APTX_HD ? BT_SOURCE_CODEC_PREF_AUTO : cfg->codec_pref;
    m.rate = cfg->pipe != NULL ? audio_pipe_rate(cfg->pipe) : CODEC_RATE_44K;
    m.pipe_bits = cfg->pipe != NULL ? audio_pipe_bits(cfg->pipe) : 16;
    if (m.rate != CODEC_RATE_44K && m.rate != CODEC_RATE_48K) {
        ESP_LOGE(TAG, "audio rate %" PRIu32 " Hz not supported", m.rate);
        return ESP_ERR_INVALID_ARG;
    }
    bt_stream_set_pipe(cfg->pipe);
    m.pipe_done = xSemaphoreCreateBinary();
    if (m.pipe_done == NULL) {
        return ESP_ERR_NO_MEM;
    }
    m.seps_dirty = true;
    m.backoff_ms = BACKOFF_MIN_MS;
    m.reported = BT_SOURCE_STATE_IDLE;
    m.mem_valid = bt_nvs_load_peer(m.mem_addr, m.mem_name, sizeof(m.mem_name));
    if (m.mem_valid) {
        ESP_LOGI(TAG, "remembered speaker " BDA_FMT " \"%s\"", BDA_ARG(m.mem_addr), m.mem_name);
    }

    bt_link_reset_info();
    m.q = xQueueCreate(QUEUE_LEN, sizeof(msg_t));
    if (m.q == NULL) {
        return ESP_ERR_NO_MEM;
    }
    RETURN_ON_ERR(bt_stream_init(cfg->stream_core, cfg->stream_priority));

    /* Classic only: hand the BLE controller memory back to the heap. */
    RETURN_ON_ERR(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    init_heap_log("ble released");
    esp_bt_controller_config_t ctrl_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    RETURN_ON_ERR(esp_bt_controller_init(&ctrl_cfg));
    RETURN_ON_ERR(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    init_heap_log("controller");
    /* before anything transmits: inquiry and paging use the power set here */
    bt_link_apply_tx_power();
    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    bd_cfg.ssp_en = true;
    RETURN_ON_ERR(esp_bluedroid_init_with_cfg(&bd_cfg));
    RETURN_ON_ERR(esp_bluedroid_enable());
    init_heap_log("bluedroid");

    RETURN_ON_ERR(esp_bt_gap_set_device_name(m.device_name));
    RETURN_ON_ERR(esp_bt_gap_register_callback(gap_cb));
    bt_link_apply_afh();

    /* An audio source: Audio/Video major class, capturing and audio service bits. */
    esp_bt_cod_t cod = { 0 };
    cod.major = ESP_BT_COD_MAJOR_DEV_AV;
    cod.minor = 0x0A; /* HiFi audio device */
    cod.service = ESP_BT_COD_SRVC_CAPTURING | ESP_BT_COD_SRVC_AUDIO;
    RETURN_ON_ERR(esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD));

    /* Secure Simple Pairing without input or output ("just works"); legacy PIN 0000. */
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    RETURN_ON_ERR(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap)));
    esp_bt_pin_code_t pin;
    memset(pin, '0', sizeof(pin));
    RETURN_ON_ERR(esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, pin));

    /* AVRCP: controller for absolute volume, target for the speaker's buttons. */
    RETURN_ON_ERR(esp_avrc_ct_register_callback(avrc_ct_cb));
    RETURN_ON_ERR(esp_avrc_ct_init());
    RETURN_ON_ERR(esp_avrc_tg_register_callback(avrc_tg_cb));
    esp_avrc_tg_cfg_t tg_cfg = ESP_AVRC_TG_CFG_DEFAULT();
    RETURN_ON_ERR(esp_avrc_tg_init_with_cfg(&tg_cfg));
    esp_avrc_psth_bit_mask_t psth = { 0 };
    if (esp_avrc_tg_get_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_ALLOWED_CMD, &psth) == ESP_OK) {
        esp_avrc_tg_set_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD, &psth);
    }

    RETURN_ON_ERR(esp_a2d_register_callback(a2d_cb));
    RETURN_ON_ERR(esp_a2d_source_init());
    init_heap_log("avrcp+a2dp");

    /* Connectable so the speaker can reconnect to us; not discoverable outside a pairing window. */
    RETURN_ON_ERR(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE));

    const uint8_t *own = esp_bt_dev_get_address();
    if (own != NULL) {
        ESP_LOGI(TAG, "own address " BDA_FMT ", name \"%s\"", BDA_ARG(own), m.device_name);
    }

    if (xTaskCreatePinnedToCore(bt_source_task, "bt_source", TASK_STACK, NULL, TASK_PRIO, &m.task, TASK_CORE) !=
        pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t bt_source_set_target(const uint8_t *addr, const char *name)
{
    if (m.q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    msg_t msg = { .type = MSG_SET_TARGET };
    if (addr != NULL) {
        memcpy(msg.target.addr, addr, 6);
        msg.target.has_addr = true;
    }
    strlcpy(msg.target.name, name ? name : "", sizeof(msg.target.name));
    post(&msg);
    return ESP_OK;
}

static esp_err_t post_simple(msg_type_t t, uint32_t u, bool b)
{
    if (m.q == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    msg_t msg = { .type = t };
    if (t == MSG_STREAM) {
        msg.b = b;
    } else {
        msg.u32 = u;
    }
    post(&msg);
    return ESP_OK;
}

esp_err_t bt_source_scan(void)
{
    return post_simple(MSG_SCAN, 0, false);
}

esp_err_t bt_source_pairing_window(uint32_t seconds)
{
    return post_simple(MSG_PAIRING, seconds, false);
}

esp_err_t bt_source_disconnect(void)
{
    return post_simple(MSG_DISCONNECT, 0, false);
}

esp_err_t bt_source_set_pipe(audio_pipe_t *pipe)
{
    if (pipe != NULL && audio_pipe_rate(pipe) != CODEC_RATE_44K && audio_pipe_rate(pipe) != CODEC_RATE_48K) {
        return ESP_ERR_INVALID_ARG;
    }
    if (m.q == NULL) {
        bt_stream_set_pipe(pipe);
        return ESP_OK;
    }
    xSemaphoreTake(m.pipe_done, 0);
    msg_t msg = { .type = MSG_PIPE, .pipe = pipe };
    post(&msg);
    if (xSemaphoreTake(m.pipe_done, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "the bt_source task did not take the new pipe");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t bt_source_stream_start(void)
{
    return post_simple(MSG_STREAM, 0, true);
}

esp_err_t bt_source_stream_stop(void)
{
    return post_simple(MSG_STREAM, 0, false);
}

esp_err_t bt_source_set_link_cfg(const bt_source_link_cfg_t *cfg)
{
    if (cfg == NULL || cfg->tx_power_min > ESP_PWR_LVL_P9 || cfg->tx_power_max > ESP_PWR_LVL_P9 ||
        (cfg->tx_power_min >= 0) != (cfg->tx_power_max >= 0) ||
        (cfg->tx_power_min >= 0 && cfg->tx_power_min > cfg->tx_power_max)) {
        return ESP_ERR_INVALID_ARG;
    }
    bt_link_set_cfg(cfg);
    /* Before bt_source_init() the settings are applied by it. */
    return m.q == NULL ? ESP_OK : post_simple(MSG_LINK_CFG, 0, false);
}

void bt_source_get_link_cfg(bt_source_link_cfg_t *cfg)
{
    bt_link_get_cfg(cfg);
}

void bt_source_get_link_info(bt_source_link_info_t *info)
{
    bt_link_get_info(info);
}

esp_err_t bt_source_log_link(void)
{
    return post_simple(MSG_LINK_INFO, 0, false);
}

esp_err_t bt_source_set_codec_pref(bt_source_codec_pref_t pref)
{
    if ((unsigned)pref > BT_SOURCE_CODEC_PREF_APTX_HD) {
        return ESP_ERR_INVALID_ARG;
    }
    return post_simple(MSG_CODEC_PREF, (uint32_t)pref, false);
}

esp_err_t bt_source_set_volume(uint8_t volume)
{
    if (volume > 100) {
        volume = 100;
    }
    portENTER_CRITICAL(&m.lock);
    esp_avrc_conn_hdl_t h = m.avrc_hdl;
    bool abs = m.abs_vol;
    portEXIT_CRITICAL(&m.lock);
    if (h == ESP_AVRC_INVALID_CONN_HDL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!abs) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return esp_avrc_ct_send_set_absolute_volume_cmd_by_handle(h, TL_SET_VOLUME,
                                                              (uint8_t)(((unsigned)volume * 127u + 50u) / 100u));
}

void bt_source_set_progress_cb(bt_source_progress_cb_t cb, void *ctx)
{
    bt_stream_set_progress_cb(cb, ctx);
}

void bt_source_get_progress(bt_source_progress_t *p)
{
    bt_stream_get_progress(p);
}

void bt_source_get_stats(bt_source_stats_t *st, bool reset_window)
{
    memset(st, 0, sizeof(*st));
    bt_stream_get_stats(st, reset_window);
    bt_logtap_get(st, reset_window);
    portENTER_CRITICAL(&m.lock);
    st->state = m.reported;
    st->codec = codec_of_ops(m.ops);
    st->codec_pref = m.pref;
    memcpy(st->peer_addr, m.peer, 6);
    st->peer_valid = m.peer_valid;
    st->audio_mtu = m.mtu;
    st->payload_max = m.payload_max;
    st->frames_per_packet = m.ops ? m.plan.pattern[0] : 0;
    st->packet_us = m.ops ? (uint32_t)(((uint64_t)m.plan.pattern[0] * 1000000u) / m.plan.rate_hz) : 0;
    st->sbc_bitpool = m.sbc_bitpool;
    st->rate_hz = m.rate;
    st->pipe_bits = (uint8_t)m.pipe_bits;
    st->enc_bits = m.ops ? (uint8_t)bt_stream_enc_bits(m.ops, m.pipe_bits) : 0;
    st->cfg_valid = m.cfg_valid;
    if (m.cfg_valid) {
        st->cfg_mcc = m.cfg_mcc;
    }
    st->abs_volume = m.abs_vol;
    st->rssi_delta = m.rssi;
    st->rssi_valid = m.rssi_valid;
    st->connects = m.connects;
    st->disconnects = m.disconnects;
    st->connect_attempts = m.connect_attempts;
    portEXIT_CRITICAL(&m.lock);
}

const char *bt_source_state_name(bt_source_state_t s)
{
    switch (s) {
    case BT_SOURCE_STATE_IDLE:       return "idle";
    case BT_SOURCE_STATE_SCANNING:   return "scanning";
    case BT_SOURCE_STATE_CONNECTING: return "connecting";
    case BT_SOURCE_STATE_CONNECTED:  return "connected";
    case BT_SOURCE_STATE_STREAMING:  return "streaming";
    }
    return "?";
}

const char *bt_source_codec_name(bt_source_codec_t c)
{
    switch (c) {
    case BT_SOURCE_CODEC_NONE: return "none";
    case BT_SOURCE_CODEC_SBC:  return "SBC";
    case BT_SOURCE_CODEC_APTX: return "aptX";
    case BT_SOURCE_CODEC_APTX_HD: return "aptX-HD";
    }
    return "?";
}

const char *bt_source_codec_pref_name(bt_source_codec_pref_t p)
{
    switch (p) {
    case BT_SOURCE_CODEC_PREF_AUTO: return "auto";
    case BT_SOURCE_CODEC_PREF_APTX: return "aptx";
    case BT_SOURCE_CODEC_PREF_SBC:  return "sbc";
    case BT_SOURCE_CODEC_PREF_APTX_HD: return "aptxhd";
    }
    return "?";
}
