/*
 * cfg_settings: persistent settings of the bridge, stored in NVS.
 *
 * Storage: NVS namespace "bridge_cfg" in the default NVS partition; nothing
 * else is written there, so a factory reset of the settings leaves other
 * components' data (for example Sendspin identity and pairings) alone.
 * cfg_init() loads every value once into a RAM cache; getters read the cache,
 * setters validate, write and commit to NVS immediately, then update the
 * cache. A value that fails validation on load (or cannot be read) falls back
 * to its default, with a warning in the log.
 *
 * Threading: every getter and setter may be called from any task after
 * cfg_init(). A setter that does not change the stored value returns ESP_OK
 * without writing flash, so callers need not compare first.
 *
 * Change notification: listeners registered with cfg_on_change() are called
 * after a successful change, in the task that called the setter (usually
 * the console task), outside the settings lock, so a listener may call
 * getters (and even setters). Listeners must return quickly; anything slow
 * belongs in the listener's own task.
 *
 * Secrets: the Wi-Fi password is returned only by cfg_get_wifi(); the
 * formatted outputs of this module (cfg_get_by_key, cfg_format_all) show
 * "<set>" or "<none>" in its place.
 *
 * Defaults:
 *   wifi_ssid / wifi_password  empty (no network; Wi-Fi stays idle)
 *   name           "aptx-bridge-xxxx" from the station MAC; also the host name
 *   speaker_addr   none
 *   speaker_name   empty (none)
 *   codec          auto (aptX HD, then aptX, then SBC)
 *   delay          200 ms (Sendspin output delay: the speaker's own latency)
 *   ring           200 ms (PCM ring depth); 100 ms on a board without PSRAM,
 *                  where the ring takes internal RAM
 *   volume         50
 *   transport      auto (FLAC preferred, PCM offered as well)
 *   rate           sampling rate of the whole chain (Sendspin, pipe,
 *                  Bluetooth), 44100 | 48000; 48000 with PSRAM, 44100
 *                  without (see cfg_default_rate())
 *   bits           sample width taken from Sendspin and carried to the
 *                  encoder, 16 | 24; 24 with PSRAM, 16 without. 24 bits
 *                  reach the codec only with aptX HD; SBC and classic aptX
 *                  carry 16 (the bridge then asks Sendspin for 16 bits).
 *   sendspin_buf   0 (Sendspin audio buffer sized for the board)
 *   sendspin_guest off (only paired servers may play; see sendspin_player.h)
 *   bt_afh         auto (keep Bluetooth off the connected Wi-Fi channel) | off
 *   bt_role        master (ask for the piconet master role on the audio
 *                  link) | any (accept the role the speaker sets)
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "cfg_values.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CFG_NVS_NAMESPACE "bridge_cfg"

#define CFG_DEFAULT_OUTPUT_DELAY_MS 200
#define CFG_DEFAULT_RING_MS         200
#define CFG_DEFAULT_RING_MS_NO_PSRAM 100
#define CFG_DEFAULT_VOLUME          50
#define CFG_DEFAULT_RATE            48000
#define CFG_DEFAULT_BITS            24
#define CFG_DEFAULT_RATE_NO_PSRAM   44100
#define CFG_DEFAULT_BITS_NO_PSRAM   16

/* What changed, passed to change listeners. */
typedef enum {
    CFG_KEY_WIFI,          /* SSID and/or password */
    CFG_KEY_PLAYER_NAME,   /* player name (and so the host name) */
    CFG_KEY_SPEAKER,       /* speaker address and/or name */
    CFG_KEY_CODEC,
    CFG_KEY_OUTPUT_DELAY,
    CFG_KEY_RING,
    CFG_KEY_VOLUME,
    CFG_KEY_TRANSPORT,
    CFG_KEY_SENDSPIN_BUF,
    CFG_KEY_SENDSPIN_GUEST,
    CFG_KEY_BT_AFH,
    CFG_KEY_BT_ROLE,
    CFG_KEY_RATE,
    CFG_KEY_BITS,
    CFG_KEY_ALL,           /* factory reset: every value is back at its default */
} cfg_key_t;

typedef void (*cfg_change_cb_t)(cfg_key_t key, void *ctx);

/* Maximum number of change listeners. */
#define CFG_MAX_LISTENERS 8

/*
 * Opens the namespace and loads all values. nvs_flash_init() must have run
 * (main owns it). Calling it again after success is a no-op returning ESP_OK.
 * If NVS cannot be opened the defaults are used in RAM, setters return the
 * NVS error, and the error is returned here as well; the device stays
 * usable.
 */
esp_err_t cfg_init(void);

/* Registers a listener. ESP_ERR_NO_MEM when CFG_MAX_LISTENERS are taken. */
esp_err_t cfg_on_change(cfg_change_cb_t cb, void *ctx);

/* --- Getters (copies; buffers sized with the CFG_*_MAX constants) -------- */

/* ssid / password may be NULL when not wanted. Returns true when an SSID is
 * configured. */
bool cfg_get_wifi(char ssid[CFG_SSID_MAX], char password[CFG_PASSWORD_MAX]);
void cfg_get_player_name(char out[CFG_PLAYER_NAME_MAX]);
void cfg_get_hostname(char out[CFG_HOSTNAME_MAX]);
/* Returns true and fills addr when an address is stored. */
bool cfg_get_speaker_addr(uint8_t addr[6]);
/* Empty string when none. */
void cfg_get_speaker_name(char out[CFG_SPEAKER_NAME_MAX]);
cfg_codec_t cfg_get_codec(void);
uint32_t cfg_get_output_delay_ms(void);
uint32_t cfg_get_ring_ms(void);
uint32_t cfg_get_volume(void);
cfg_transport_t cfg_get_transport(void);
/* KiB; 0 = sized for the board. */
uint32_t cfg_get_sendspin_buf_kb(void);
/* Whether servers without a pairing record may play (unpaired access). */
bool cfg_get_sendspin_guest(void);
/* Bluetooth hop set follows the Wi-Fi channel (bt_afh=auto). */
bool cfg_get_bt_afh_auto(void);
/* Ask for the master role on the audio link (bt_role=master). */
bool cfg_get_bt_master(void);
/* Sampling rate, 44100 or 48000. */
uint32_t cfg_get_rate(void);
/* Sample width, 16 or 24. */
uint32_t cfg_get_bits(void);

/* --- Setters: validate, write + commit, update cache, notify -----------
 * ESP_ERR_INVALID_ARG for a value that fails validation (nothing written),
 * an NVS error code if the write fails (cache unchanged). */

/* Sets both at once (one notification). password may be "" (open network). */
esp_err_t cfg_set_wifi(const char *ssid, const char *password);
/* Clears both. */
esp_err_t cfg_clear_wifi(void);
/* NULL or "" reverts to the MAC-derived default. */
esp_err_t cfg_set_player_name(const char *name);
/* NULL clears the stored address. */
esp_err_t cfg_set_speaker_addr(const uint8_t addr[6]);
/* NULL or "" clears the name. */
esp_err_t cfg_set_speaker_name(const char *name);
/* Sets address and name together (one notification); NULL / "" clear. The
 * console uses it so that choosing a speaker by name drops a stored address
 * of a previous speaker. */
esp_err_t cfg_set_speaker(const uint8_t addr[6], const char *name);
esp_err_t cfg_set_codec(cfg_codec_t codec);
esp_err_t cfg_set_output_delay_ms(uint32_t ms);
esp_err_t cfg_set_ring_ms(uint32_t ms);
/* Each change is a flash write: callers that follow a volume knob should
 * store the value once it has settled, not on every step. */
esp_err_t cfg_set_volume(uint32_t volume);
esp_err_t cfg_set_transport(cfg_transport_t transport);
/* 0, or CFG_SENDSPIN_BUF_MIN_KB..CFG_SENDSPIN_BUF_MAX_KB. */
esp_err_t cfg_set_sendspin_buf_kb(uint32_t kb);
esp_err_t cfg_set_sendspin_guest(bool on);
esp_err_t cfg_set_bt_afh_auto(bool on);
esp_err_t cfg_set_bt_master(bool on);
/* 44100 or 48000. A change restarts the Sendspin client and, on a live
 * Bluetooth link, reconnects it with endpoints at the new rate. */
esp_err_t cfg_set_rate(uint32_t hz);
/* 16 or 24. A change restarts the Sendspin client; the Bluetooth stream
 * restarts without renegotiation. */
esp_err_t cfg_set_bits(uint32_t bits);

/* Erases the namespace, reverts every value to its default, notifies
 * CFG_KEY_ALL. */
esp_err_t cfg_factory_reset(void);

/* --- Text interface used by the console ---------------------------------
 * Keys: wifi_ssid wifi_password name speaker_addr speaker_name codec delay
 * ring volume transport sendspin_buf sendspin_guest bt_afh bt_role rate bits
 * (read-only: hostname). */

/* Space-separated list of the keys above, for help texts. */
const char *cfg_key_list(void);

/*
 * Sets one key from its text form. Empty values clear (wifi_ssid,
 * wifi_password, speaker_addr, speaker_name) or revert to the default
 * (name). On failure msg receives a one-line reason without a trailing
 * newline; on success msg receives the new value as "key=value" (the
 * password shown as <set>/<none>).
 * ESP_ERR_NOT_FOUND for an unknown key, ESP_ERR_INVALID_ARG for a bad
 * value, or the NVS error.
 */
esp_err_t cfg_set_by_key(const char *key, const char *value, char *msg, size_t msglen);

/* Formats one key as "key=value" (strings quoted with cfg_quote, the
 * password as <set>/<none>). ESP_ERR_NOT_FOUND for an unknown key. */
esp_err_t cfg_get_by_key(const char *key, char *out, size_t outlen);

/* All keys, "key=value" separated by single spaces, on one line. */
void cfg_format_all(char *out, size_t outlen);

#ifdef __cplusplus
}
#endif
