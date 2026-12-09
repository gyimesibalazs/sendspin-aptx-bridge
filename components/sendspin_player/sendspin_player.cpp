// Sendspin player glue; the contract is in include/sendspin_player.h.
//
// Layout of this file:
//   - shared state (atomics read by several tasks; the rest belongs to the
//     player task, the library's "main loop")
//   - audio output: the library's sync task writes into the pipe, bt_source's
//     stream task reports progress, both meet in one counter of owed frames
//   - library listeners and providers
//   - the player task: client lifecycle, messages from other tasks, timers
//   - mDNS, console, status, public functions

#include "sendspin_player.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "cfg_console.h"
#include "cfg_settings.h"
#include "cfg_wifi.h"
#include "sendspin/client.h"
#include "sendspin/controller_role.h"
#include "sendspin/persistence_keys.h"
#include "sendspin/player_role.h"

namespace {

using namespace sendspin;

constexpr const char *TAG = "sendspin";

constexpr uint32_t LOOP_MS = 10;
// After the A2DP stream was requested (or the link came up) the speaker gets
// this long to start streaming before audio is discarded instead of queued.
constexpr int64_t START_GRACE_US = 3000000;
// A speaker answers an absolute-volume command with a volume notification;
// notifications this soon after our own command are taken as that answer.
constexpr int64_t VOLUME_ECHO_US = 1500000;
constexpr uint8_t VOLUME_STEP = 5;
constexpr int64_t RESTART_RETRY_US = 5000000;
// Audio buffer without PSRAM (internal RAM). With PSRAM the library default.
constexpr size_t BUFFER_NO_PSRAM = 32 * 1024;
// The library holds one admitted connection plus two still in their
// handshake, and needs one socket more to turn a surplus server away with a
// goodbye; with fewer sockets a server that reconnects while its old
// connection is still open waits unanswered in the TCP backlog. A socket
// costs memory only while a connection is open.
constexpr uint8_t MAX_CONNECTIONS = 4;
// Each record costs internal RAM in the library; a home has one server.
constexpr size_t MAX_PAIRING_RECORDS = 4;
// One packet bt_source prepares ahead (aptX/SBC plans stay below this).
constexpr uint32_t PACKET_AHEAD_MS = 25;

constexpr const char *NVS_NS = "sendspin";
constexpr const char *SERVICE_TYPE = "_sendspin";
constexpr const char *SERVICE_PROTO = "_tcp";

enum class Msg : uint8_t {
    BT_STATE,
    BT_REMOTE_VOLUME,
    BT_ABS_VOLUME,
    BT_BUTTON,
    CFG_CHANGED,
    WIFI_UP,
    UNPAIR,
    RESTART,
    SET_PIPE,
};

struct Message {
    Msg msg;
    uint32_t arg;
};

// --- Shared state -----------------------------------------------------------

sendspin_player_config_t s_cfg;
QueueHandle_t s_queue;
nvs_handle_t s_nvs;
bool s_nvs_ok;
bool s_psram;

// Library notify target: set and cleared by the player task around client
// construction and destruction; the in-flight count lets the player task wait
// until no other task is inside notify_audio_played() before destroying the
// role.
std::atomic<PlayerRole *> s_notify_target{nullptr};
std::atomic<int> s_notify_inflight{0};

// Speaker link, written from bt_source events.
std::atomic<int> s_link_state{BT_SOURCE_STATE_IDLE};
std::atomic<int64_t> s_link_since_us{0};      // last state change
std::atomic<int64_t> s_stream_wanted_us{0};   // last bt_source_stream_start()

// Frames accepted into the pipe and not yet reported to the library.
std::atomic<uint32_t> s_owed{0};

// Sync task (audio output) state. s_virt_end_us is reset by the player task
// at stream end, while the sync task is outside the stream.
std::atomic<bool> s_discarding{false};
std::atomic<int64_t> s_virt_end_us{0};
uint64_t s_virt_rem;

// Format of the pipe, read by the sync task (audio output) and the stats.
// Written by the player task only while no client exists.
std::atomic<uint32_t> s_rate{AUDIO_PIPE_RATE};
std::atomic<uint8_t> s_bits{16};

// Pipe replacement (sendspin_player_set_pipe), answered by the player task.
SemaphoreHandle_t s_pipe_done;
audio_pipe_t *s_new_pipe;
uint32_t s_new_pipe_ms;

// The format the server announced for the current or last stream (stats).
std::atomic<uint8_t> s_fmt_codec{0};   // 0 none, 1 FLAC, 2 PCM, 3 Opus
std::atomic<uint32_t> s_fmt_rate{0};
std::atomic<uint8_t> s_fmt_bits{0};
bool s_fmt_logged;                       // player task

// Statistics.
std::atomic<uint64_t> s_frames_written{0};
std::atomic<uint64_t> s_frames_reported{0};
std::atomic<uint64_t> s_frames_forced{0};
std::atomic<uint64_t> s_frames_discarded{0};
std::atomic<uint64_t> s_frames_flushed{0};
std::atomic<uint32_t> s_short_writes{0};
std::atomic<uint32_t> s_commands_sent{0};
std::atomic<uint32_t> s_stream_starts{0};
std::atomic<uint32_t> s_stream_ends{0};
std::atomic<uint32_t> s_client_starts{0};
std::atomic<int32_t> s_sync_error_us{0};

// Snapshots the player task refreshes for other tasks.
std::atomic<bool> s_running{false};
std::atomic<bool> s_connected{false};
std::atomic<bool> s_paired{false};
std::atomic<bool> s_time_synced{false};
std::atomic<bool> s_lib_stream{false};
std::atomic<bool> s_available{true};
std::atomic<uint8_t> s_volume{50};
std::atomic<bool> s_muted{false};
std::atomic<uint16_t> s_delay_ms{0};
std::atomic<uint32_t> s_buffer_bytes{0};
std::atomic<bool> s_group_playing{false};
TaskHandle_t s_task;

// Pairing token, cached after each client start (client_pairing_token() is
// main loop only). Not NUL-terminated in the library; stored with a NUL here.
portMUX_TYPE s_token_mux = portMUX_INITIALIZER_UNLOCKED;
char s_token[SendspinClient::PAIRING_TOKEN_LENGTH + 1];
bool s_token_valid;

// Unpair request from the console, answered by the player task.
SemaphoreHandle_t s_unpair_done;
std::atomic<esp_err_t> s_unpair_result{ESP_OK};

// --- Player task state (main loop only) -------------------------------------

struct Loop {
    std::unique_ptr<SendspinClient> client;
    PlayerRole *player = nullptr;
    ControllerRole *controller = nullptr;
    int64_t retry_at_us = 0;
    int64_t linger_until_us = 0;
    int64_t link_down_since_us = 0;
    bool available = true;
    bool abs_volume = false;
    uint8_t volume = 50;
    int64_t volume_sent_us = INT64_MIN / 2;
    bool volume_dirty = false;
    int64_t volume_save_at_us = 0;
};
Loop s_loop;

int64_t now_us()
{
    return esp_timer_get_time();
}

// --- Audio output -----------------------------------------------------------

void notify_played(uint32_t frames, int64_t finish_us)
{
    s_notify_inflight.fetch_add(1);
    PlayerRole *p = s_notify_target.load();
    if (p != nullptr && frames > 0) {
        p->notify_audio_played(frames, finish_us);
    }
    s_notify_inflight.fetch_sub(1);
}

// bt_source stream task: a packet with `real` pipe frames was sent; the last
// of them finishes at finish_us. Only frames still owed are reported: after
// a stream end or a forced report the count is zero, and the packet that was
// prepared before that point reports nothing.
void on_progress(uint32_t real, int64_t finish_us, void *ctx)
{
    (void)ctx;
    uint32_t owed = s_owed.load();
    uint32_t take = 0;
    do {
        take = std::min(owed, real);
    } while (take != 0 && !s_owed.compare_exchange_weak(owed, owed - take));
    if (take == 0) {
        return;
    }
    s_frames_reported.fetch_add(take);
    notify_played(take, finish_us);
}

// Audio reaches the speaker only in STREAMING, or soon after the link came
// up or the stream was requested (the A2DP start takes a moment; the pipe
// holds what arrives meanwhile).
bool link_usable()
{
    int st = s_link_state.load();
    if (st == BT_SOURCE_STATE_STREAMING) {
        return true;
    }
    if (st != BT_SOURCE_STATE_CONNECTED) {
        return false;
    }
    int64_t since = std::max(s_link_since_us.load(), s_stream_wanted_us.load());
    return now_us() - since < START_GRACE_US;
}

// Sync task: the speaker cannot take audio. Everything owed (the pipe and a
// packet the stream task may have prepared but not sent) is reported as
// played now, so the library's count of queued audio returns to zero.
void enter_discard()
{
    s_discarding.store(true);
    audio_pipe_flush(s_cfg.pipe);
    uint32_t owed = s_owed.exchange(0);
    if (owed != 0) {
        s_frames_forced.fetch_add(owed);
        notify_played(owed, now_us());
    }
    ESP_LOGW(TAG, "speaker not streaming: audio is discarded and reported as played");
}

// Sync task: accept frames without playing them, at the pace they would play,
// keeping at most one pipe depth ahead of real time (as the pipe would), and
// report them played at the end of a virtual timeline.
size_t discard(size_t frames, uint32_t rate, uint32_t timeout_ms)
{
    int64_t now = now_us();
    int64_t end = std::max(s_virt_end_us.load(), now);
    int64_t ahead = end - now;
    int64_t limit = (int64_t)s_cfg.pipe_ms * 1000;
    if (ahead > limit) {
        int64_t wait_us = ahead - limit;
        if (wait_us > (int64_t)timeout_ms * 1000) {
            if (timeout_ms != 0) {
                vTaskDelay(pdMS_TO_TICKS(timeout_ms));
            }
            return 0;
        }
        vTaskDelay(pdMS_TO_TICKS((uint32_t)((wait_us + 999) / 1000)));
        now = now_us();
        end = std::max(s_virt_end_us.load(), now);
    }
    uint64_t num = (uint64_t)frames * 1000000u + s_virt_rem;
    end += (int64_t)(num / rate);
    s_virt_rem = num % rate;
    s_virt_end_us.store(end);
    s_frames_discarded.fetch_add(frames);
    notify_played((uint32_t)frames, end);
    return frames;
}

// The decode thread (priority 6, unpinned) runs without blocking for as
// long as the pipe has room: when a stream starts, the server sends its
// buffer ahead in a burst and the thread decodes all of it back to back.
// Together with the radio stacks and the stream task that leaves neither
// core's idle task any time for seconds, and the task watchdog resets the
// device. A write that did not block for a while gives up one tick.
void yield_if_busy(int64_t write_start_us)
{
    static int64_t s_last_rest_us;
    const int64_t now = esp_timer_get_time();
    if (now - write_start_us >= 1000 || s_last_rest_us == 0) {
        s_last_rest_us = now;  // the write waited: the thread rested
    } else if (now - s_last_rest_us >= 50000) {
        vTaskDelay(1);
        s_last_rest_us = esp_timer_get_time();
    }
}

size_t audio_output(std::span<const uint8_t> pcm, const AudioFormat &fmt, uint32_t timeout_ms)
{
    const uint32_t frame_bytes = (uint32_t)fmt.channels * (fmt.bits_per_sample / 8u);
    if (frame_bytes == 0 || fmt.sample_rate == 0) {
        return 0;
    }
    const size_t frames = pcm.size() / frame_bytes;
    const uint32_t rate = s_rate.load();
    // 16- and 24-bit samples both go into the pipe, which converts them to
    // its own width (the 16-bit fallback formats of a 24-bit pipe).
    const bool native = fmt.sample_rate == rate && fmt.channels == AUDIO_PIPE_CHANNELS &&
                        (fmt.bits_per_sample == 16 || fmt.bits_per_sample == 24);
    if (!native) {
        // Only the pipe's rate, stereo, 16 or 24 bits are advertised;
        // anything else cannot go to the pipe (nothing resamples), and it is
        // accounted like audio without a speaker.
        return discard(frames, fmt.sample_rate, timeout_ms) * frame_bytes;
    }
    if (!link_usable()) {
        if (!s_discarding.load()) {
            enter_discard();
        }
        return discard(frames, rate, timeout_ms) * frame_bytes;
    }
    if (s_discarding.exchange(false)) {
        ESP_LOGI(TAG, "speaker streaming again: audio goes to the speaker");
    }
    const int64_t t0 = esp_timer_get_time();
    const audio_pipe_src_t src = fmt.bits_per_sample == 24 ? AUDIO_PIPE_SRC_S24_PACKED : AUDIO_PIPE_SRC_S16;
    size_t n = audio_pipe_write_fmt(s_cfg.pipe, pcm.data(), src, frames, timeout_ms);
    // Counted before anything can report it: bt_source only reads what the
    // pipe already holds, and reports after it has read.
    s_owed.fetch_add((uint32_t)n);
    s_frames_written.fetch_add(n);
    if (n < frames) {
        s_short_writes.fetch_add(1);
    }
    yield_if_busy(t0);
    return n * frame_bytes;
}

// --- Volume (player task) ---------------------------------------------------

uint32_t gain_for(uint8_t volume)
{
    // roles/player/v1.md: amplitude = (volume / 100) ^ 1.5
    double a = std::pow((double)volume / 100.0, 1.5);
    return (uint32_t)(a * (double)AUDIO_PIPE_GAIN_UNITY + 0.5);
}

void schedule_volume_save()
{
    s_loop.volume_dirty = true;
    s_loop.volume_save_at_us = now_us() + (int64_t)SENDSPIN_PLAYER_VOLUME_SAVE_MS * 1000;
}

// Applies a volume chosen on this side (server, restore, local step): the
// speaker's absolute volume when it has one, the pipe gain otherwise.
void apply_volume(uint8_t v)
{
    s_loop.volume = v;
    s_volume.store(v);
    esp_err_t err = bt_source_set_volume(v);
    if (err == ESP_OK) {
        audio_pipe_set_gain(s_cfg.pipe, AUDIO_PIPE_GAIN_UNITY);
        s_loop.volume_sent_us = now_us();
    } else {
        audio_pipe_set_gain(s_cfg.pipe, gain_for(v));
    }
}

// --- Persistence provider -----------------------------------------------------

// Pairing material in NVS namespace "sendspin", one blob per library key,
// written through (each write commits). The output delay is not stored here:
// it is the bridge's "delay" setting, so the console, the server and the
// library share one value.
class NvsStore final : public SendspinPersistenceProvider {
public:
    std::optional<size_t> read_blob(std::string_view key, std::span<uint8_t> out) override
    {
        if (key == persistence_keys::OUTPUT_DELAY) {
            if (out.size() < persistence_keys::OUTPUT_DELAY_SIZE) {
                return std::nullopt;
            }
            uint16_t v = (uint16_t)cfg_get_output_delay_ms();
            std::memcpy(out.data(), &v, sizeof(v));
            return sizeof(v);
        }
        char k[NVS_KEY_NAME_MAX_SIZE];
        if (!s_nvs_ok || !copy_key(key, k)) {
            return std::nullopt;
        }
        size_t len = 0;
        if (nvs_get_blob(s_nvs, k, nullptr, &len) != ESP_OK || len > out.size()) {
            return std::nullopt;
        }
        if (nvs_get_blob(s_nvs, k, out.data(), &len) != ESP_OK) {
            return std::nullopt;
        }
        return len;
    }

    bool write_blob(std::string_view key, std::span<const uint8_t> data) override
    {
        if (key == persistence_keys::OUTPUT_DELAY) {
            if (data.size() != persistence_keys::OUTPUT_DELAY_SIZE) {
                return false;
            }
            uint16_t v;
            std::memcpy(&v, data.data(), sizeof(v));
            return cfg_set_output_delay_ms(v) == ESP_OK;
        }
        char k[NVS_KEY_NAME_MAX_SIZE];
        if (!s_nvs_ok || !copy_key(key, k)) {
            return false;
        }
        esp_err_t err = nvs_set_blob(s_nvs, k, data.data(), data.size());
        if (err == ESP_OK) {
            err = nvs_commit(s_nvs);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "storing %s: %s", k, esp_err_to_name(err));
        }
        return err == ESP_OK;
    }

    bool commit() override
    {
        return s_nvs_ok && nvs_commit(s_nvs) == ESP_OK;
    }

private:
    static bool copy_key(std::string_view key, char (&out)[NVS_KEY_NAME_MAX_SIZE])
    {
        if (key.empty() || key.size() >= sizeof(out)) {
            return false;
        }
        key.copy(out, key.size());
        out[key.size()] = '\0';
        return true;
    }
};

NvsStore s_store;

// --- Listeners ----------------------------------------------------------------

void send_controller(SendspinControllerCommand c);

class Glue final : public SendspinClientListener,
                   public PlayerRoleListener,
                   public ControllerRoleListener,
                   public SendspinNetworkProvider {
public:
    // Network provider (main loop)
    bool is_network_ready() override
    {
        return wifi_is_ready();
    }

    // Client listener (main loop)
    void on_group_state(const GroupState &g) override
    {
        if (g.playback_state.has_value()) {
            s_group_playing.store(*g.playback_state == SendspinPlaybackState::PLAYING);
        }
    }

    void on_time_sync_updated(float error) override
    {
        s_sync_error_us.store((int32_t)error);
    }

    void on_request_high_performance() override
    {
        wifi_set_high_performance(true);
    }

    void on_release_high_performance() override
    {
        wifi_set_high_performance(false);
    }

    void on_pairing_attempt(std::string_view server_id) override
    {
        ESP_LOGI(TAG, "pairing attempt from server %.*s", (int)server_id.size(), server_id.data());
    }

    void on_paired(std::string_view server_id) override
    {
        ESP_LOGI(TAG, "paired with server %.*s", (int)server_id.size(), server_id.data());
    }

    void on_pairing_aborted(std::string_view server_id, SendspinPairAbortReason reason) override
    {
        ESP_LOGW(TAG, "pairing with server %.*s aborted (reason %u)", (int)server_id.size(), server_id.data(),
                 (unsigned)reason);
    }

    // Player listener: sync task
    size_t on_audio_output(std::span<const uint8_t> pcm, const AudioFormat &format, uint32_t timeout_ms) override
    {
        return audio_output(pcm, format, timeout_ms);
    }

    // Player listener: main loop
    void on_stream_start() override
    {
        s_fmt_logged = false;
        s_stream_starts.fetch_add(1);
        s_lib_stream.store(true);
        s_loop.linger_until_us = 0;
        s_stream_wanted_us.store(now_us());
        bt_source_stream_start();
    }

    void on_stream_end() override
    {
        // The sync task has left the stream and the library has dropped its
        // count of queued frames: what the pipe still holds belongs to no
        // stream and is neither played nor reported.
        s_stream_ends.fetch_add(1);
        s_lib_stream.store(false);
        s_frames_flushed.fetch_add(audio_pipe_flush(s_cfg.pipe));
        s_owed.store(0);
        s_virt_end_us.store(0);
        s_loop.linger_until_us = now_us() + (int64_t)SENDSPIN_PLAYER_LINGER_MS * 1000;
    }

    void on_volume_changed(uint8_t volume) override
    {
        apply_volume(volume);
        schedule_volume_save();
    }

    void on_mute_changed(bool muted) override
    {
        s_muted.store(muted);
        audio_pipe_set_mute(s_cfg.pipe, muted);
    }

    void on_output_delay_changed(uint16_t delay_ms) override
    {
        // Already stored through the persistence provider; repeating it is
        // free (an unchanged setting is not written).
        cfg_set_output_delay_ms(delay_ms);
        s_delay_ms.store(delay_ms);
        ESP_LOGI(TAG, "output delay set by the server: %u ms", delay_ms);
    }

    // Controller listener: main loop
    void on_controller_state_clear() override {}
};

Glue s_glue;

void send_controller(SendspinControllerCommand c)
{
    ControllerRole *ctl = s_loop.controller;
    if (ctl == nullptr) {
        return;
    }
    const auto &supported = ctl->get_controller_state().supported_commands;
    if (std::find(supported.begin(), supported.end(), c) == supported.end()) {
        // Not offered by the server right now (or no server): nothing to do.
        ESP_LOGD(TAG, "controller command %u not supported now", (unsigned)c);
        return;
    }
    if (ctl->send_command({.command = c})) {
        s_commands_sent.fetch_add(1);
    }
}

bool command_supported(SendspinControllerCommand c)
{
    ControllerRole *ctl = s_loop.controller;
    if (ctl == nullptr) {
        return false;
    }
    const auto &supported = ctl->get_controller_state().supported_commands;
    return std::find(supported.begin(), supported.end(), c) != supported.end();
}

// --- Client lifecycle (player task) ---------------------------------------------

size_t buffer_capacity()
{
    uint32_t kb = cfg_get_sendspin_buf_kb();
    if (kb != 0) {
        return (size_t)kb * 1024u;
    }
    return s_psram ? PlayerRoleConfig::DEFAULT_AUDIO_BUFFER_CAPACITY : BUFFER_NO_PSRAM;
}

// Worst-case bytes per ms of any advertised format: PCM at the pipe's rate
// and width (24-bit samples travel as 3 octets).
uint32_t max_bytes_per_ms()
{
    uint32_t sample_bytes = s_bits.load() == 24 ? 3u : 2u;
    return (s_rate.load() * AUDIO_PIPE_CHANNELS * sample_bytes + 999u) / 1000u;
}

// min_buffer_ms must fit the advertised share of the buffer (two thirds) at
// the highest bitrate offered; a quarter is left as margin.
uint16_t min_buffer_ms(size_t capacity)
{
    size_t share = capacity * 2 / 3;
    size_t fit_ms = share / max_bytes_per_ms() * 3 / 4;
    return (uint16_t)std::clamp<size_t>(fit_ms, 100, PlayerRoleConfig::DEFAULT_MIN_BUFFER_MS);
}

void destroy_client()
{
    if (!s_loop.client) {
        return;
    }
    s_notify_target.store(nullptr);
    while (s_notify_inflight.load() != 0) {
        vTaskDelay(1);
    }
    s_loop.client->stop();
    s_loop.client.reset();
    s_loop.player = nullptr;
    s_loop.controller = nullptr;
    s_running.store(false);
    s_connected.store(false);
    s_paired.store(false);
    s_time_synced.store(false);
    s_lib_stream.store(false);
    portENTER_CRITICAL(&s_token_mux);
    s_token_valid = false;
    portEXIT_CRITICAL(&s_token_mux);
}

bool build_client()
{
    char name[CFG_PLAYER_NAME_MAX];
    cfg_get_player_name(name);

    SendspinClientConfig cc;
    cc.name = name;
    cc.product_name = "ESP32 aptX bridge";
    if (s_cfg.software_version != nullptr) {
        cc.software_version = s_cfg.software_version;
    }
    // The pairing token is shown by the device itself (serial console).
    cc.pairing_psk_locations = {"device"};
    cc.max_pairing_records = MAX_PAIRING_RECORDS;
    cc.server_max_connections = MAX_CONNECTIONS;
    cc.inbound_ring_location = MemoryLocation::PREFER_EXTERNAL;
    cc.noise_buffer_location = MemoryLocation::PREFER_EXTERNAL;
    cc.json_arena_size = SendspinClientConfig::DEFAULT_JSON_ARENA_SIZE;
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    // Neither task writes flash (which needs the stack in internal RAM)
    // and neither is timing critical.
    cc.httpd_psram_stack = s_psram;
    cc.protocol_task_psram_stack = s_psram;
#else
    cc.httpd_psram_stack = false;
    cc.protocol_task_psram_stack = false;
#endif

    auto client = std::make_unique<SendspinClient>(std::move(cc));

    // Formats, in the order the server should prefer them (it takes the
    // first one it can produce): the pipe's rate and width first, FLAC
    // before PCM as the transport setting allows; with a 24-bit pipe the
    // same codecs at 16 bits follow as a fallback for a server that cannot
    // produce 24 bits (the pipe widens them). Only the pipe's rate is
    // offered: the speaker link runs at that rate and nothing resamples.
    PlayerRoleConfig pc;
    const uint32_t rate = s_rate.load();
    const uint8_t bits = s_bits.load();
    cfg_transport_t transport = cfg_get_transport();
    auto add = [&pc, rate, transport](uint8_t depth) {
        if (transport != CFG_TRANSPORT_PCM) {
            pc.audio_formats.push_back({SendspinCodecFormat::FLAC, (uint8_t)AUDIO_PIPE_CHANNELS, rate, depth});
        }
        if (transport != CFG_TRANSPORT_FLAC) {
            pc.audio_formats.push_back({SendspinCodecFormat::PCM, (uint8_t)AUDIO_PIPE_CHANNELS, rate, depth});
        }
    };
    add(bits);
    if (bits != 16) {
        add(16);
    }
    size_t capacity = buffer_capacity();
    pc.audio_buffer_capacity = capacity;
    pc.min_buffer_ms = min_buffer_ms(capacity);
    pc.fixed_delay_us = 0;
    pc.initial_output_delay_ms = (uint16_t)cfg_get_output_delay_ms();
    pc.required_lead_time_ms = (uint16_t)(PlayerRoleConfig::pipeline_lead_time_ms(pc.extra_startup_silence_ms) +
                                          s_cfg.pipe_ms + PACKET_AHEAD_MS);
    // The sync task decodes; its stack stays internal for speed.
    pc.psram_stack = false;
    pc.decode_buffer_location = MemoryLocation::PREFER_EXTERNAL;
    pc.priority = PlayerRoleConfig::DEFAULT_SYNC_TASK_PRIORITY;

    PlayerRole &player = client->add_player(std::move(pc));
    player.set_listener(&s_glue);
    player.set_output_delay_adjustable(true);
    player.update_volume(s_loop.volume);
    player.update_muted(s_muted.load());

    ControllerRole &controller = client->add_controller();
    controller.set_listener(&s_glue);

    client->set_listener(&s_glue);
    client->set_network_provider(&s_glue);
    client->set_persistence_provider(&s_store);
    client->set_unpaired_access_enabled(cfg_get_sendspin_guest());
    client->set_available(s_loop.available);

    s_notify_target.store(&player);
    s_owed.store(0);
    if (!client->start()) {
        ESP_LOGE(TAG, "Sendspin client did not start (internal free %u largest %u); retrying in %d s",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (int)(RESTART_RETRY_US / 1000000));
        s_notify_target.store(nullptr);
        while (s_notify_inflight.load() != 0) {
            vTaskDelay(1);
        }
        return false;
    }

    s_loop.player = &player;
    s_loop.controller = &controller;
    s_loop.client = std::move(client);
    s_buffer_bytes.store((uint32_t)capacity);
    s_delay_ms.store(player.get_output_delay_ms());
    s_running.store(true);
    s_client_starts.fetch_add(1);

    auto token = s_loop.client->client_pairing_token();
    portENTER_CRITICAL(&s_token_mux);
    s_token_valid = token.has_value();
    if (token) {
        std::memcpy(s_token, token->data(), token->size());
        s_token[token->size()] = '\0';
    }
    portEXIT_CRITICAL(&s_token_mux);

    const std::string &id = s_loop.client->client_id();
    ESP_LOGI(TAG,
             "client started: \"%s\", id %s, formats %s %u Hz %u-bit%s, buffer %u B, min buffer %u ms, "
             "guest access %s, internal free %u largest %u",
             name, id.c_str(), cfg_transport_name(transport), (unsigned)rate, (unsigned)bits,
             bits != 16 ? " (16-bit fallback)" : "", (unsigned)capacity,
             (unsigned)min_buffer_ms(capacity), cfg_get_sendspin_guest() ? "on" : "off",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return true;
}

void restart_client(const char *why)
{
    ESP_LOGI(TAG, "restarting the Sendspin client (%s)", why);
    destroy_client();
    if (!build_client()) {
        s_loop.retry_at_us = now_us() + RESTART_RETRY_US;
    }
}

// --- mDNS ------------------------------------------------------------------

void mdns_apply_name()
{
    char name[CFG_PLAYER_NAME_MAX];
    char host[CFG_HOSTNAME_MAX];
    cfg_get_player_name(name);
    cfg_get_hostname(host);
    mdns_hostname_set(host);
    mdns_instance_name_set(name);
    mdns_service_instance_name_set(SERVICE_TYPE, SERVICE_PROTO, name);
    mdns_service_txt_item_set(SERVICE_TYPE, SERVICE_PROTO, "name", name);
}

esp_err_t mdns_start()
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        return err;
    }
    char name[CFG_PLAYER_NAME_MAX];
    char host[CFG_HOSTNAME_MAX];
    cfg_get_player_name(name);
    cfg_get_hostname(host);
    mdns_hostname_set(host);
    mdns_instance_name_set(name);
    mdns_txt_item_t txt[] = {
        {"path", "/sendspin"},
        {"name", name},
    };
    return mdns_service_add(name, SERVICE_TYPE, SERVICE_PROTO, SendspinClientConfig::DEFAULT_SERVER_PORT, txt,
                            sizeof(txt) / sizeof(txt[0]));
}

void mdns_announce()
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != nullptr) {
        mdns_netif_action(sta, (mdns_event_actions_t)(MDNS_EVENT_ENABLE_IP4 | MDNS_EVENT_ANNOUNCE_IP4));
    }
}

// --- Unpair ------------------------------------------------------------------------

bool is_pairing_key(const char *key)
{
    return std::strncmp(key, persistence_keys::RECORD_SLOT_PREFIX, std::strlen(persistence_keys::RECORD_SLOT_PREFIX)) ==
               0 ||
           std::strcmp(key, persistence_keys::PAIRING_PSK) == 0 || std::strcmp(key, persistence_keys::LAST_PLAYED) == 0;
}

// Erases every pairing record, their order, the pairing PSK (so the token
// changes) and the last-playback server; keeps the keypair (client id).
esp_err_t erase_pairings()
{
    if (!s_nvs_ok) {
        return ESP_ERR_INVALID_STATE;
    }
    std::vector<std::string> keys;
    nvs_iterator_t it = nullptr;
    esp_err_t err = nvs_entry_find_in_handle(s_nvs, NVS_TYPE_ANY, &it);
    while (err == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (is_pairing_key(info.key)) {
            keys.emplace_back(info.key);
        }
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    for (const auto &k : keys) {
        err = nvs_erase_key(s_nvs, k.c_str());
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
            return err;
        }
    }
    return nvs_commit(s_nvs);
}

// --- Player task ----------------------------------------------------------------

void handle_button(bt_source_button_t b)
{
    switch (b) {
    case BT_SOURCE_BUTTON_PLAY:
    case BT_SOURCE_BUTTON_PAUSE: {
        // Speakers differ in what their play/pause key sends; toggle on the
        // group's state either way.
        bool playing = s_group_playing.load() || s_lib_stream.load();
        if (!playing) {
            send_controller(SendspinControllerCommand::PLAY);
        } else if (command_supported(SendspinControllerCommand::PAUSE)) {
            send_controller(SendspinControllerCommand::PAUSE);
        } else {
            send_controller(SendspinControllerCommand::STOP);
        }
        break;
    }
    case BT_SOURCE_BUTTON_STOP:
        send_controller(SendspinControllerCommand::STOP);
        break;
    case BT_SOURCE_BUTTON_NEXT:
        send_controller(SendspinControllerCommand::NEXT);
        break;
    case BT_SOURCE_BUTTON_PREVIOUS:
        send_controller(SendspinControllerCommand::PREVIOUS);
        break;
    case BT_SOURCE_BUTTON_VOLUME_UP:
    case BT_SOURCE_BUTTON_VOLUME_DOWN: {
        // With absolute volume the speaker changes its own volume and sends
        // a notification; without it the keys step the player volume.
        if (s_loop.abs_volume) {
            break;
        }
        int v = s_loop.volume + (b == BT_SOURCE_BUTTON_VOLUME_UP ? VOLUME_STEP : -(int)VOLUME_STEP);
        v = std::clamp(v, 0, 100);
        apply_volume((uint8_t)v);
        if (s_loop.player != nullptr) {
            s_loop.player->update_volume((uint8_t)v);
        }
        schedule_volume_save();
        break;
    }
    }
}

void handle_remote_volume(uint8_t v)
{
    if (now_us() - s_loop.volume_sent_us < VOLUME_ECHO_US || v == s_loop.volume) {
        return;
    }
    // Changed on the speaker: it applies it itself; tell the server.
    s_loop.volume = v;
    s_volume.store(v);
    audio_pipe_set_gain(s_cfg.pipe, AUDIO_PIPE_GAIN_UNITY);
    if (s_loop.player != nullptr) {
        s_loop.player->update_volume(v);
    }
    schedule_volume_save();
}

void handle_cfg(cfg_key_t key)
{
    switch (key) {
    case CFG_KEY_OUTPUT_DELAY: {
        uint16_t v = (uint16_t)cfg_get_output_delay_ms();
        if (s_loop.player != nullptr && s_loop.player->get_output_delay_ms() != v) {
            s_loop.player->update_output_delay(v);
        }
        s_delay_ms.store(v);
        break;
    }
    case CFG_KEY_PLAYER_NAME:
        mdns_apply_name();
        restart_client("player name changed");
        break;
    case CFG_KEY_TRANSPORT:
        restart_client("transport changed");
        break;
    case CFG_KEY_SENDSPIN_BUF:
        restart_client("buffer size changed");
        break;
    case CFG_KEY_SENDSPIN_GUEST:
        if (s_loop.client) {
            s_loop.client->set_unpaired_access_enabled(cfg_get_sendspin_guest());
        }
        ESP_LOGI(TAG, "unpaired access %s", cfg_get_sendspin_guest() ? "on" : "off");
        break;
    case CFG_KEY_VOLUME: {
        // Set on the console ("set volume N"); the player's own saves come
        // back here with the value it already has.
        uint8_t v = (uint8_t)std::min<uint32_t>(cfg_get_volume(), 100);
        if (v != s_loop.volume) {
            apply_volume(v);
            if (s_loop.player != nullptr) {
                s_loop.player->update_volume(v);
            }
        }
        break;
    }
    case CFG_KEY_RING:
        ESP_LOGI(TAG, "the new ring depth applies after a reboot");
        break;
    default:
        break;
    }
}

void handle(const Message &m)
{
    switch (m.msg) {
    case Msg::BT_STATE:
        break; // housekeeping() reads the link state
    case Msg::BT_REMOTE_VOLUME:
        handle_remote_volume((uint8_t)m.arg);
        break;
    case Msg::BT_ABS_VOLUME:
        s_loop.abs_volume = m.arg != 0;
        // Push the player's volume to the speaker, or back to the pipe gain.
        apply_volume(s_loop.volume);
        break;
    case Msg::BT_BUTTON:
        handle_button((bt_source_button_t)m.arg);
        break;
    case Msg::CFG_CHANGED:
        handle_cfg((cfg_key_t)m.arg);
        break;
    case Msg::WIFI_UP:
        mdns_announce();
        break;
    case Msg::UNPAIR: {
        destroy_client();
        esp_err_t err = erase_pairings();
        s_unpair_result.store(err);
        xSemaphoreGive(s_unpair_done);
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
        s_loop.retry_at_us = now_us();
        break;
    }
    case Msg::RESTART:
        restart_client("requested");
        break;
    case Msg::SET_PIPE:
        // The sync task writes into the pipe and goes away with the client;
        // gain and mute are carried over before the new client starts.
        destroy_client();
        s_cfg.pipe = s_new_pipe;
        s_cfg.pipe_ms = s_new_pipe_ms;
        s_rate.store(audio_pipe_rate(s_cfg.pipe));
        s_bits.store((uint8_t)audio_pipe_bits(s_cfg.pipe));
        s_owed.store(0);
        s_virt_end_us.store(0);
        s_discarding.store(false);
        audio_pipe_set_mute(s_cfg.pipe, s_muted.load());
        apply_volume(s_loop.volume);
        ESP_LOGI(TAG, "audio format now %u Hz %u-bit; restarting the Sendspin client", (unsigned)s_rate.load(),
                 (unsigned)s_bits.load());
        if (!build_client()) {
            s_loop.retry_at_us = now_us() + RESTART_RETRY_US;
        }
        xSemaphoreGive(s_pipe_done);
        break;
    }
}

void housekeeping()
{
    int64_t now = now_us();
    SendspinClient *c = s_loop.client.get();

    if (c == nullptr && s_loop.retry_at_us != 0 && now >= s_loop.retry_at_us) {
        s_loop.retry_at_us = 0;
        if (!build_client()) {
            s_loop.retry_at_us = now + RESTART_RETRY_US;
        }
        c = s_loop.client.get();
    }

    if (c != nullptr) {
        s_connected.store(c->is_connected());
        s_paired.store(c->is_paired());
        s_time_synced.store(c->is_time_synced());
    }

    // The format the server chose for this stream, once per stream.
    if (!s_fmt_logged && s_lib_stream.load() && s_loop.player != nullptr) {
        auto info = s_loop.player->stream_info();
        if (info) {
            s_fmt_logged = true;
            uint8_t codec = info->codec == SendspinCodecFormat::FLAC  ? 1
                          : info->codec == SendspinCodecFormat::PCM   ? 2
                          : info->codec == SendspinCodecFormat::OPUS  ? 3 : 0;
            s_fmt_codec.store(codec);
            s_fmt_rate.store(info->sample_rate);
            s_fmt_bits.store(info->bit_depth);
            ESP_LOGI(TAG, "server stream format: %s %u Hz %u ch %u-bit (pipe %u Hz %u-bit)",
                     sendspin_player_codec_name(codec), (unsigned)info->sample_rate, (unsigned)info->channels,
                     (unsigned)info->bit_depth, (unsigned)s_rate.load(), (unsigned)s_bits.load());
        }
    }

    // End of the linger after a stream end: let the A2DP stream suspend.
    if (s_loop.linger_until_us != 0 && now >= s_loop.linger_until_us) {
        s_loop.linger_until_us = 0;
        if (!s_lib_stream.load()) {
            bt_source_stream_stop();
        }
    }

    // Availability follows the speaker link, with a hold-off for short drops.
    int st = s_link_state.load();
    bool link_up = st == BT_SOURCE_STATE_CONNECTED || st == BT_SOURCE_STATE_STREAMING;
    if (link_up) {
        s_loop.link_down_since_us = 0;
        if (!s_loop.available) {
            s_loop.available = true;
            if (c != nullptr) {
                c->set_available(true);
            }
            ESP_LOGI(TAG, "speaker back: reported available");
        }
    } else if (s_loop.link_down_since_us == 0) {
        s_loop.link_down_since_us = now;
    } else if (s_loop.available &&
               now - s_loop.link_down_since_us > (int64_t)SENDSPIN_PLAYER_UNAVAILABLE_AFTER_S * 1000000) {
        s_loop.available = false;
        if (c != nullptr) {
            c->set_available(false);
        }
        ESP_LOGW(TAG, "no speaker for %d s: reported unavailable", SENDSPIN_PLAYER_UNAVAILABLE_AFTER_S);
    }
    s_available.store(s_loop.available);

    // Store the volume once it has settled, outside streams: a flash write
    // stops code execution from flash on both cores, which the stream task
    // and the encoder need.
    if (s_loop.volume_dirty && now >= s_loop.volume_save_at_us && !s_lib_stream.load()) {
        s_loop.volume_dirty = false;
        cfg_set_volume(s_loop.volume);
    }
}

void player_task(void *arg)
{
    (void)arg;
    uint32_t v = cfg_get_volume();
    s_loop.volume = (uint8_t)std::min<uint32_t>(v, 100);
    apply_volume(s_loop.volume);
    s_delay_ms.store((uint16_t)cfg_get_output_delay_ms());

    if (!build_client()) {
        s_loop.retry_at_us = now_us() + RESTART_RETRY_US;
    }
    for (;;) {
        Message m;
        TickType_t wait = pdMS_TO_TICKS(LOOP_MS);
        while (xQueueReceive(s_queue, &m, wait) == pdTRUE) {
            handle(m);
            wait = 0;
        }
        if (s_loop.client) {
            s_loop.client->loop();
        }
        housekeeping();
    }
}

void post(Msg msg, uint32_t arg)
{
    if (s_queue == nullptr) {
        return;
    }
    Message m{msg, arg};
    if (xQueueSend(s_queue, &m, 0) != pdTRUE) {
        ESP_LOGW(TAG, "player task queue full; message %u dropped", (unsigned)msg);
    }
}

void on_cfg_change(cfg_key_t key, void *ctx)
{
    (void)ctx;
    post(Msg::CFG_CHANGED, (uint32_t)key);
}

void on_wifi_state(bool up, void *ctx)
{
    (void)ctx;
    if (up) {
        post(Msg::WIFI_UP, 0);
    }
}

// --- Console and status ----------------------------------------------------------

unsigned count_records()
{
    if (!s_nvs_ok) {
        return 0;
    }
    unsigned n = 0;
    uint8_t blob[persistence_keys::RECORD_SLOT_SIZE];
    for (size_t i = 0; i < MAX_PAIRING_RECORDS; ++i) {
        persistence_keys::RecordSlotKey key(i);
        char k[NVS_KEY_NAME_MAX_SIZE];
        std::string_view v = key.view();
        v.copy(k, v.size());
        k[v.size()] = '\0';
        size_t len = sizeof(blob);
        if (nvs_get_blob(s_nvs, k, blob, &len) != ESP_OK) {
            continue;
        }
        bool any = false;
        for (size_t j = 0; j < len; ++j) {
            any |= blob[j] != 0;
        }
        n += any ? 1 : 0;
    }
    return n;
}

const char *client_state_name()
{
    if (!s_running.load()) {
        return "stopped";
    }
    if (!s_connected.load()) {
        return "listening";
    }
    return s_paired.load() ? "paired" : "guest";
}

void status_provider(char *buf, size_t len, void *ctx)
{
    (void)ctx;
    snprintf(buf, len, "sendspin=%s sync=%s stream=%s audio=%s avail=%s records=%u guest_access=%s vol=%u%s",
             client_state_name(), s_time_synced.load() ? "yes" : "no", s_lib_stream.load() ? "yes" : "no",
             s_discarding.load() ? "discarded" : "speaker", s_available.load() ? "yes" : "no", count_records(),
             cfg_get_sendspin_guest() ? "on" : "off", s_volume.load(), s_muted.load() ? "(muted)" : "");
}

int cmd_sendspin(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "status";
    if (std::strcmp(sub, "status") == 0 && argc <= 2) {
        char line[320];
        status_provider(line, sizeof(line), nullptr);
        cfg_console_reply(true, "%s delay=%u buffer=%u", line, (unsigned)s_delay_ms.load(),
                          (unsigned)s_buffer_bytes.load());
    } else if (std::strcmp(sub, "token") == 0 && argc == 2) {
        char token[sizeof(s_token)];
        portENTER_CRITICAL(&s_token_mux);
        bool ok = s_token_valid;
        std::memcpy(token, s_token, sizeof(token));
        portEXIT_CRITICAL(&s_token_mux);
        if (ok) {
            cfg_console_reply(true, "token=%s", token);
        } else {
            cfg_console_reply(false, "the Sendspin client is not running");
        }
    } else if (std::strcmp(sub, "guest") == 0 && argc <= 3) {
        if (argc == 3) {
            bool on;
            if (!cfg_parse_bool(argv[2], &on)) {
                cfg_console_reply(false, "usage: sendspin guest [on|off]");
                return 0;
            }
            esp_err_t err = cfg_set_sendspin_guest(on);
            if (err != ESP_OK) {
                cfg_console_reply(false, "storage error: %s", esp_err_to_name(err));
                return 0;
            }
        }
        cfg_console_reply(true, "sendspin_guest=%s", cfg_get_sendspin_guest() ? "on" : "off");
    } else if (std::strcmp(sub, "unpair") == 0 && argc <= 3) {
        if (argc != 3 || std::strcmp(argv[2], "confirm") != 0) {
            cfg_console_reply(false, "forgets every paired server and changes the pairing token, then reboots; "
                                     "type: sendspin unpair confirm");
            return 0;
        }
        xSemaphoreTake(s_unpair_done, 0);
        post(Msg::UNPAIR, 0);
        if (xSemaphoreTake(s_unpair_done, pdMS_TO_TICKS(15000)) != pdTRUE) {
            cfg_console_reply(false, "the player task did not answer");
            return 0;
        }
        esp_err_t err = s_unpair_result.load();
        if (err == ESP_OK) {
            cfg_console_reply(true, "pairings erased, rebooting");
        } else {
            cfg_console_reply(false, "storage error: %s", esp_err_to_name(err));
        }
    } else if (std::strcmp(sub, "restart") == 0 && argc == 2) {
        post(Msg::RESTART, 0);
        cfg_console_reply(true, "restarting the Sendspin client");
    } else {
        cfg_console_reply(false, "usage: sendspin [status|token|guest [on|off]|unpair confirm|restart]");
    }
    return 0;
}

const esp_console_cmd_t s_cmd = {
    .command = "sendspin",
    .help = "Sendspin player: status, pairing token, unpaired (guest) access, forget pairings, client restart",
    .hint = "[status|token|guest [on|off]|unpair confirm|restart]",
    .func = cmd_sendspin,
    .argtable = nullptr,
    .func_w_context = nullptr,
    .context = nullptr,
};

} // namespace

// --- Public functions -----------------------------------------------------------

extern "C" esp_err_t sendspin_player_start(const sendspin_player_config_t *cfg)
{
    if (cfg == nullptr || cfg->pipe == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_queue != nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg = *cfg;
    s_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
    s_rate.store(audio_pipe_rate(cfg->pipe));
    s_bits.store((uint8_t)audio_pipe_bits(cfg->pipe));

    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &s_nvs);
    s_nvs_ok = err == ESP_OK;
    if (!s_nvs_ok) {
        // The client still runs, with a new identity and no pairings each boot.
        ESP_LOGE(TAG, "NVS namespace %s: %s; pairings will not be kept", NVS_NS, esp_err_to_name(err));
    }

    s_queue = xQueueCreate(32, sizeof(Message));
    s_unpair_done = xSemaphoreCreateBinary();
    s_pipe_done = xSemaphoreCreateBinary();
    if (s_queue == nullptr || s_unpair_done == nullptr || s_pipe_done == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    err = mdns_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mDNS: %s; servers will not discover the player", esp_err_to_name(err));
    }

    bt_source_set_progress_cb(on_progress, nullptr);
    ESP_ERROR_CHECK(cfg_on_change(on_cfg_change, nullptr));
    wifi_register_state_cb(on_wifi_state, nullptr);
    cfg_console_register(&s_cmd);
    cfg_status_register(status_provider, nullptr);

    if (xTaskCreatePinnedToCore(player_task, "sendspin", s_cfg.task_stack, nullptr, s_cfg.task_priority, &s_task,
                                s_cfg.task_core) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

extern "C" void sendspin_player_bt_event(const bt_source_event_t *evt)
{
    switch (evt->id) {
    case BT_SOURCE_EVT_STATE:
        if (s_link_state.exchange(evt->state) != evt->state) {
            s_link_since_us.store(now_us());
        }
        post(Msg::BT_STATE, evt->state);
        break;
    case BT_SOURCE_EVT_REMOTE_VOLUME:
        post(Msg::BT_REMOTE_VOLUME, evt->volume);
        break;
    case BT_SOURCE_EVT_ABS_VOLUME:
        post(Msg::BT_ABS_VOLUME, evt->abs_volume_supported ? 1 : 0);
        break;
    case BT_SOURCE_EVT_BUTTON:
        post(Msg::BT_BUTTON, evt->button);
        break;
    default:
        break;
    }
}

extern "C" void sendspin_player_get_stats(sendspin_player_stats_t *st)
{
    *st = {};
    st->running = s_running.load();
    st->connected = s_connected.load();
    st->paired = s_paired.load();
    st->time_synced = s_time_synced.load();
    st->streaming = s_lib_stream.load();
    st->available = s_available.load();
    st->guest = cfg_get_sendspin_guest();
    st->discarding = s_discarding.load();
    st->volume = s_volume.load();
    st->muted = s_muted.load();
    st->output_delay_ms = s_delay_ms.load();
    st->sync_error_us = s_sync_error_us.load();
    st->buffer_bytes = s_buffer_bytes.load();
    st->client_starts = s_client_starts.load();
    st->stream_starts = s_stream_starts.load();
    st->stream_ends = s_stream_ends.load();
    st->frames_written = s_frames_written.load();
    st->frames_reported = s_frames_reported.load();
    st->frames_forced = s_frames_forced.load();
    st->frames_discarded = s_frames_discarded.load();
    st->frames_flushed = s_frames_flushed.load();
    st->short_writes = s_short_writes.load();
    st->commands_sent = s_commands_sent.load();
    st->task_stack_free = s_task != nullptr ? (uint32_t)uxTaskGetStackHighWaterMark(s_task) : 0;
    st->pipe_rate = s_rate.load();
    st->pipe_bits = s_bits.load();
    st->stream_codec = s_fmt_codec.load();
    st->stream_rate = s_fmt_rate.load();
    st->stream_bits = s_fmt_bits.load();
}

extern "C" const char *sendspin_player_codec_name(uint8_t codec)
{
    switch (codec) {
    case 1: return "flac";
    case 2: return "pcm";
    case 3: return "opus";
    default: return "none";
    }
}

extern "C" esp_err_t sendspin_player_set_pipe(audio_pipe_t *pipe, uint32_t pipe_ms)
{
    if (pipe == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_queue == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_pipe_done, 0);
    s_new_pipe = pipe;
    s_new_pipe_ms = pipe_ms;
    Message m{Msg::SET_PIPE, 0};
    if (xQueueSend(s_queue, &m, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (xSemaphoreTake(s_pipe_done, pdMS_TO_TICKS(15000)) != pdTRUE) {
        ESP_LOGE(TAG, "the player task did not take the new pipe");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
