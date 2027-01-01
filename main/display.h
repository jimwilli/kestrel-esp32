/*
 * The status display (a 128x64 OLED on prototypes). Shows the gateway's key
 * fingerprint for approval on the administration page, and the connection
 * state. Runs in its own low-priority task, so a slow refresh never holds
 * up the GPS or Bluetooth.
 */
#ifndef DISPLAY_H
#define DISPLAY_H

/* Starts the display task if a display is found. Call after box_init(). */
void display_init(void);

#endif
