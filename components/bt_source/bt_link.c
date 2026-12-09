/*
 * Radio link settings of the audio link and what the link reports about
 * itself.
 *
 * Settings (bt_source_set_link_cfg()):
 *   - BR/EDR transmit power range. The controller's default caps the power
 *     at a few dBm below its maximum; a speaker a few rooms away then
 *     receives every packet with little margin, packets are lost on the air
 *     and resent, and each resent packet takes air time the audio link
 *     shares with Wi-Fi. A fixed minimum stops power control from lowering
 *     it again.
 *   - ACL packet types allowed on the link. By default every type both
 *     controllers support is allowed and the controller picks one per
 *     packet. 3 Mbit/s (8DPSK) packets carry half again as much per slot as
 *     2 Mbit/s ones but need a stronger signal; restricting the set pins the
 *     modulation.
 *   - AFH host channel classification: a range of Bluetooth channels marked
 *     bad (for example the Wi-Fi channel's), so the hopping sequence avoids
 *     them while this device is the piconet master. As slave it can only
 *     report the classification to the master.
 *
 * Link information (bt_link_log_info()): role, the packet types in force,
 * the peer's EDR features and the transmit power range.
 *
 * Role and peer features are read from the stack's ACL table; these
 * functions are not part of the ESP-IDF API and are declared here.
 */

#include <inttypes.h>
#include <string.h>

#include "esp_bt.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#include "bt_source_priv.h"

static const char *TAG = "bt_link";

/* Bluedroid stack internals (stack/btm/btm_acl.c). */
extern uint8_t BTM_GetRole(uint8_t *remote_bd_addr, uint8_t *p_role);
extern uint8_t *BTM_ReadRemoteFeatures(uint8_t *addr);
extern uint8_t *BTM_ReadLocalFeatures(void);
extern uint8_t BTM_SwitchRole(uint8_t *remote_bd_addr, uint8_t new_role, void (*cb)(void *p1));
/* largest baseband payload the link's packet types allow */
extern uint16_t btm_get_max_packet_size(uint8_t *addr);

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bt_source_link_cfg_t s_cfg = BT_SOURCE_LINK_CFG_DEFAULT();
static bt_source_link_info_t s_info;
static bool s_afh_set;
/* role switch attempts on the current link, and poll ticks since the last */
static uint8_t s_role_tries;
static uint8_t s_role_wait;

#define ROLE_TRIES_MAX  3   /* per link; the peer may refuse for good */
#define ROLE_RETRY_POLLS 6  /* polls between attempts */

static void features_text(const uint8_t *f, char *out, size_t cap)
{
    if (f == NULL) {
        snprintf(out, cap, "?");
        return;
    }
    snprintf(out, cap, "%s%s%s%s%s%s%s%s",
             (f[3] & 0x02) ? "2M " : "", (f[3] & 0x04) ? "3M " : "", (f[4] & 0x80) ? "3slotEDR " : "",
             (f[5] & 0x01) ? "5slotEDR " : "", (f[0] & 0x20) ? "roleswitch " : "", (f[2] & 0x04) ? "pwrctl " : "",
             (f[5] & 0x10) ? "afhclass(master) " : "", (f[4] & 0x10) ? "afhclass(slave) " : "");
}

void bt_link_apply_tx_power(void)
{
    portENTER_CRITICAL(&s_lock);
    bt_source_link_cfg_t c = s_cfg;
    portEXIT_CRITICAL(&s_lock);
    if (c.tx_power_min < 0 || c.tx_power_max < 0) {
        return;
    }
    esp_err_t err = esp_bredr_tx_power_set((esp_power_level_t)c.tx_power_min, (esp_power_level_t)c.tx_power_max);
    esp_power_level_t mn = 0, mx = 0;
    esp_bredr_tx_power_get(&mn, &mx);
    ESP_LOGI(TAG, "transmit power levels %d..%d requested: %s, now %d..%d", c.tx_power_min, c.tx_power_max,
             esp_err_to_name(err), (int)mn, (int)mx);
}

void bt_link_apply_afh(void)
{
    portENTER_CRITICAL(&s_lock);
    bt_source_link_cfg_t c = s_cfg;
    portEXIT_CRITICAL(&s_lock);
    esp_bt_gap_afh_channels ch;
    /* bit n = channel n (2402 + n MHz); 1 = unknown (usable), 0 = bad; bit 79 reserved */
    memset(ch, 0xff, sizeof(ch));
    ch[ESP_BT_GAP_AFH_CHANNELS_LEN - 1] &= 0x7f;
    unsigned bad = 0;
    if (c.afh_bad_first > c.afh_bad_last && !s_afh_set) {
        return;  /* never set: leave the controller's own classification alone */
    }
    if (c.afh_bad_first <= c.afh_bad_last && c.afh_bad_last <= 78) {
        for (unsigned n = c.afh_bad_first; n <= c.afh_bad_last; n++) {
            ch[n / 8] &= (uint8_t)~(1u << (n % 8));
            bad++;
        }
    }
    if (79 - bad < 20) {
        ESP_LOGW(TAG, "AFH: at least 20 channels must stay usable; not applied");
        return;
    }
    esp_err_t err = esp_bt_gap_set_afh_channels(ch);
    s_afh_set = true;
    if (bad) {
        ESP_LOGI(TAG, "AFH: channels %u..%u (%u..%u MHz) marked bad: %s", c.afh_bad_first, c.afh_bad_last,
                 2402 + c.afh_bad_first, 2402 + c.afh_bad_last, esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "AFH: no channel marked bad: %s", esp_err_to_name(err));
    }
}

void bt_link_apply_pkt_types(const uint8_t peer[6])
{
    portENTER_CRITICAL(&s_lock);
    uint16_t t = s_cfg.acl_pkt_types;
    portEXIT_CRITICAL(&s_lock);
    if (t == 0 || peer == NULL) {
        return;
    }
    esp_bd_addr_t a;
    memcpy(a, peer, 6);
    esp_err_t err = esp_bt_gap_set_acl_pkt_types(a, t);
    ESP_LOGI(TAG, "ACL packet types 0x%04x requested: %s", t, esp_err_to_name(err));
}

void bt_link_apply_role(const uint8_t peer[6])
{
    portENTER_CRITICAL(&s_lock);
    bool want = s_cfg.master;
    portEXIT_CRITICAL(&s_lock);
    if (!want || peer == NULL) {
        return;
    }
    uint8_t a[6];
    memcpy(a, peer, 6);
    uint8_t role = 0xff;
    if (BTM_GetRole(a, &role) == 0 && role == 0) {
        return;
    }
    uint8_t st = BTM_SwitchRole(a, 0 /* master */, NULL);
    s_role_tries++;
    s_role_wait = 0;
    ESP_LOGI(TAG, "role switch to master requested (role was %u): status %u", role, st);
}

void bt_link_on_connected(const uint8_t peer[6])
{
    bt_link_apply_pkt_types(peer);
    bt_link_apply_role(peer);
    bt_link_apply_afh();
    bt_link_log_info(peer);
}

void bt_link_set_cfg(const bt_source_link_cfg_t *c)
{
    portENTER_CRITICAL(&s_lock);
    s_cfg = *c;
    portEXIT_CRITICAL(&s_lock);
}

void bt_link_get_cfg(bt_source_link_cfg_t *c)
{
    portENTER_CRITICAL(&s_lock);
    *c = s_cfg;
    portEXIT_CRITICAL(&s_lock);
}

void bt_link_poll(const uint8_t peer[6])
{
    uint8_t a[6];
    memcpy(a, peer, 6);
    uint8_t role = 0xff;
    bool have_role = BTM_GetRole(a, &role) == 0;
    portENTER_CRITICAL(&s_lock);
    s_info.role = have_role ? role : 0xff;
    bool want = s_cfg.master;
    portEXIT_CRITICAL(&s_lock);
    /* The request at connect time does not always succeed (the peer may be
     * busy with encryption or stream setup); retry a few times. */
    if (want && have_role && role == 1 && s_role_tries < ROLE_TRIES_MAX && ++s_role_wait >= ROLE_RETRY_POLLS) {
        bt_link_apply_role(peer);
    }
}

void bt_link_on_gap(int event, const void *param)
{
    const esp_bt_gap_cb_param_t *p = param;
    if (event == ESP_BT_GAP_ACL_PKT_TYPE_CHANGED_EVT) {
        portENTER_CRITICAL(&s_lock);
        if (p->set_acl_pkt_types.status == ESP_BT_STATUS_SUCCESS) {
            s_info.pkt_types = p->set_acl_pkt_types.pkt_types;
        }
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "ACL packet types now 0x%04x (status %d)", p->set_acl_pkt_types.pkt_types,
                 p->set_acl_pkt_types.status);
    } else if (event == ESP_BT_GAP_SET_AFH_CHANNELS_EVT) {
        ESP_LOGI(TAG, "AFH channel classification: status %d", p->set_afh_channels.stat);
    }
}

void bt_link_log_info(const uint8_t peer[6])
{
    uint8_t a[6];
    memcpy(a, peer, 6);
    uint8_t role = 0xff;
    BTM_GetRole(a, &role);
    char rf[96], lf[96];
    features_text(BTM_ReadRemoteFeatures(a), rf, sizeof(rf));
    features_text(BTM_ReadLocalFeatures(), lf, sizeof(lf));
    esp_power_level_t mn = 0, mx = 0;
    esp_bredr_tx_power_get(&mn, &mx);
    bt_source_link_info_t i;
    bt_link_get_info(&i);
    ESP_LOGI(TAG, "link: role %s, packet types 0x%04x (largest %u octets), tx power levels %d..%d",
             role == 0 ? "master" : role == 1 ? "slave" : "?", i.pkt_types, btm_get_max_packet_size(a), (int)mn,
             (int)mx);
    ESP_LOGI(TAG, "link: speaker features: %s; own: %s", rf, lf);
}

void bt_link_get_info(bt_source_link_info_t *out)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_info;
    portEXIT_CRITICAL(&s_lock);
    esp_power_level_t mn = 0, mx = 0;
    if (esp_bredr_tx_power_get(&mn, &mx) == ESP_OK) {
        out->tx_power_min = (int8_t)mn;
        out->tx_power_max = (int8_t)mx;
    }
}

void bt_link_reset_info(void)
{
    portENTER_CRITICAL(&s_lock);
    memset(&s_info, 0, sizeof(s_info));
    s_info.role = 0xff;
    s_role_tries = 0;
    s_role_wait = 0;
    portEXIT_CRITICAL(&s_lock);
}
