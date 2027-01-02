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

/* The setup access point, alongside the station connection: WPA2 with the
 * password given (8 or more characters), else open. */
void net_ap(bool on, const char *ssid, const char *pass);

/* Scan for networks: JSON array of {"ssid","rssi","secure"}. Caller frees. */
char *net_scan_json(void);

/* Try settings without saving them: join the network and connect to the
 * broker. Blocks up to about 40 s. Writes a short result into msg. */
bool net_test(const struct config *c, char *msg, size_t n);

/* Publishes now, QoS 1, without the cache. Returns false if the broker is not connected. */
bool net_send(const char *topic, const char *data, size_t len, bool retain);

/* Connected to the broker / to Wi-Fi with an address. */
bool net_online(void);
bool net_has_ip(void);

/* The address on the saved network, as text; false if there is none. */
bool net_sta_ip(char *out, size_t n);

/* <prefix>/gateway/<id>/<leaf> */
void net_gateway_topic(char *out, size_t n, const char *leaf);

/* The last Wi-Fi or broker connection error, as text ("" after connecting). */
const char *net_last_error(void);

/* Connects once to the broker of settings c, publishes reply on its
 * <topic>/gateway/<id>/reply, and clears the retained status and info there. */
bool net_farewell(const struct config *c, const char *reply);

#endif
