#pragma once

#include <stdint.h>

/* Chip, flash and PSRAM facts, logged once. */
void mem_report_boot_info(void);

/* Returns only when PSRAM is present and in the heap. Otherwise logs why
 * the firmware does not start, repeatedly, and never returns. */
void mem_report_require_psram(void);

/* One line of heap figures, tagged with the given stage name. */
void mem_report_log(const char *stage);

/* Log heap figures every period_ms from a low-priority task. */
void mem_report_start(uint32_t period_ms);
