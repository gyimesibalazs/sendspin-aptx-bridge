/*
 * bt_source: Bluetooth A2DP source towards one speaker, with aptX HD and
 * aptX (vendor codecs) preferred and SBC as fallback, AVRCP absolute volume
 * and button events, a connection manager and a paced stream task.
 *
 * Threads:
 *   - Bluedroid callbacks only copy their data and post it to the bt_source
 *     task (core 0), which runs the connection state machine, opens the
 *     encoders and calls the application's event callback.
 *   - The stream task (core 1, high priority) pulls PCM from the
 *     application's audio_pipe, encodes and sends one packet per deadline.
 *   - Every public function may be called from any task after
 *     bt_source_init(), unless noted otherwise.
 *
 * PCM: an audio_pipe, interleaved stereo at 44100 or 48000 Hz with 16- or
 * 24-bit samples. The stream endpoints offer the pipe's rate only; 24-bit
 * samples reach the encoder where the codec carries them (aptX HD) and are
 * rounded to 16 bits for SBC and classic aptX.
 */

#ifndef BT_SOURCE_H
#define BT_SOURCE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_a2dp_api.h"
#include "esp_err.h"
#include "audio_pipe.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Default speaker name to look for when no address is known: case-insensitive
 * substring of the name the speaker reports in inquiry. */
#ifndef BT_SOURCE_DEFAULT_TARGET_NAME
#define BT_SOURCE_DEFAULT_TARGET_NAME "Motion+"
#endif

#ifndef BT_SOURCE_DEFAULT_DEVICE_NAME
#define BT_SOURCE_DEFAULT_DEVICE_NAME "aptX bridge"
#endif

#define BT_SOURCE_NAME_MAX 64

typedef enum {
    BT_SOURCE_STATE_IDLE = 0,    /* no target, or stopped */
    BT_SOURCE_STATE_SCANNING,    /* inquiry for the target name */
    BT_SOURCE_STATE_CONNECTING,  /* paging the target, or waiting to page it again */
    BT_SOURCE_STATE_CONNECTED,   /* A2DP link up, no audio stream */
    BT_SOURCE_STATE_STREAMING,   /* A2DP stream started, packets flowing */
} bt_source_state_t;

typedef enum {
    BT_SOURCE_CODEC_NONE = 0,
    BT_SOURCE_CODEC_SBC,
    BT_SOURCE_CODEC_APTX,
    BT_SOURCE_CODEC_APTX_HD,
} bt_source_codec_t;

/*
 * Codec preference. aptX HD needs the codec component built with it
 * (CODEC_APTX_HD_ENABLED); without it, auto and aptxhd behave like aptx.
 */
typedef enum {
    BT_SOURCE_CODEC_PREF_AUTO = 0, /* best the speaker has: aptX HD, then aptX, then SBC */
    BT_SOURCE_CODEC_PREF_APTX,     /* aptX, else SBC; aptX HD is not offered to the speaker */
    BT_SOURCE_CODEC_PREF_SBC,      /* SBC only: no vendor codec is offered to the speaker at all */
    BT_SOURCE_CODEC_PREF_APTX_HD,  /* same negotiation as auto; SBC remains the mandatory fallback */
} bt_source_codec_pref_t;

typedef enum {
    BT_SOURCE_BUTTON_PLAY = 0,
    BT_SOURCE_BUTTON_PAUSE,
    BT_SOURCE_BUTTON_STOP,
    BT_SOURCE_BUTTON_NEXT,
    BT_SOURCE_BUTTON_PREVIOUS,
    BT_SOURCE_BUTTON_VOLUME_UP,
    BT_SOURCE_BUTTON_VOLUME_DOWN,
} bt_source_button_t;

typedef enum {
    BT_SOURCE_EVT_STATE = 0,      /* .state */
    BT_SOURCE_EVT_CODEC,          /* .codec: negotiated codec and packet plan of the link */
    BT_SOURCE_EVT_PEER_FOUND,     /* .peer: inquiry found the target by name and connected; store .addr */
    BT_SOURCE_EVT_REMOTE_VOLUME,  /* .volume: speaker volume changed (its buttons, or the answer to set_volume) */
    BT_SOURCE_EVT_ABS_VOLUME,     /* .abs_volume_supported: known after AVRCP came up, false after it went down */
    BT_SOURCE_EVT_BUTTON,         /* .button: a passthrough command from the speaker (on press only) */
} bt_source_event_id_t;

typedef struct {
    bt_source_event_id_t id;
    union {
        bt_source_state_t state;
        struct {
            bt_source_codec_t codec;
            uint16_t audio_mtu;        /* from the stack (L2CAP MTU minus RTP header minus 1) */
            uint16_t payload_max;      /* largest payload the stack takes for this codec */
            uint16_t frames_per_packet;/* first entry of the packet plan */
            uint32_t packet_us;        /* nominal packet interval */
            uint8_t  sbc_bitpool;      /* SBC only: bitpool in use */
            uint32_t rate_hz;          /* sampling rate of the configuration */
            uint8_t  enc_bits;         /* sample width the encoder is fed: 16 or 24 */
        } codec;
        struct {
            uint8_t addr[6];
            char name[BT_SOURCE_NAME_MAX];
        } peer;
        uint8_t volume;                /* 0..100 */
        bool abs_volume_supported;
        bt_source_button_t button;
    };
} bt_source_event_t;

/* Runs in the bt_source task. Keep it short; do not call blocking bt_source functions from it. */
typedef void (*bt_source_event_cb_t)(const bt_source_event_t *evt, void *ctx);

typedef struct {
    const char *device_name;              /* our name as seen by the speaker */
    const char *target_name;              /* name substring to look for; NULL or "" disables inquiry */
    audio_pipe_t *pipe;                   /* PCM source; its rate is offered to the speaker. NULL: 44.1 kHz silence */
    const uint8_t *target_addr;           /* 6 octets, or NULL: use the remembered address or inquiry */
    bt_source_codec_pref_t codec_pref;
    bt_source_event_cb_t event_cb;
    void *event_ctx;
    int stream_core;                      /* core of the stream task */
    unsigned stream_priority;             /* must be the highest application priority on that core */
} bt_source_config_t;

#define BT_SOURCE_CONFIG_DEFAULT() {                    \
    .device_name = BT_SOURCE_DEFAULT_DEVICE_NAME,       \
    .target_name = BT_SOURCE_DEFAULT_TARGET_NAME,       \
    .target_addr = NULL,                                \
    .pipe = NULL,                                       \
    .codec_pref = BT_SOURCE_CODEC_PREF_AUTO,            \
    .event_cb = NULL,                                   \
    .event_ctx = NULL,                                  \
    .stream_core = 1,                                   \
    .stream_priority = 20,                              \
}

/*
 * Bring up the controller (Classic only) and Bluedroid, GAP security
 * (Secure Simple Pairing "just works", legacy PIN 0000 as fallback; bonds are
 * kept in NVS by Bluedroid), AVRCP controller and target, the A2DP source with
 * its stream endpoints, and start connecting. NVS must be initialised first.
 * Call once.
 */
esp_err_t bt_source_init(const bt_source_config_t *cfg);

/*
 * Change the target speaker. addr (6 octets) wins over name; both NULL stops
 * connecting. A change drops the current link if it is to another device.
 */
esp_err_t bt_source_set_target(const uint8_t *addr, const char *name);

/* Forget the address remembered from an earlier inquiry and search by name again. */
esp_err_t bt_source_scan(void);

/* Be discoverable for `seconds` (0 ends the window), so a speaker can find and pair with us. */
esp_err_t bt_source_pairing_window(uint32_t seconds);

/* Drop the link now; the connection manager reconnects after its back-off. */
esp_err_t bt_source_disconnect(void);

/*
 * Replace the PCM source of the stream task (NULL: the stream sends
 * silence). Returns once the stream task no longer reads the previous pipe,
 * which the caller may then destroy; ESP_ERR_TIMEOUT if the bt_source task
 * did not answer (do not destroy the old pipe then). A pipe at another
 * rate changes the endpoints: a live link is dropped and connected again,
 * a few seconds without sound. Same rate: the stream restarts at once.
 * Must not be called from a bt_source event callback.
 */
esp_err_t bt_source_set_pipe(audio_pipe_t *pipe);

/*
 * The application wants audio to flow (start) or not (stop). While wanted,
 * the stream is started whenever the link is up and restarted after it was
 * suspended; an empty pipe is sent as silence so the link cadence never stops.
 */
esp_err_t bt_source_stream_start(void);
esp_err_t bt_source_stream_stop(void);

/*
 * Speaker volume 0..100 through AVRCP absolute volume. ESP_OK: the command was
 * sent (the speaker's answer arrives as BT_SOURCE_EVT_REMOTE_VOLUME);
 * ESP_ERR_NOT_SUPPORTED: the speaker has no absolute volume, use
 * audio_pipe_set_gain() instead; ESP_ERR_INVALID_STATE: AVRCP not connected.
 */
esp_err_t bt_source_set_volume(uint8_t volume);

/*
 * Codec preference. Takes effect on the running link: if the negotiated codec
 * differs, the stream is suspended and the link reconfigured (or, if the
 * speaker refuses, reconnected), and later connections use it too. A codec
 * whose stream endpoint was not offered when the link was opened cannot be
 * reached by reconfiguring it, because the stack never looked at the
 * speaker's matching endpoint; the link is then reconnected.
 */
esp_err_t bt_source_set_codec_pref(bt_source_codec_pref_t pref);

/*
 * Playback progress, on the esp_timer clock. Derived from the packet
 * schedule, not from when packets actually left: the packet that carries a
 * frame is due at the speaker at its deadline, and frames follow each other
 * at the stream's rate from there. The speaker's own latency is not included.
 *
 * Real frames are PCM frames read from the pipe; silence inserted for an
 * empty pipe is counted separately. A packet the stack refused (queue full)
 * still counts: its time slot has passed and the frames were taken from the
 * pipe, so the timeline moves on as if they had played.
 */
typedef struct {
    uint32_t stream_id;          /* increments at every stream start */
    uint64_t real_frames;        /* real frames handed over since stream start */
    uint64_t silence_frames;     /* silence frames handed over since stream start */
    int64_t  real_end_us;        /* when the last real frame finishes playing; 0 if none yet */
    int64_t  end_us;             /* when the last frame of any kind finishes playing */
} bt_source_progress_t;

/*
 * Called from the stream task after every packet that carried real frames:
 * real_frames of this packet and when the last of them finishes playing.
 * Must be quick and must not block (the stream task is on a deadline).
 */
typedef void (*bt_source_progress_cb_t)(uint32_t real_frames, int64_t real_end_us, void *ctx);

void bt_source_set_progress_cb(bt_source_progress_cb_t cb, void *ctx);
void bt_source_get_progress(bt_source_progress_t *p);

#define BT_SOURCE_LATE_HIST_BINS 8

typedef struct {
    bt_source_state_t state;
    bt_source_codec_t codec;
    bt_source_codec_pref_t codec_pref;
    uint8_t  peer_addr[6];
    bool     peer_valid;
    uint16_t audio_mtu;
    uint16_t payload_max;
    uint16_t frames_per_packet;
    uint32_t packet_us;
    uint8_t  sbc_bitpool;
    uint32_t rate_hz;              /* sampling rate of the pipe and the endpoints */
    uint8_t  pipe_bits;            /* sample width of the pipe */
    uint8_t  enc_bits;             /* sample width the encoder is fed; 0 without an encoder */
    bool     cfg_valid;
    esp_a2d_mcc_t cfg_mcc;         /* negotiated configuration (when cfg_valid) */
    bool     abs_volume;
    int8_t   rssi_delta;           /* esp_bt_gap_read_rssi_delta(): 0 is inside the golden range */
    bool     rssi_valid;

    /* stream task, since boot */
    uint32_t packets_sent;
    uint32_t send_fail_full;       /* ESP_FAIL: the stack's queue was full; packet dropped */
    uint32_t send_fail_other;      /* any other refusal (stream ended, size) */
    uint32_t alloc_fail;
    uint32_t encode_fail;
    uint32_t late;                 /* woke more than BT_SOURCE_LATE_US after the deadline */
    uint32_t resyncs;              /* deadline base moved after a wake-up later than the resync limit */
    int64_t  slip_us;              /* total time given up by resyncs */
    uint32_t late_hist[BT_SOURCE_LATE_HIST_BINS]; /* see bt_source_late_hist_edges_us */
    uint64_t real_frames;
    uint64_t silence_frames;
    uint32_t stream_starts;

    /* stream task, since the last bt_source_get_stats(.., true) */
    uint32_t win_late_max_us;
    int64_t  win_late_max_at_us;   /* esp_timer time of the deadline that was missed by win_late_max_us */
    uint32_t win_work_max_us;      /* wake-up to next packet ready (send + read + encode) */
    uint32_t win_work_avg_us;
    uint32_t win_packets;
    /* Parts of the work and of the lateness, window maxima (see bt_stream.c):
     * timer: deadline to the timer callback; read: pipe read; enc: encoding;
     * alloc: stack buffer allocation; send: esp_a2d_source_audio_data_send(). */
    uint32_t win_timer_late_max_us;
    uint32_t win_read_max_us;
    uint32_t win_enc_max_us;
    uint32_t win_enc_avg_us;
    uint32_t win_alloc_max_us;
    uint32_t win_send_max_us;
    uint32_t stack_free_min;       /* stream task stack high-water mark, octets */

    /* Stack log lines counted by the log tap (bt_source_log_tap_start), since boot */
    uint32_t cong;                 /* L2CAP congestion lines (one per packet held back) */
    uint32_t cong_episodes;        /* runs of congestion lines less than 100 ms apart */
    uint32_t cong_episode_max;     /* longest run in lines, since the last get_stats(.., true) */
    uint32_t txq_overflow;         /* stack queue full when sending (same events as send_fail_full) */
    uint32_t media_drop;           /* media packets the stack dropped */
    uint32_t bt_log_errors;        /* other warning/error lines with a BT_ tag */

    /* connection manager, since boot */
    uint32_t connects;
    uint32_t disconnects;
    uint32_t connect_attempts;
} bt_source_stats_t;

#define BT_SOURCE_LATE_US 2000u

/* Upper edges of the lateness histogram bins in microseconds; the last bin is open. */
extern const uint32_t bt_source_late_hist_edges_us[BT_SOURCE_LATE_HIST_BINS - 1];

void bt_source_get_stats(bt_source_stats_t *st, bool reset_window);

/*
 * Count the stack's log-only reports (congestion, transmit queue overflow,
 * dropped media packets) by wrapping the log output function; the counts
 * appear in bt_source_stats_t. Quiet suppresses the two lines that repeat
 * once per packet while the link is at its limit (congestion, queue
 * overflow): printing them delays the stack's task and the stream task.
 * Call once, after any other esp_log_set_vprintf() hook was installed.
 */
void bt_source_log_tap_start(bool quiet);
void bt_source_log_set_quiet(bool quiet);
bool bt_source_log_quiet(void);

/*
 * How the stream task is woken at its deadlines: from the esp_timer task
 * (false; it runs on core 0 below the radio tasks' priority, so radio
 * activity delays it) or from the timer interrupt (true; needs
 * CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD, otherwise ignored).
 * Takes effect at the next deadline.
 */
void bt_source_set_timer_isr(bool isr);
bool bt_source_timer_isr(void);

/*
 * Coexistence preference applied while the A2DP stream runs (outside
 * streaming it is balanced). Default BT_SOURCE_COEX_BALANCE, the ESP-IDF
 * default; the others shift air time between Wi-Fi and the audio link
 * (diagnostics). Takes effect at once while streaming.
 */
typedef enum {
    BT_SOURCE_COEX_BT = 0,
    BT_SOURCE_COEX_BALANCE,
    BT_SOURCE_COEX_WIFI,
} bt_source_coex_pref_t;

void bt_source_set_coex_pref(bt_source_coex_pref_t pref);
bt_source_coex_pref_t bt_source_coex_pref(void);

/*
 * Radio settings of the audio link (see bt_link.c).
 *   tx_power_min/max  BR/EDR transmit power levels (esp_power_level_t,
 *                     0 = -12 dBm .. 7 = +9 dBm); -1 leaves the controller
 *                     default. Applied at once; a running link follows
 *                     through the controller's power control.
 *   acl_pkt_types     HCI packet type mask for the link (ESP_BT_ACL_*);
 *                     0 = everything both controllers support (stack
 *                     default). Applied to the running link and every new one.
 *   afh_bad_first/last  Bluetooth channels (0..78, 2402 + n MHz) marked bad
 *                     in the AFH host classification; first > last = none.
 *   master            ask for the master role on the link (role switch) when
 *                     it comes up, and again a few times while it stays
 *                     slave. On by default: as slave, the speaker schedules
 *                     the link without knowing when coexistence gives this
 *                     device's radio to Wi-Fi, and the audio link loses
 *                     air time to retransmissions.
 */
typedef struct {
    int8_t   tx_power_min;
    int8_t   tx_power_max;
    uint16_t acl_pkt_types;
    uint8_t  afh_bad_first;
    uint8_t  afh_bad_last;
    bool     master;
} bt_source_link_cfg_t;

#define BT_SOURCE_LINK_CFG_DEFAULT() { -1, -1, 0, 1, 0, true }

esp_err_t bt_source_set_link_cfg(const bt_source_link_cfg_t *cfg);
void bt_source_get_link_cfg(bt_source_link_cfg_t *cfg);

typedef struct {
    uint8_t  role;                 /* 0 master, 1 slave, 0xff unknown */
    uint16_t pkt_types;            /* last mask the stack set on request; 0 unknown */
    int8_t   tx_power_min;
    int8_t   tx_power_max;
} bt_source_link_info_t;

void bt_source_get_link_info(bt_source_link_info_t *info);

/* Log role, packet types, features and power of the current link. */
esp_err_t bt_source_log_link(void);

const char *bt_source_state_name(bt_source_state_t s);
const char *bt_source_codec_name(bt_source_codec_t c);
const char *bt_source_codec_pref_name(bt_source_codec_pref_t p);

#ifdef __cplusplus
}
#endif

#endif /* BT_SOURCE_H */
