/*
 * cfg_console: serial console on the ESP-IDF stdio console (UART0 on this
 * board), built on the esp_console REPL.
 *
 * The console shares the UART with ESP_LOG output: log lines may appear
 * between a typed command and its answer. Every command answers with exactly
 * one line that starts with "OK" or "ERR" (log lines start with a level
 * letter and a timestamp, e.g. "I (1234) tag: ..."), so a script can send a
 * line and wait for the first line starting with "OK" or "ERR". Commands
 * always return 0 to the REPL, so it adds no second error line of its own;
 * only an unknown command produces the REPL's "Unrecognized command".
 * Arguments containing spaces are quoted ("My Network") or escaped (My\ Net);
 * inside quotes \" and \\ stand for a quote and a backslash.
 *
 * Built-in commands:
 *   status                     one line from every status provider
 *   get [key]                  one key or all keys (password shown as <set>)
 *   set <key> <value>          see cfg_key_list(); "" clears or restores default
 *   wifi [<ssid> [password]]   show, or store credentials and reconnect
 *   speaker [<addr>|<name>|clear]
 *   codec [auto|aptxhd|aptx|sbc]
 *   delay [ms]                 Sendspin output delay, 0..5000
 *   transport [auto|flac|pcm]  audio formats offered to the Sendspin server
 *   name [<player name>]       also sets the host name derived from it
 *   factory-reset confirm      erases the bridge settings namespace, reboots
 *   reboot
 *   help                       (esp_console built-in)
 *
 * Other components add commands with cfg_console_register() and add their
 * part of the status line with cfg_status_register(); both may be called
 * before or after cfg_console_start(). Their commands should answer through
 * cfg_console_reply() to keep the one-line OK/ERR contract.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_console.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Upper bounds; registration beyond them returns ESP_ERR_NO_MEM. */
#define CFG_CONSOLE_MAX_PENDING_CMDS 16
#define CFG_STATUS_MAX_PROVIDERS     8

/*
 * Starts the REPL task (prompt "bridge> ") on the stdio console and
 * registers the built-in commands and any commands registered earlier.
 * cfg_init() must have run. Call once; a second call returns
 * ESP_ERR_INVALID_STATE.
 */
esp_err_t cfg_console_start(void);

/*
 * Registers a command. Before cfg_console_start() the descriptor is copied
 * and registered at start; in that case everything it points to (strings,
 * argtable) must stay valid until then. After start this is
 * esp_console_cmd_register().
 */
esp_err_t cfg_console_register(const esp_console_cmd_t *cmd);

/*
 * Status provider: writes one or more "key=value" fields separated by
 * spaces (no newline) into buf. Called from the console task, so it must
 * not block for long; reading state the component already keeps is the
 * intended use.
 */
typedef void (*cfg_status_fn_t)(char *buf, size_t len, void *ctx);

/* Providers are printed in registration order. */
esp_err_t cfg_status_register(cfg_status_fn_t fn, void *ctx);

/* Prints one answer line, "OK <text>" or "ERR <text>", and flushes stdout.
 * Text longer than the internal buffer (512 bytes) is cut. */
void cfg_console_reply(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#ifdef __cplusplus
}
#endif
