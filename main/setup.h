#ifndef SETUP_H
#define SETUP_H

#include <stdbool.h>

/* Watch the setup button; start setup mode now if nothing is saved. */
void setup_init(void);

/* Open the setup access point and settings page (if not already open). */
void setup_start(void);

/* True while the setup access point is open; its network name. */
bool setup_active(void);
const char *setup_ssid(void);

#endif
