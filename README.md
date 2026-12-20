# kestrel-esp32

ESP32 firmware that watches every Kestrel DROP in range (D1, D2, D3,
D3 Fire, D2 Ag, D1 Probe) over Bluetooth LE and prints their readings to the
serial console.

* It scans continuously. Each DROP it hears is connected and subscribed to,
  and DROPs heard later are added alongside the ones already watched (up to
  8 connected at once).
* Every update from a device prints one line:

      2026-12-20T01:02:05Z  D3 - 3204547  T 24.5°C  RH 45.0%  HI 23.5°C  DP 11.8°C  SP 1013.4 hPa  DA 1284 ft

* If a device disconnects, or stops sending readings for three update
  intervals, a `MISSED reading` line is printed in place of the first
  reading that does not arrive. The firmware then tries to reconnect every
  5 minutes for 3 hours, printing each attempt and whether it worked:

      ...  D3 - 3204547  MISSED reading: disconnected at 01:02:07Z (signal lost); last reading 01:02:05Z. Reconnecting every 5 min for 3 h
      ...  D3 - 3204547  RECONNECT attempt 1 of 36
      ...  D3 - 3204547  RECONNECT attempt 1 of 36 failed (not found)

* After 3 hours it stops trying (`GAVE UP`). If the device is later heard
  advertising, it reconnects and resumes printing readings.
* Time stamps are UTC, taken from the first DROP's clock over the LiNK
  protocol. Until then, lines show time since boot (`boot+00:00:12`).

Settings (`idf.py menuconfig` → *Kestrel DROP watcher*): units (metric with
altitude in feet, metric, or US), the retry interval and the retry window.

## Build and flash

ESP-IDF v6.1. Any ESP32 with Bluetooth LE (ESP32, -S3, -C3, -C5, -C6, -H2;
not the ESP32-S2).

    idf.py set-target esp32        # or esp32s3, esp32c3, ...
    idf.py build
    idf.py -p /dev/ttyUSB0 flash monitor

## Layout

    main/watch.c        scanning, connections, reconnect schedule
    main/output.c       time stamps and reading format
    components/kestrel  LiNK framing, checksum and DROP profile (shared with
                        jimwilli/kestrel)

The protocol documents and vendor sample code are covered by an NDA. They
are not part of this repository, and none of their text or code is
reproduced here.
