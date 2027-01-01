/*
 * The gateway's X25519 key, for settings sealed to it (its MQTT login, sent
 * by the administration page when the gateway is approved). See
 * docs/provisioning.md, "Sealed settings", for the format.
 *
 * The private key is made at the first boot that finds none and kept in
 * NVS (encrypted on the C5). The public key is published in info; its
 * fingerprint is printed on the console at every boot, for the operator to
 * compare on the administration page.
 */
#ifndef BOX_H
#define BOX_H

#include <stddef.h>

struct cJSON;

/* Loads or makes the key and prints its fingerprint. Call after NVS is up. */
void box_init(void);

/* The fingerprint, XXXX-XXXX-XXXX-XXXX ("" before box_init or if it failed). */
const char *box_fingerprint(void);

/* Adds "box": {"v": 1, "pub": ..., "fp": ...} to the object (info). */
void box_info(struct cJSON *obj);

/*
 * Opens a "sealed" object sent with request id `id`. On success returns NULL
 * and sets *plain (malloc'd, zero-terminated JSON text; free it after
 * clearing it) and *len. Otherwise returns what is wrong.
 */
const char *box_open(const struct cJSON *sealed, const char *id, char **plain, size_t *len);

#ifdef CONFIG_KESTREL_BOX_SELFTEST
/* Checks the implementation against docs/box-test-vectors.json (prints PASS/FAIL). */
void box_selftest(void);
#endif

#endif
