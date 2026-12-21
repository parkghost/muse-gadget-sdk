#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start the non-blocking UDP syslog sink via log_tee.
 * Lines are queued in a ring buffer and transmitted by a low-priority task.
 */
bool syslog_log_init(void);

#ifdef __cplusplus
}
#endif
