/*
 * Console reports. Readings and events are collected for a 60-second window
 * and then printed together as one line of JSON:
 *
 *   {"window_start":"...","window_end":"...","messages":[{...},{...}]}
 *
 * Once the clock is set, windows end on whole UTC minutes.
 */
#ifndef REPORT_H
#define REPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kestrel/drop.h"

#define TS_LEN 24

void report_init(void);

/* Wall clock, once it has been set from a DROP. */
bool clock_is_set(void);
void clock_set_utc(const struct kl_datetime *dt);

/* Time stamp for an esp_timer time (microseconds since boot):
 * "2026-12-20T01:02:03Z", or "boot+00:01:23" before the clock is set. */
void format_ts(int64_t mono_us, char out[TS_LEN]);

/* Add an event to the current window. device and address may be NULL. */
void report_event(int64_t mono_us, const char *device, const char *address,
                  const char *type, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));

/* Add a set of readings (one update from a device) to the current window.
 * Measurements with have[i] false, or that are not present and enabled,
 * are left out. */
void report_reading(int64_t mono_us, const char *device, const char *address,
                    const struct kl_measurement *m, const bool *have, int n);

/* Print the window if it is over. Call often (it is cheap). */
void report_tick(int64_t now_us);

#endif
