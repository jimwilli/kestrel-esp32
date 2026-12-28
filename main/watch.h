#ifndef WATCH_H
#define WATCH_H

#include <stdint.h>

/* Set up the DROP watcher. Call after nimble_port_init(), before the host runs. */
void watch_init(void);

/*
 * Pause scanning for DROPs for up to ms milliseconds (0: resume now), so a
 * Wi-Fi scan or join gets the radio: the two share it, and a DROP scan
 * made a Wi-Fi scan of both bands take three times as long. Any task.
 */
void watch_scan_pause(uint32_t ms);

#endif
