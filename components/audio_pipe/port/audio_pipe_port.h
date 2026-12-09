/*
 * Platform layer of audio_pipe: a mutex, a binary "space available" signal
 * with timeout, a millisecond clock and the ring allocation.
 *
 *   audio_pipe_port_freertos.c  firmware (FreeRTOS, heap_caps)
 *   audio_pipe_port_posix.c     host tests (pthread, malloc)
 */

#ifndef AUDIO_PIPE_PORT_H
#define AUDIO_PIPE_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ap_port ap_port_t;

ap_port_t *ap_port_create(void);
void ap_port_destroy(ap_port_t *port);

void ap_port_lock(ap_port_t *port);
void ap_port_unlock(ap_port_t *port);

/*
 * Binary signal: ap_port_signal() latches it, ap_port_wait() consumes it or
 * returns false after timeout_ms (UINT32_MAX: no timeout). A signal given
 * before the wait is not lost.
 */
void ap_port_signal(ap_port_t *port);
bool ap_port_wait(ap_port_t *port, uint32_t timeout_ms);

uint64_t ap_port_now_ms(void);

/* Ring storage: PSRAM preferred, internal RAM as fallback. *word_only is
 * set when the storage takes 32-bit accesses only (instruction RAM): the
 * pipe then copies whole frames as 32-bit words and never reads or writes
 * single bytes there. */
void *ap_port_ring_alloc(size_t bytes, bool *word_only);
void ap_port_ring_free(void *mem);

#endif /* AUDIO_PIPE_PORT_H */
