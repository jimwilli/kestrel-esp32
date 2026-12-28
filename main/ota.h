/*
 * Firmware updates from an HTTPS site with HTTP basic authentication.
 *
 * The site serves a manifest (JSON) at the configured URL:
 *   {"version": "v1.2.0", "url": "kestrel-esp32.bin", "sha256": "<64 hex digits>",
 *    "project": "kestrel-esp32", "chip": "esp32c5"}       (project and chip optional)
 * url may be absolute or relative to the manifest. When the version differs
 * from the running one, the image is downloaded into the other app slot,
 * checked (SHA-256, project, chip, image), and booted. The new firmware is on
 * trial until it reaches the MQTT broker (see remote.h).
 */
#ifndef OTA_H
#define OTA_H

#include <stdbool.h>

void ota_init(void);

/* Checks for an update now (force: install even if the version is the same).
 * Results are published as replies with this request id. */
void ota_request(bool force, const char *id);

/* The update settings changed: reschedule the next check. */
void ota_settings_changed(void);

/* What the last check found, for the info message. */
const char *ota_state_text(void);

#endif
