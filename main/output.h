/* Console output: timestamps and measurement formatting. */
#ifndef OUTPUT_H
#define OUTPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kestrel/drop.h"

#define TS_LEN 24

/* Wall clock, once it has been set from a DROP. */
bool clock_is_set(void);
void clock_set_utc(const struct kl_datetime *dt);

/* Time stamp for an esp_timer time (microseconds since boot):
 * "2026-12-20T01:02:03Z", or "boot+00:01:23" before the clock is set. */
void format_ts(int64_t mono_us, char out[TS_LEN]);
/* Only the time of day ("01:02:03"), or "boot+00:01:23". */
void format_tod(int64_t mono_us, char out[TS_LEN]);

/* Print one console line: "<time>  <who>  <text>". */
void say(int64_t mono_us, const char *who, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Append " T 24.5°C" style text for one measurement. */
size_t format_measurement(const struct kl_measurement *m, char *out, size_t n);

#endif
