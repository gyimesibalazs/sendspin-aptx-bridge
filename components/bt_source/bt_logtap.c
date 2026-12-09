/*
 * Counters for the stack's log-only reports.
 *
 * Bluedroid reports transmit congestion, transmit queue overflows and
 * dropped media packets only as log lines. The tap wraps the log output
 * function, recognises those lines from their format string and tag
 * (without formatting them) and counts them.
 *
 * Quiet mode suppresses the lines that repeat once per packet while the
 * link is at its limit: the congestion line (BTU task) and the queue
 * overflow warning (printed in the stream task, inside the send call).
 * Writing them to the console delays the task that prints them; for the
 * BTU task that prolongs the congestion being reported, for the stream task
 * it makes the next packets late. Both are fully represented by counters.
 */

#include <stdarg.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include "bt_source_priv.h"

/* Congestion lines closer together than this belong to one episode. */
#define EPISODE_GAP_US 100000

static vprintf_like_t s_prev;
static volatile bool s_quiet;
static bool s_started;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint32_t cong;
    uint32_t episodes;
    uint32_t txq_overflow;
    uint32_t media_drop;
    uint32_t other;
    int64_t last_cong_us;
    uint32_t cur_events;      /* events of the open episode */
    uint32_t win_episode_max; /* largest episode closed or open in the window */
} s_c;

static void on_cong(int64_t now)
{
    portENTER_CRITICAL(&s_lock);
    s_c.cong++;
    if (s_c.cur_events == 0 || now - s_c.last_cong_us > EPISODE_GAP_US) {
        s_c.episodes++;
        s_c.cur_events = 0;
    }
    s_c.cur_events++;
    if (s_c.cur_events > s_c.win_episode_max) {
        s_c.win_episode_max = s_c.cur_events;
    }
    s_c.last_cong_us = now;
    portEXIT_CRITICAL(&s_lock);
}

/*
 * Log v1 hands the full format "L (%lu) %s: message\n" (optionally wrapped
 * in colour codes) with the timestamp and the tag as the first two
 * arguments, so a line is recognised without formatting it.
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
                on_cong(esp_timer_get_time());
                if (s_quiet) {
                    return 0;
                }
            } else if (strstr(f, "audio tx queue overflow") != NULL) {
                portENTER_CRITICAL(&s_lock);
                s_c.txq_overflow++;
                portEXIT_CRITICAL(&s_lock);
                if (s_quiet) {
                    return 0;
                }
            } else {
                portENTER_CRITICAL(&s_lock);
                if (strstr(f, "bta_av_co_audio_drop") != NULL || strstr(f, "Dropped media packet") != NULL) {
                    s_c.media_drop++;
                } else {
                    s_c.other++;
                }
                portEXIT_CRITICAL(&s_lock);
            }
        }
    }
    return s_prev(fmt, ap);
}

void bt_source_log_tap_start(bool quiet)
{
    s_quiet = quiet;
    if (!s_started) {
        s_started = true;
        s_prev = esp_log_set_vprintf(tap);
    }
}

void bt_source_log_set_quiet(bool quiet)
{
    s_quiet = quiet;
}

bool bt_source_log_quiet(void)
{
    return s_quiet;
}

void bt_logtap_get(bt_source_stats_t *st, bool reset_window)
{
    portENTER_CRITICAL(&s_lock);
    st->cong = s_c.cong;
    st->cong_episodes = s_c.episodes;
    st->cong_episode_max = s_c.win_episode_max;
    st->txq_overflow = s_c.txq_overflow;
    st->media_drop = s_c.media_drop;
    st->bt_log_errors = s_c.other;
    if (reset_window) {
        s_c.win_episode_max = 0;
    }
    portEXIT_CRITICAL(&s_lock);
}
