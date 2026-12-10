/*
 * speaker_ctl: reads settings and state out of the speaker over its vendor
 * control channel (Soundcore Motion+: framed commands on an RFCOMM channel
 * next to the A2DP link; see docs/SPEAKER_PROTOCOL.md). Proof of concept,
 * read-only: only the requests spk_is_read_request() accepts are ever sent.
 *
 * Built only with CONFIG_SPEAKER_CTL (off by default; enabled by the
 * "spk" configuration overlay, see tools/README.md). The RFCOMM link is
 * opened on demand, over the existing ACL link and bond of the A2DP
 * connection that bt_source holds, and closed again after
 * CONFIG_SPEAKER_CTL_IDLE_S seconds without a query.
 *
 * Console commands (one OK/ERR line at the end, see cfg_console.h):
 *   spk info [ch N] [sum]  connect if needed, send the read requests, print
 *                          the decoded fields and the raw frames.
 *                          ch N: use RFCOMM channel N instead of looking up
 *                          the control service; sum: send and expect the
 *                          checksummed frame variant
 *   spk raw                print the frames received last
 *   spk close              close the RFCOMM link now
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Registers the console command and a status field. Does not touch the
 * Bluetooth stack: SPP and SDP are brought up at the first query. Call once,
 * before or after cfg_console_start(), after bt_source_init().
 */
esp_err_t speaker_ctl_init(void);

#ifdef __cplusplus
}
#endif
