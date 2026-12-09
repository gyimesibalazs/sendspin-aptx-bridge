/*
 * The Bluetooth stack reports congestion and dropped media packets only in
 * its log, so the proof of concept wraps the log output function, recognises
 * those lines and counts them. The counting is cheap (no formatting); the line that announces every cleared
 * congestion can be suppressed, because writing it to the console blocks the
 * stack's own task for several milliseconds per line, which is long enough to
 * prolong the congestion it reports.
 */
#include <stdarg.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include "boot_wifi.h"
#include "poc_logtap.h"

#define EPISODE_GAP_US 100000
#define RING 16

static vprintf_like_t s_prev;
static volatile bool s_quiet;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static poc_logtap_counts_t s_c;
static poc_logtap_episode_t s_cur;     /* open run, events == 0 if none */
static poc_logtap_episode_t s_ring[RING];
static unsigned s_head, s_tail;

static void push_locked(const poc_logtap_episode_t *ep)
{
    unsigned next = (s_head + 1) % RING;
    if (next == s_tail) {
        s_tail = (s_tail + 1) % RING;  /* overwrite the oldest */
    }
    s_ring[s_head] = *ep;
    s_head = next;
}

static void on_cong(int64_t now, bool scan)
{
    portENTER_CRITICAL(&s_lock);
    s_c.cong++;
    if (scan) {
        s_c.cong_in_scan++;
    }
    if (s_cur.events != 0 && now - s_cur.end_us > EPISODE_GAP_US) {
        push_locked(&s_cur);
        s_cur.events = 0;
    }
    if (s_cur.events == 0) {
        s_c.episodes++;
        s_cur.start_us = now;
        s_cur.in_scan = false;
    }
    s_cur.end_us = now;
    s_cur.events++;
    s_cur.in_scan |= scan;
    portEXIT_CRITICAL(&s_lock);
}

/*
 * The stack's lines come through esp_log_write() with the full format
 * "L (%lu) %s: message\n" (optionally wrapped in colour codes) and the
 * timestamp and tag as the first two arguments, so they are recognised from
 * the format and the tag without formatting the line.
 */
static int tap(const char *fmt, va_list ap)
{
    const char *f = fmt;
    if (f[0] == '\033') {
        const char *m = strchr(f, 'm');
        f = m ? m + 1 : f;
    }
    if ((f[0] == 'E' || f[0] == 'W') && strncmp(f + 1, " (%", 3) == 0) {
        va_list cp;
        va_copy(cp, ap);
        (void)va_arg(cp, uint32_t);
        const char *tag = va_arg(cp, const char *);
        va_end(cp);
        if (tag != NULL && strncmp(tag, "BT_", 3) == 0) {
            if (strstr(f, "is_cong_cback_context") != NULL) {
                on_cong(esp_timer_get_time(), boot_wifi_scan_active());
                if (s_quiet) {
                    return 0;
                }
            } else {
                portENTER_CRITICAL(&s_lock);
                if (strstr(f, "bta_av_co_audio_drop") != NULL) {
                    s_c.bta_drop++;
                } else if (strstr(f, "Dropped media packet") != NULL) {
                    s_c.avdt_drop++;
                } else if (strstr(f, "audio tx queue overflow") != NULL) {
                    s_c.txq_overflow++;
                } else {
                    s_c.bt_errors++;
                }
                portEXIT_CRITICAL(&s_lock);
            }
        }
    }
    return s_prev(fmt, ap);
}

void poc_logtap_start(bool quiet)
{
    s_quiet = quiet;
    s_prev = esp_log_set_vprintf(tap);
}

void poc_logtap_set_quiet(bool quiet)
{
    s_quiet = quiet;
}

void poc_logtap_get(poc_logtap_counts_t *c)
{
    portENTER_CRITICAL(&s_lock);
    *c = s_c;
    portEXIT_CRITICAL(&s_lock);
}

bool poc_logtap_pop_episode(poc_logtap_episode_t *ep)
{
    bool got = false;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (s_cur.events != 0 && now - s_cur.end_us > EPISODE_GAP_US) {
        push_locked(&s_cur);
        s_cur.events = 0;
    }
    if (s_tail != s_head) {
        *ep = s_ring[s_tail];
        s_tail = (s_tail + 1) % RING;
        got = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return got;
}
