#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Log tap for the proof of concept: counts the Bluetooth stack's own
 * indications of transmit congestion and dropped media packets, which the
 * stack reports only as log lines. Each indication is also classified by
 * whether a Wi-Fi scan was running at that moment.
 */
typedef struct {
    uint32_t cong;          /* congestion cleared with a packet waiting (L2CAP) */
    uint32_t cong_in_scan;  /* ... of which during a Wi-Fi scan */
    uint32_t episodes;      /* runs of congestion indications less than 100 ms apart */
    uint32_t bta_drop;      /* media packet dropped in BTA (L2CAP not moving data) */
    uint32_t avdt_drop;     /* media packet dropped in AVDTP */
    uint32_t txq_overflow;  /* source transmit queue overflow */
    uint32_t bt_errors;     /* any other error or warning line from the stack */
} poc_logtap_counts_t;

typedef struct {
    int64_t start_us;
    int64_t end_us;
    uint32_t events;
    bool in_scan;           /* a Wi-Fi scan was running at any event of the run */
} poc_logtap_episode_t;

/* quiet: count the per-packet congestion line but do not print it (printing
 * it stalls the stack's task on the console). */
void poc_logtap_start(bool quiet);
void poc_logtap_set_quiet(bool quiet);
void poc_logtap_get(poc_logtap_counts_t *c);
/* Finished congestion runs, oldest first; false when none is pending. */
bool poc_logtap_pop_episode(poc_logtap_episode_t *ep);
