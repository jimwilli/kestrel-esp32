# kestrel-esp32

ESP32 firmware that watches every Kestrel DROP in range (D1, D2, D3,
D3 Fire, D2 Ag, D1 Probe) over Bluetooth LE and prints their readings to the
serial console.

* It scans continuously. Each DROP it hears is connected and subscribed to,
  and DROPs heard later are added alongside the ones already watched (up to
  8 connected at once).
* Readings and events are collected for 60 seconds, then printed together
  as one line of JSON. Once the clock is set, windows end on whole UTC
  minutes. Formatted for reading here:

      {"window_start": "2026-12-21T01:02:00Z", "window_end": "2026-12-21T01:03:00Z",
       "messages": [
        {"time": "2026-12-21T01:02:05Z", "type": "reading", "device": "D3 - 3204547",
         "address": "DF:E3:40:FC:06:1C",
         "readings": {"dry_bulb": {"value": 24.5, "unit": "°C"},
                      "relative_humidity": {"value": 45.0, "unit": "%"}, ...}},
        {"time": "2026-12-21T01:02:17Z", "type": "missed", "device": "D3 - 3204547",
         "address": "DF:E3:40:FC:06:1C",
         "message": "missed reading: disconnected at ... (signal lost); last reading ..."},
        ...]}

  A reading that the device marks as not valid has `"value": null`. If a
  window holds more than 40 KB of messages, the rest are counted in
  `"dropped"`.

* If a device disconnects, or stops sending readings for three update
  intervals, a `missed` message takes the place of the first reading that
  does not arrive. The firmware then tries to reconnect every 5 minutes for
  3 hours, with a `reconnect_attempt` message for each attempt and a
  `reconnected` or `reconnect_failed` message for its result.
* After 3 hours it stops trying (`gave_up`). If the device is later heard
  advertising, it reconnects (`heard_again`) and readings resume.
* Other message types: `start`, `found`, `watching`, `connect_failed`,
  `clock`, `table_full`.
* Time stamps are UTC, taken from the first DROP's clock over the LiNK
  protocol. Before that, times show time since boot (`boot+00:00:12`).

Settings (`idf.py menuconfig` → *Kestrel DROP watcher*): units (metric with
altitude in feet, metric, or US), the report interval, the retry interval
and the retry window.

## Build and flash

ESP-IDF v6.1. Any ESP32 with Bluetooth LE (ESP32, -S3, -C3, -C5, -C6, -H2;
not the ESP32-S2).

    idf.py set-target esp32        # or esp32s3, esp32c3, ...
    idf.py build
    idf.py -p /dev/ttyUSB0 flash monitor

## Layout

    main/watch.c        scanning, connections, reconnect schedule
    main/report.c       60-second JSON reports and time stamps
    components/kestrel  LiNK framing, checksum and DROP profile (shared with
                        jimwilli/kestrel)

The protocol documents and vendor sample code are covered by an NDA. They
are not part of this repository, and none of their text or code is
reproduced here.
