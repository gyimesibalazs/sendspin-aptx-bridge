/*
 * sendspin_player: the bridge's Sendspin player. Music Assistant (or any
 * Sendspin server) connects to it over Wi-Fi; the decoded PCM goes into the
 * audio_pipe that bt_source streams to the speaker. C façade over the
 * sendspin-cpp library (C++); nothing of the library shows through here.
 *
 * What it does
 *   - Advertises itself with mDNS (_sendspin._tcp, TXT path=/sendspin and
 *     name=<player name>) and accepts the server's WebSocket connection on
 *     port 8928.
 *   - Player role: stereo at the pipe's rate and sample width (the "rate"
 *     and "bits" settings, as the application created the pipe), the rate
 *     the A2DP link carries, so nothing is resampled. The codec list comes
 *     from the "transport" setting: auto = FLAC then PCM, flac, pcm. A
 *     24-bit pipe offers the same codecs at 16 bits after the 24-bit ones,
 *     for a server that cannot produce 24 bits; the pipe widens them. The
 *     server takes the first entry it can produce; the format it announces
 *     is logged at each stream start and shown in the statistics.
 *   - Controller role: the speaker's play/pause/next/previous/stop buttons
 *     become commands to the server.
 *   - Volume and mute from the server: AVRCP absolute volume on the speaker
 *     when it has it, otherwise a software gain in the pipe. Speaker-side
 *     volume changes are reported back to the server. The volume is stored
 *     a few seconds after it settles (and not while a stream plays, see
 *     below) and restored at start.
 *   - Pairing records and the client identity are kept in their own NVS
 *     namespace ("sendspin"), apart from the bridge settings, so a settings
 *     factory reset keeps the pairing.
 *
 * Threads
 *   - One task of its own (the library's "main loop"): creates, starts and
 *     restarts the client, runs all library callbacks except the audio
 *     output, and every call that the library restricts to its main loop.
 *     Everything else in this header only posts to that task or reads
 *     snapshots, so it may be called from any task.
 *   - The library's own threads: SsSync (decode and audio output, priority
 *     6), SsProto (protocol, priority 5) and the HTTP server (priority 5).
 *     SsSync and SsProto take their core from
 *     CONFIG_PTHREAD_TASK_CORE_DEFAULT; this project leaves them unpinned
 *     (CONFIG_PTHREAD_DEFAULT_CORE_NO_AFFINITY=y): on core 0 alone they
 *     saturate it together with both radio stacks, on core 1 alone together
 *     with the stream task and its encoder; unpinned they use the time
 *     either core leaves (the stream task has the higher priority and
 *     preempts them). The HTTP server task is unpinned by the library itself.
 *   - bt_source's stream task calls the progress callback this component
 *     installs; it only does atomic arithmetic and a short library call.
 *
 * Audio accounting (why the numbers must add up)
 *   The library counts every frame its output accepted as queued until the
 *   output reports it played (notify_audio_played). Its playback position
 *   is "finish time of the last report + duration still queued"; a frame
 *   accepted and never reported shifts that estimate late for the rest of
 *   the stream, and the library then drops or stretches audio to chase a
 *   wrong position. So every frame is reported exactly once:
 *   - Frames that bt_source takes from the pipe and sends are reported from
 *     its progress callback, with the time the last of them finishes
 *     playing at the speaker's input.
 *   - Frames still owed when the speaker link goes away (pipe contents and
 *     a packet the stream task had prepared but never sent) are reported as
 *     played at that moment.
 *   - While the link is down, audio is discarded at real-time pace and
 *     reported as played, so the library and the server keep their
 *     timeline and nothing stalls. The same applies to a write in a format
 *     the pipe cannot take (another rate or channel count; never
 *     advertised; defensive).
 *   - At the end of a stream (stop, pause, a server taking the player role
 *     away) the library has already dropped its own count; the pipe is
 *     flushed and nothing is reported for it.
 *
 * Delay and latency: which knob aligns rooms
 *   Audio passes three buffers after the library hands it over:
 *     1. the PCM pipe (the "ring" setting, ms),
 *     2. one encoded packet bt_source prepares ahead (one packet interval,
 *        a few ms to about 25 ms),
 *     3. the speaker: its Bluetooth receive buffer and its decoder.
 *   The progress timestamps already cover 1 and 2 (they are taken when a
 *   frame is due at the speaker's input), so the library knows about them
 *   without any configuration: fixed_delay_us stays 0. What no timestamp can
 *   see is 3. That is output_delay_ms: the "delay" setting, the same value
 *   Music Assistant shows as the player's output delay and may change; both
 *   ends write the same stored value. The library sends each frame to the
 *   output that much earlier, so that it leaves the speaker on time. To
 *   align this speaker with other rooms: if it sounds late, raise "delay";
 *   if it sounds early, lower it (0 is the floor: a bridge that is early
 *   even at 0 needs the other rooms delayed instead).
 *   required_lead_time_ms (startup lead asked of the server) is the
 *   library's own pipeline allowance plus the pipe depth plus one packet,
 *   because the server's audio must reach the speaker input through 1 and 2
 *   before its timestamp.
 *
 * Speaker availability
 *   While the speaker link is down the player keeps accepting and discards
 *   audio (see above). After the link has been down for
 *   SENDSPIN_PLAYER_UNAVAILABLE_AFTER_S the player reports itself
 *   unavailable to the server (the protocol's only notion for "cannot play
 *   now"): the server moves it to a stopped group of its own and stops
 *   offering it for playback. It reports available again as soon as the
 *   link is back; regrouping is then up to the user.
 *
 * Stream start and end
 *   A stream start wants the A2DP stream (bt_source_stream_start). A stream
 *   end flushes the pipe and stops the A2DP stream only after
 *   SENDSPIN_PLAYER_LINGER_MS: a skip, a seek that the server handles as a
 *   new stream, or a quick pause/resume then does not suspend and restart
 *   the A2DP stream (several hundred ms of start-up on the speaker each
 *   time, and some speakers re-buffer or play a prompt). The cost is
 *   encoding silence for that long.
 *
 * Pairing and access (secure by default)
 *   Only servers that hold a pairing record may play ("sendspin_guest off").
 *   Pairing needs nothing but the serial console:
 *     1. "sendspin token" prints the pairing token (SP:...).
 *     2. In Music Assistant, add the player and choose "Enter the pairing
 *        token"; paste the token.
 *   "sendspin_guest on" (set sendspin_guest on, or "sendspin guest on")
 *   lets servers without a record play as well (Music Assistant approves
 *   such guests automatically); it is stored in the bridge settings and is
 *   off again after a factory reset. "sendspin unpair confirm" forgets every
 *   pairing record and the pairing token (a new token is generated), keeps
 *   the client identity, and reboots.
 *
 * Settings that need a client restart
 *   The audio formats, the player name and the buffer size are part of the
 *   client's hello message and of its construction, and the library has no
 *   way to change them on a running client. A change of "transport",
 *   "name" or "sendspin_buf" therefore stops the client, builds a new one
 *   and starts it (the library supports stop()/start() cycles; the identity
 *   and pairing records come back from NVS). A running stream ends; the
 *   server reconnects within seconds. A change of "ring" changes the pipe
 *   and applies after a reboot. A change of "rate" or "bits" makes the
 *   application create a new pipe and hand it over
 *   (sendspin_player_set_pipe()), which restarts the client the same way.
 *
 * Memory
 *   With PSRAM: the library's audio buffer (sendspin_buf, default about
 *   1 MB; the ring the library allocates is somewhat larger), its inbound
 *   ring, Noise buffers and decode buffer are placed in PSRAM; the stacks
 *   of SsSync, SsProto and the HTTP server stay internal unless
 *   CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM is set, in which case SsProto
 *   and the HTTP server move to PSRAM (they never write flash, and their
 *   work is not timing critical). Without PSRAM (detected at run time):
 *   a 32 KiB audio buffer and a correspondingly smaller min_buffer_ms; all
 *   of it is internal RAM.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "audio_pipe.h"
#include "bt_source.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SENDSPIN_PLAYER_LINGER_MS           10000
#define SENDSPIN_PLAYER_UNAVAILABLE_AFTER_S 60
/* Volume is stored this long after the last change, outside streams. */
#define SENDSPIN_PLAYER_VOLUME_SAVE_MS      5000

typedef struct {
    audio_pipe_t *pipe;            /* PCM ring that bt_source reads (bt_source_set_pipe) */
    uint32_t pipe_ms;              /* its depth in ms, as created */
    const char *software_version;  /* reported in client/hello; NULL omits it */
    int task_core;                 /* core of the player task */
    unsigned task_priority;        /* below the library's threads (5, 6) */
    uint32_t task_stack;           /* bytes; client start (key generation) and NVS run here */
} sendspin_player_config_t;

#define SENDSPIN_PLAYER_CONFIG_DEFAULT() { \
    .pipe = NULL,                          \
    .pipe_ms = 200,                        \
    .software_version = NULL,              \
    .task_core = 0,                        \
    .task_priority = 4,                    \
    .task_stack = 8192,                    \
}

/*
 * Starts mDNS, the player task and the Sendspin client. Requires cfg_init(),
 * the default event loop, wifi_start_sta() (for the station netif mDNS
 * binds to) and bt_source_init(). Installs bt_source's progress callback,
 * registers the "sendspin" console command and a status provider, and
 * listens for setting changes (delay, transport, name, sendspin_buf,
 * sendspin_guest). Call once.
 */
esp_err_t sendspin_player_start(const sendspin_player_config_t *cfg);

/*
 * Forward every bt_source event here (from the application's bt_source
 * event callback). Uses: link state (audio output, availability), remote
 * and absolute volume, buttons. Never blocks.
 */
void sendspin_player_bt_event(const bt_source_event_t *evt);

typedef struct {
    bool running;            /* client started */
    bool connected;          /* a server connection is admitted */
    bool paired;             /* ... and it is a paired session */
    bool time_synced;
    bool streaming;          /* the library has a stream active */
    bool available;          /* as reported to the server */
    bool guest;              /* unpaired access enabled */
    bool discarding;         /* audio is being discarded (no speaker link) */
    uint8_t volume;          /* 0..100 */
    bool muted;
    uint16_t output_delay_ms;
    int32_t sync_error_us;   /* time filter error estimate, last reported */
    uint32_t buffer_bytes;   /* audio_buffer_capacity in use */
    uint32_t client_starts;  /* client (re)starts since boot */
    uint32_t stream_starts;
    uint32_t stream_ends;
    uint64_t frames_written;    /* accepted into the pipe */
    uint64_t frames_reported;   /* reported played from the Bluetooth progress */
    uint64_t frames_forced;     /* owed frames reported played when the link went away */
    uint64_t frames_discarded;  /* discarded and reported (no link, foreign format) */
    uint64_t frames_flushed;    /* dropped at stream end (the library dropped its count too) */
    uint32_t short_writes;      /* pipe writes that timed out before taking everything */
    uint32_t commands_sent;     /* controller commands from speaker buttons */
    uint32_t task_stack_free;   /* player task stack high-water mark, bytes */
    uint32_t pipe_rate;         /* format of the pipe = the formats offered */
    uint8_t pipe_bits;
    uint8_t stream_codec;       /* what the server announced for the current or last stream: */
    uint32_t stream_rate;       /* codec (sendspin_player_codec_name()), rate, bit depth; 0 none yet */
    uint8_t stream_bits;
} sendspin_player_stats_t;

void sendspin_player_get_stats(sendspin_player_stats_t *st);

/* "flac", "pcm", "opus" or "none" for sendspin_player_stats_t.stream_codec. */
const char *sendspin_player_codec_name(uint8_t codec);

/*
 * Replace the pipe (a new rate or sample width): the client is stopped,
 * the player switches to the new pipe (gain and mute carried over) and a
 * new client starts with formats at the new pipe's rate and width. Returns
 * once the old pipe is no longer written. A running stream ends; the server
 * reconnects within seconds and does not always resume playback by itself.
 * Must not be called from the player task or a bt_source event callback.
 */
esp_err_t sendspin_player_set_pipe(audio_pipe_t *pipe, uint32_t pipe_ms);

#ifdef __cplusplus
}
#endif
