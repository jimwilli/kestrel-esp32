/* Wi-Fi, NTP and MQTT. */
#ifndef NET_H
#define NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"

/* Start Wi-Fi. Joins the saved network, then starts NTP and MQTT. */
void net_init(void);

/* Queue a message for the broker (copied). Oldest messages are dropped when
 * the queue is full. Does nothing if MQTT is not configured. */
void net_publish(const char *topic, const uint8_t *data, size_t len);

/* The setup access point, alongside the station connection. */
void net_ap(bool on, const char *ssid);

/* Scan for networks: JSON array of {"ssid","rssi","secure"}. Caller frees. */
char *net_scan_json(void);

/* Try settings without saving them: join the network and connect to the
 * broker. Blocks up to about 40 s. Writes a short result into msg. */
bool net_test(const struct config *c, char *msg, size_t n);

#endif
