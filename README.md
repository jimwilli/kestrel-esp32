# kestrel-esp32

ESP32 firmware that watches up to four Kestrel DROPs (D1, D2, D3, D3 Fire,
D2 Ag, D1 Probe) over Bluetooth LE and sends their readings to an MQTT
broker as CBOR, over Wi-Fi.

## What it does

* It scans continuously and connects to each DROP it hears, up to four.
* Readings and events are collected for a report window (60 s by default).
  One DROP reading is kept per sample interval (30 s by default, at whole
  multiples of it in UTC; 0 keeps every reading the DROP sends).
  At the end of each window it publishes one CBOR message per DROP, and
  optionally prints the whole window as one line of JSON on the USB console.
  Once the clock is set, windows end on whole multiples of the window in UTC.
* If a DROP disconnects, or stops sending readings for three update
  intervals, a *missed* event takes the place of the first reading that does
  not arrive. The firmware then tries to reconnect every 5 minutes for
  3 hours, recording each attempt and its result. After 3 hours it stops
  trying until the DROP is heard advertising again.
* Time comes from GPS (to microseconds with the time pulse) when there is a
  fix; otherwise from NTP once Wi-Fi is up; failing both, from the first
  DROP's clock over LiNK; before any, times are counted from boot. While GPS
  time is fresh (30 min), NTP updates are logged but not applied.
* Once the gateway's clock comes from NTP or GPS, each DROP's clock is
  read over LiNK and, if it is off by 2 s or more, set to UTC; then again
  every 24 hours and on each reconnection.
* With a GPS receiver attached, each window carries the gateway's position,
  altitude, speed and course at its end (below). A window in which no DROP
  had a reading or event still sends the position, in a message of the
  gateway's own, as long as the GPS has a fix.
* Messages wait in RAM (up to 32 KB, oldest dropped first) while the broker
  cannot be reached. With QoS 1 a message is removed only once the broker
  acknowledges it.

## Setup

On first start, or when the BOOT button is held for 3 seconds while the
board runs, the gateway opens an **open** Wi-Fi network named
`Kestrel-Setup-xxxx` (the last four hex digits of its MAC address). Join it
and open `http://192.168.4.1/` in a browser. iPhones, Macs and Windows
usually open the page by themselves. Android phones do not: the gateway
answers Android's internet check as if it had internet, because otherwise
Android leaves the network for one that does.
The network closes 10 minutes after the page was last used. DROP watching
carries on meanwhile. Anything typed on the page crosses an open network, so
use setup mode only when nobody untrusted is nearby.

The page sets:

* Wi-Fi network (with a scan) and password
* MQTT protocol (`ws`, `wss`, `mqtt`, `mqtts`), host, port, WebSocket path,
  username, password, client ID, topic prefix, QoS (0 or 1) and keep-alive
* For `wss`/`mqtts`, the CA certificate (PEM) that the server's certificate
  must chain to. Left blank, the gateway trusts ESP-IDF's bundle of common
  public root certificates instead, which suits servers with public
  certificates (such as Cloudflare's, whose issuing CA can change)
* HTTP headers (optional): up to 10 name/value pairs, 1 KB in all, sent
  when the WebSocket connection opens (`ws` and `wss` only), such as a
  Cloudflare Access service token (**Add Cloudflare Access** adds the
  `CF-Access-Client-Id` and `CF-Access-Client-Secret` rows) or an
  `Authorization` header. Values marked **Secret** are not shown again.
  Names the WebSocket handshake sets itself (`Host`, `Upgrade`,
  `Sec-WebSocket-*` and so on) are refused. Settings saved by older firmware
  with a Cloudflare token become these two headers.
* NTP server, report interval, sample interval, and whether to print JSON
  on the console

**Test** tries the settings (joins the network and connects to the broker)
and shows the result. **Save and restart** stores them in NVS and restarts.
Saved passwords and secrets are never shown; leave one blank to keep it.
Settings are stored unencrypted in the ESP32's flash, so anyone holding the
board can read them.

## MQTT topics

* `<prefix>/<DROP serial>`: one CBOR message per DROP per window (below).
* `<prefix>/<gateway id>`: the gateway's position, for a window with no DROP
  message: the same CBOR map with only keys 0, 1 (or 8), 2, 4 and 11.
* `<prefix>/gateway/<gateway id>/status`: `online` when connected; the broker
  publishes `offline` (last will) if the gateway disappears. Retained.

The gateway id is the twelve hex digits of the ESP32's Wi-Fi MAC address.

## CBOR message

A map with small integer keys:

| Key | Contents |
|---|---|
| 0 | format version (1) |
| 1 | window start, Unix seconds (UTC) |
| 8 | window start, seconds since boot (instead of 1, if the clock is not set) |
| 2 | window length, seconds |
| 3 | DROP model code (550 D1, 551 D2, 552 D3, 553 D3 Fire, 554 D2 Ag, 555 D1 Probe) |
| 4 | gateway id |
| 9 | DROP name, e.g. `D3 - 3204547` |
| 5 | measurement ids, one per column, e.g. `[1, 2, 3, 4, 7, 10]` |
| 6 | readings: rows of `[offset s, value, value, ...]`; `null` where a reading is not valid |
| 7 | events: rows of `[offset s, code, args...]` (below) |
| 10 | messages dropped for lack of memory (only if any) |
| 11 | the gateway's GPS at the window end (only if the GPS is enabled; below) |

Offsets are seconds from the window start (negative for times before it).
Values are the raw integers the DROP sends; divide by the scale:

| Id | Measurement | Unit | Scale |
|---|---|---|---|
| 1 | Temperature | °C | 100 |
| 2 | Relative humidity | % | 100 |
| 3 | Heat stress index | °C | 100 |
| 4 | Dew point | °C | 100 |
| 5 | Wet bulb temperature | °C | 100 |
| 6 | Delta T | °C | 100 |
| 7 | Station pressure | hPa | 10 |
| 8 | Barometric pressure | hPa | 10 |
| 9 | Pressure trend | hPa | 10 |
| 10 | Density altitude | m | 10 |
| 11 | Humidity ratio | g/kg | 100 |
| 12 | Moisture content | g/kg | 100 |
| 13 | Relative air density | % | 100 |
| 14 | Temperature humidity index (NRC) | | 100 |
| 15 | Temperature humidity index (Yousef) | | 100 |

Events:

| Code | Event | Args |
|---|---|---|
| 3 | found: new DROP heard, connecting | |
| 4 | watching | measurements, update interval s |
| 5 | connect failed | reason |
| 6 | missed reading | reason, offset when lost, offset of last reading (or null) |
| 7 | reconnect attempt | attempt, of |
| 8 | reconnect failed | attempt (0: on hearing it), of, reason |
| 9 | reconnected | attempt (0: on hearing it), of, seconds away |
| 10 | gave up | attempts, window s |
| 11 | heard again: connecting | |
| 12 | clock set | source (0 DROP, 1 NTP, 2 GPS with time pulse, 3 GPS without), Unix time |
| 13 | DROP clock checked and off | DROP minus UTC s, result (0 set to UTC, 1 refused, 2 no reply), refusal reason |

Reasons 0-255 are Bluetooth HCI error codes (8: signal lost, 19: closed by
the device, 21: device powered off, 22: closed by the gateway, 62: could not
connect). Others: 256 not found, 257 no readings, 258 setup failed, 259 all
connections in use, 260 other error.

## GPS

A u-blox receiver (tested with a NEO-7M) on UART1. On a XIAO ESP32-C3:

| ESP32-C3 | GPS |
|---|---|
| D6 (GPIO21, TX) | RXD |
| D7 (GPIO20, RX) | TXD |
| D10 (GPIO10) | PPS |

The receiver keeps no settings across a power cycle, so the firmware sets it
up whenever it finds it: at start, and whenever it has gone quiet and comes
back. It is found by listening at each usual baud rate (115200 first, then
9600, its power-on default), then set to:

* 115200 baud, UBX protocol in and out (no NMEA): `CFG-PRT`
* dynamic platform model Airborne <1g, read back to confirm: `CFG-NAV5`
* NAV-PVT and NAV-DOP each second, NAV-SVINFO every 5 s: `CFG-MSG`

The console shows what was found and set, and while there is no fix a
status line each minute gives the satellites in view and their best signal.
The baud rate and dynamic model are in menuconfig. The ESP32's boot ROM
prints on GPIO21 at reset; the receiver ignores it.

Key 11 of the CBOR message is a map:

| Key | Contents |
|---|---|
| 0 | state: 0 no data from the receiver, 1 no fix, 2 2D fix, 3 3D fix |
| 1 | when the position was measured, offset s from the window start (old if the fix was lost) |
| 2 | latitude, degrees x 10^7 (north positive) |
| 3 | longitude, degrees x 10^7 (east positive) |
| 4 | altitude above mean sea level, feet (3D fix only) |
| 5 | speed over ground, tenths of a knot |
| 6 | course over ground, tenths of a degree true (only when known) |
| 7 | satellites used |
| 8 | satellites in view |
| 12 | satellites in view with a signal |
| 9 | HDOP x 10 (only when known) |
| 10 | time pulses in the window (60 when locked) |

Keys 1 to 6 appear once a position has been obtained. The console JSON has
the same as a `gps` object in ordinary units.

## Build and flash

ESP-IDF v6.1. Any ESP32 with Bluetooth LE and Wi-Fi (ESP32, -S3, -C3, -C5,
-C6), 4 MB flash.

    idf.py set-target esp32c3
    idf.py build
    idf.py -p /dev/ttyACM0 flash monitor

`idf.py menuconfig` → *Kestrel DROP watcher*: console units, default report
interval, retry interval and window, the setup button's GPIO (9 on C3),
and the GPS (on or off, UART, pins, first baud rate).

## Layout

    main/watch.c        scanning, connections, reconnect schedule
    main/report.c       report windows: CBOR for MQTT, JSON for the console
    main/net.c          Wi-Fi, NTP, MQTT and its send queue
    main/setup.c        setup access point, settings page, setup button
    main/gps.c          GPS receiver: NMEA, UBX set-up, time pulse
    main/config.c       settings in NVS
    main/cbor.c         CBOR encoder
    components/kestrel  LiNK framing, checksum and DROP profile (shared with
                        jimwilli/kestrel)

The protocol documents and vendor sample code are covered by an NDA. They
are not part of this repository, and none of their text or code is
reproduced here.
