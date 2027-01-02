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
* Messages for the broker are written to the flash cache (below) and sent
  from there, oldest first, so readings taken without a network or before a
  restart are sent later. With QoS 1 a message counts as sent only once the
  broker acknowledges it. Boards without a cache partition keep messages in
  RAM instead (up to 32 KB, oldest dropped first).

## ESP32-C5

The C5 build (branch `C5`) is for an ESP32-C5 with 16 MB or 8 MB flash and
PSRAM, such as the ESP32-C5HR8 board. It adds:

* **Firmware updates over HTTPS.** The gateway reads a manifest from an
  HTTPS site, using HTTP basic authentication, and installs a different
  version into its second app slot. It checks every so many hours, or when
  told over MQTT. The new firmware runs on trial: if it does not reach the
  MQTT broker within 15 minutes, or restarts before then, the gateway goes
  back to the previous firmware.
* **Settings over MQTT.** Every setting can be changed by publishing JSON to
  `<prefix>/gateway/<id>/config/set`. Settings that can change at once do
  (report and sample intervals, console JSON, update settings). For the
  others the gateway saves them and restarts. Settings that change the
  connection run on trial: if the broker is not reached with them within
  15 minutes, the earlier settings come back. Commands (restart, update,
  info, config) go to `<prefix>/gateway/<id>/cmd`.
* **5 GHz Wi-Fi first.** The gateway joins the network on 5 GHz when an
  access point there is no more than 15 dB weaker than the best one on
  2.4 GHz. That leaves the 2.4 GHz band to the DROPs' Bluetooth. It falls back
  to 2.4 GHz when it must. While on 2.4 GHz it looks for 5 GHz every
  30 minutes and moves when it finds a signal of -75 dBm or better. The C5
  has one radio, so Wi-Fi and Bluetooth still take turns, but 5 GHz Wi-Fi
  does not crowd the 2.4 GHz air. The band can be set to 2.4 or 5 GHz only.
  While the setup network is open, Wi-Fi stays on 2.4 GHz (the setup
  network follows the station's channel, and a phone on 2.4 GHz would be
  cut off); the chosen band applies again when it closes. Scanning for DROPs
  pauses during Wi-Fi scans and joins, because the two share the radio: a
  scan of both bands took 25 s with it running and 3 s without.
* **Encrypted settings.** NVS (settings, logins, the Wi-Fi password) is
  encrypted with keys derived from an HMAC key in eFuse block KEY5. The
  first boot generates the key and burns it, read-protected: no software can
  read it, and it never leaves the chip. Burning it is permanent; it uses
  one of the six key blocks and blocks nothing else (Secure Boot can follow
  later, but only after this key: see [docs/provisioning.md](docs/provisioning.md)).
* **Provisioning.** A board can be flashed with shared defaults (Wi-Fi,
  broker, a provisioning login) in a `provision` partition, which the first
  boot moves into the encrypted NVS and erases. The board then checks in on
  `provision/gateway/<id>/...` and is given its own login and topic over
  MQTT. See [docs/provisioning.md](docs/provisioning.md).
* **Flash cache.** A 9.9 MB partition (1.8 MB with 8 MB flash) holds every message until the broker
  acknowledges it, which is days of readings from four DROPs. If it fills up,
  the oldest sector (4 KB) is erased first. How far sending has got is saved
  every 25 messages or every minute, so after a power cut a few messages may
  be sent twice, but none are lost.

The interface for the server side (manifest, topics, settings keys) is in
[docs/command-center.md](docs/command-center.md).

Partitions (`partitions_c5.csv`, `partitions_c5_8mb.csv`): the table at
0x10000 (room for a bootloader signed for Secure Boot), NVS 64 KB, the
16 KB provisioning partition, two 3 MB app slots, and the cache. Boards
flashed with the older layout (table at 0x8000) must be flashed over USB
once: an update over the air cannot move the partition table, and the
settings start over (NVS moved, and is now encrypted). Do not offer this firmware to them as an
update: it would not find its partitions, restart before reaching the
broker, and go back to the earlier firmware. Wiring (Seeed XIAO ESP32-C5): GPS on GPIO12 / D7 (from GPS TXD), GPIO11 / D6
(to GPS RXD) and GPIO10 / D10 (PPS); I2C on GPIO23 / D4 (SDA) and GPIO24 / D5
(SCL), at 100 kHz, for a 128x64 OLED (SSD1306 or SH1106, at 0x3C or 0x3D)
and a pressure sensor. The setup button is the BOOT button (GPIO28). The
bus is scanned at each boot and the addresses found are printed. The display
shows the gateway's key fingerprint, for approval without a console, and its
connection state.

## Setup

On first start, or when the BOOT button is held for 3 seconds while the
board runs, the gateway opens a Wi-Fi network named `Kestrel-Setup-xxxx`
(the last four hex digits of its MAC address) and picks a random 8-digit
code, shown on the display (and the console). The code is the network's
WPA2 password, and the settings page asks for it before showing anything.
Join the network and open `http://192.168.4.1/` in a browser; while the
gateway is connected to its saved network, the page is also at its address
there (on the display), with the same code. iPhones, Macs and Windows
usually open the page by themselves. Android phones do not: the gateway
answers Android's internet check as if it had internet, because otherwise
Android leaves the network for one that does.
Five wrong codes lock sign-in for a minute. The network closes 10 minutes
after a signed-in browser last used the page; the code is then forgotten,
and the next setup gets a new one. DROP watching carries on meanwhile. The
page is plain HTTP: over the setup network it is protected by WPA2, but
over the saved network it crosses that network in the clear.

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
* On boards with 5 GHz Wi-Fi (C5): the band (5 GHz when available, 2.4 GHz
  only, or 5 GHz only)
* Firmware updates: manifest URL, username, password, hours between checks
  (0: only when told over MQTT), and the update site's CA certificate
* Whether to accept settings and commands over MQTT

**Test** tries the settings (joins the network and connects to the broker)
and shows the result. **Save and restart** stores them in NVS and restarts.
Saved passwords and secrets are never shown; leave one blank to keep it.
Settings are stored unencrypted in the ESP32's flash, so anyone holding the
board can read them, except in the C5 build, which encrypts them (above).
Until Secure Boot is on, someone holding a C5 board can still flash their own
firmware and have it decrypt them.
Secure Boot and flash encryption for C5 boards (only our signed firmware
runs; USB flashing still works with signed, encrypted images): see
[docs/secure-boot.md](docs/secure-boot.md), `sdkconfig.secure` and
`tools/secure_board.sh`.

## MQTT topics

* `<prefix>/<DROP serial>`: one CBOR message per DROP per window (below).
* `<prefix>/<gateway id>`: the gateway's position, for a window with no DROP
  message: the same CBOR map with only keys 0, 1 (or 8), 2, 4 and 11.
* `<prefix>/gateway/<gateway id>/status`: `online` when connected; the broker
  publishes `offline` (last will) if the gateway disappears. Retained.
* `<prefix>/gateway/<gateway id>/info`: firmware, Wi-Fi, cache and settings
  (passwords left out), as JSON. Retained; published on each connection.
* `<prefix>/gateway/<gateway id>/config/set` and `.../cmd` (to the
  gateway) and `.../reply` (from it): settings and commands; see
  [docs/command-center.md](docs/command-center.md).

Anyone who can publish to the gateway's `config/set` or `cmd` topic can
change its settings, restart it or update it, so the broker should allow
that only to the command center. Settings and commands can be turned off on
the setup page.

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
-C6), 4 MB flash; the C5 build expects 16 MB flash and PSRAM.

    idf.py set-target esp32c5
    idf.py build
    idf.py -p /dev/ttyACM0 flash monitor

C5 boards with 8 MB flash use a build directory of their own:

    idf.py -B build-8mb -D SDKCONFIG=build-8mb/sdkconfig \
        -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.c5-8mb" set-target esp32c5 build
    idf.py -B build-8mb -p /dev/ttyACM0 flash
    tools/provision_image.py ~/projects/defaults.json --port /dev/ttyACM0   # optional

NVS encryption cannot be tried with virtual eFuses: the HMAC hardware reads
only the real eFuses, so the first boot of a C5 build burns the real KEY5.

The firmware version is `git describe --always --tags --dirty` of the
checkout it was built from: tag releases (`git tag v1.2.0`) and build from a
clean checkout. The image to serve for updates is `build/kestrel-esp32.bin`;
its SHA-256 goes in the manifest (`sha256sum build/kestrel-esp32.bin`).

`idf.py menuconfig` → *Kestrel DROP watcher*: console units, default report
interval, retry interval and window, the setup button's GPIO (9 on C3),
and the GPS (on or off, UART, pins, first baud rate).

## Layout

    main/watch.c        scanning, connections, reconnect schedule
    main/report.c       report windows: CBOR for MQTT, JSON for the console
    main/net.c          Wi-Fi (5 GHz preference), NTP, MQTT and its send queue
    main/cache.c        flash cache of messages for the broker
    main/ring.c         the cache's log format (plain C; test/ring_test.c)
    main/remote.c       settings and commands over MQTT; trials
    main/ota.c          firmware updates over HTTPS
    main/setup.c        setup access point, settings page, setup button
    main/gps.c          GPS receiver: NMEA, UBX set-up, time pulse
    main/config.c       settings in NVS
    main/provision.c    first-boot import of the provisioning partition
    main/box.c          the gateway's X25519 key; sealed settings
    tools/provision_image.py  builds and flashes the provisioning data
    tools/box_vectors.py      sealed settings: reference and test vectors
    main/cbor.c         CBOR encoder
    components/kestrel  LiNK framing, checksum and DROP profile (shared with
                        jimwilli/kestrel)

The protocol documents and vendor sample code are covered by an NDA. They
are not part of this repository, and none of their text or code is
reproduced here.
