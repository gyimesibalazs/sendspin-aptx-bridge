/*
 * audio_pipe platform layer for the host tests (POSIX threads).
 * Not part of the firmware build.
 */

#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdlib.h>
#include <time.h>

#include "audio_pipe_port.h"

struct ap_port {
    pthread_mutex_t mutex;
    pthread_mutex_t sig_mutex;
    pthread_cond_t sig_cond;
    bool signalled;
};

ap_port_t *ap_port_create(void)
{
    ap_port_t *port = calloc(1, sizeof(*port));
    if (port == NULL) {
        return NULL;
    }
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_mutex_init(&port->mutex, NULL);
    pthread_mutex_init(&port->sig_mutex, NULL);
    pthread_cond_init(&port->sig_cond, &attr);
    pthread_condattr_destroy(&attr);
    return port;
}

void ap_port_destroy(ap_port_t *port)
{
    if (port == NULL) {
        return;
    }
    pthread_cond_destroy(&port->sig_cond);
    pthread_mutex_destroy(&port->sig_mutex);
    pthread_mutex_destroy(&port->mutex);
    free(port);
}

void ap_port_lock(ap_port_t *port)
{
    pthread_mutex_lock(&port->mutex);
}

void ap_port_unlock(ap_port_t *port)
{
    pthread_mutex_unlock(&port->mutex);
}

void ap_port_signal(ap_port_t *port)
{
    pthread_mutex_lock(&port->sig_mutex);
    port->signalled = true;
    pthread_cond_signal(&port->sig_cond);
    pthread_mutex_unlock(&port->sig_mutex);
}

bool ap_port_wait(ap_port_t *port, uint32_t timeout_ms)
{
    struct timespec until;

    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += timeout_ms / 1000u;
    until.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&port->sig_mutex);
    while (!port->signalled) {
        if (timeout_ms == UINT32_MAX) {
            pthread_cond_wait(&port->sig_cond, &port->sig_mutex);
        } else if (pthread_cond_timedwait(&port->sig_cond, &port->sig_mutex, &until) != 0) {
            break;
        }
    }
    bool got = port->signalled;
    port->signalled = false;
    pthread_mutex_unlock(&port->sig_mutex);
    return got;
}

uint64_t ap_port_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void *ap_port_ring_alloc(size_t bytes, bool *word_only)
{
    /* The host has no word-only memory; the word path is used anyway so the
     * host tests cover the copy the firmware uses on a board without PSRAM. */
    *word_only = true;
    return malloc(bytes);
}

void ap_port_ring_free(void *mem)
{
    free(mem);
}
