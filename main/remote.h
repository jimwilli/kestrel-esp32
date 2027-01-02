/*
 * Settings and commands over MQTT, firmware information, and the trial of
 * new settings or new firmware until the broker is reached.
 *
 *   <prefix>/gateway/<id>/config/set  settings to change (JSON)
 *   <prefix>/gateway/<id>/cmd         {"cmd": "restart" | "update" | "info" | "config"}
 *   <prefix>/gateway/<id>/reply       results (JSON)
 *   <prefix>/gateway/<id>/info        firmware, network and settings (JSON, retained)
 */
#ifndef REMOTE_H
#define REMOTE_H

#include <stddef.h>

#include "config.h"

struct cJSON;

enum { REMOTE_CONFIG = 0, REMOTE_CMD = 1, REMOTE_CONFIG_RETAINED = 2 };

void remote_init(void);

/* The broker connection is up (called from the MQTT task). */
void remote_connected(void);

/* A message on config/set or cmd. Takes data (malloc'd, zero-terminated). */
void remote_message(int kind, char *data, size_t len);

/* A message that was not accepted. */
void remote_reject(int kind, const char *why);

/* Publishes a reply: {"cmd": cmd, "id": id, "ok": ok, ...fields, "message": msg}. */
void remote_reply(const char *cmd, const char *id, int ok, const char *state, const char *msg);

/*
 * Changes c by the settings in j (the keys of config/set; "id" is skipped).
 * Returns NULL, or what is wrong. Does not validate: see config_validate().
 */
const char *remote_apply_json(const struct cJSON *j, struct config *c);

/* Saves what must survive and restarts in about a second. */
void remote_restart(const char *why);

#endif
