/*
 * Settings written to the "provision" partition when the board is flashed
 * (tools/provision_image.py): Wi-Fi, the MQTT broker and a provisioning
 * login. On the first boot they are moved into NVS (encrypted where the
 * chip supports it) and the partition is erased, so they do not stay in
 * flash in plain text.
 *
 * Partition layout: "KPV1", the JSON's length and its CRC-32 (both 32-bit,
 * little-endian), then the JSON: the same keys as <prefix>/gateway/<id>/config/set.
 */
#ifndef PROVISION_H
#define PROVISION_H

/* The topic prefix a provisioned gateway uses until it is approved. */
#define PROVISION_TOPIC "provision"

/* Imports and erases the provisioning data, if any. Call after config_load(). */
void provision_import(void);

#endif
