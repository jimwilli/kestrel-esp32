/*
 * Report windows. Readings and events are kept compactly for one report
 * window, then sent: one CBOR message per DROP over MQTT, and (if enabled)
 * one line of JSON on the console. Once the clock is set, windows end on
 * whole multiples of the window length in UTC.
 */
#ifndef REPORT_H
#define REPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kestrel/drop.h"

#define TS_LEN 24

/* Event codes, as sent in CBOR. Do not renumber. */
enum ev_code {
    EV_START = 1,         /* a: max connections, b: retry interval s, c: retry window s */
    EV_TABLE_FULL = 2,    /* a: devices remembered */
    EV_FOUND = 3,         /* new DROP heard; connecting */
    EV_WATCHING = 4,      /* a: measurements, b: update interval s */
    EV_CONNECT_FAILED = 5,    /* a: reason */
    EV_MISSED = 6,            /* a: reason, b: time lost, c: time of last reading (0: none) */
    EV_RECONNECT_ATTEMPT = 7, /* a: attempt, b: of */
    EV_RECONNECT_FAILED = 8,  /* a: attempt (0: on hearing it), b: of, c: reason */
    EV_RECONNECTED = 9,       /* a: attempt (0: on hearing it), b: of, c: seconds away */
    EV_GAVE_UP = 10,          /* a: attempts, b: window s */
    EV_HEARD_AGAIN = 11,      /* heard advertising after giving up; connecting */
    EV_CLOCK = 12,            /* a: source (0 DROP, 1 NTP), b: Unix time */
};

/* Reasons: 0-255 are Bluetooth HCI error codes; these are our own. */
enum {
    REASON_NOT_FOUND = 0x100,     /* connection attempt timed out */
    REASON_NO_READINGS = 0x101,   /* connected, but readings stopped */
    REASON_SETUP = 0x102,         /* GATT setup failed */
    REASON_NO_CONNECTION = 0x103, /* all connections in use */
    REASON_ERROR = 0x104,         /* other error */
};

/* Who an event or reading is about. slot < 0 for the gateway itself. */
struct report_dev {
    int slot;
    const char *name, *address, *serial;
    uint16_t model;
};

void report_init(void);

/* Wall clock, once it has been set from NTP or a DROP. */
bool clock_is_set(void);
void clock_set_utc(const struct kl_datetime *dt); /* from a DROP */
void clock_set_from_system(void);                 /* system time was just set (NTP) */
void format_ts(int64_t mono_us, char out[TS_LEN]);

const char *reason_text(int reason, char *buf, size_t n);

void report_event(int64_t mono_us, const struct report_dev *d, enum ev_code code, int64_t a,
                  int64_t b, int64_t c);
void report_reading(int64_t mono_us, const struct report_dev *d, const struct kl_measurement *m,
                    const bool *have, int n);

/* Send the window if it is over. Call often (it is cheap). */
void report_tick(int64_t now_us);

#endif
