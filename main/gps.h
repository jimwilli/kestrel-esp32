/*
 * GPS receiver (u-blox, such as a NEO-7M) on a UART, with its time pulse
 * (PPS) on a GPIO. Reads NMEA RMC, GGA, GSA and GSV sentences; sets the
 * clock from GPS time.
 */
#ifndef GPS_H
#define GPS_H

#include <stdbool.h>
#include <stdint.h>

enum gps_state {
    GPS_NO_DATA = 0, /* nothing heard from the receiver */
    GPS_NO_FIX = 1,
    GPS_FIX_2D = 2,
    GPS_FIX_3D = 3,
};

struct gps_info {
    uint8_t state;      /* enum gps_state */
    bool have_pos;      /* a position has been obtained (maybe not current) */
    int64_t fix_mono;   /* esp_timer time of the last position */
    int32_t lat_e7;     /* degrees x 1e7, north positive */
    int32_t lon_e7;     /* degrees x 1e7, east positive */
    bool have_alt;      /* altitude is from a 3D fix */
    int32_t alt_ft;     /* above mean sea level, feet */
    int32_t speed_dkn;  /* over ground, tenths of a knot */
    int32_t course_dd;  /* over ground, tenths of a degree true; -1 if unknown */
    uint8_t sats_used;
    uint8_t sats_view;
    uint8_t sats_heard; /* in view with a signal */
    uint16_t hdop_x10;  /* 0 if unknown */
    uint32_t pps;       /* time pulses counted since start */
};

void gps_init(void);

/* The latest GPS state. Returns false if the GPS is not enabled. */
bool gps_get(struct gps_info *out);

#endif
