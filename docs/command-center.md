# Command center interface (ESP32-C5 gateways)

This describes what the gateway firmware expects of the command center:
the firmware update site, and the MQTT topics for settings and commands.
`<prefix>` is the gateway's topic prefix (default `kestrel`) and `<id>` is
its gateway id, the twelve lower-case hex digits of its Wi-Fi MAC address
(for example `3844beaa4980`).

## Firmware updates

### Manifest

The gateway is given a manifest URL (setting `ota_url`, `https://` only),
a username and password (`ota_user`, `ota_pass`), and optionally the CA
certificate of the site (`ota_ca_pem`; without it the gateway trusts the
usual public CAs). It sends the username and password with HTTP basic
authentication (`Authorization: Basic …`) on every request to the
manifest's site, without waiting for a 401.

The manifest is JSON, at most 4 KB:

```json
{
  "version": "v1.3.0",
  "url": "kestrel-esp32-v1.3.0.bin",
  "sha256": "9f2c…64 hex digits…",
  "project": "kestrel-esp32",
  "chip": "esp32c5"
}
```

| Key       | Required | Meaning |
|-----------|----------|---------|
| `version` | yes      | The firmware version, as the firmware reports it (`git describe` of its build). The gateway installs the image whenever this differs from its running version, so a lower version is installed too (a downgrade). |
| `url`     | yes      | The image: absolute (`https://…`), or relative to the manifest's URL (`/fw/x.bin` or `x.bin`). It must be https. |
| `sha256`  | yes      | SHA-256 of the whole image file, in hex (`sha256sum kestrel-esp32.bin`). |
| `project` | no       | If present, it must be `kestrel-esp32`. |
| `chip`    | no       | If present, it must be the gateway's chip (`esp32c5`). |

Serve one manifest per chip type, for example
`https://cc.example/firmware/kestrel-esp32/esp32c5/manifest.json`.

The gateway sends the credentials for the image only if the image is on the
same origin (scheme, host and port) as the manifest. An image on another
host must be readable without them, for example through a pre-signed URL.
**Redirects are not followed**: a 3xx answer is reported as an error, so
give the final URLs. Both files must be answered with 200, and the image
with a `Content-Length` if possible (the gateway then reports progress and
detects a cut-off download). The image is at most 3 MB.

### What the gateway does

1. Checks 5 minutes after starting, then every `ota_check_h` hours (0: only
   when told), and when told with the `update` command.
2. Reads the manifest. If `version` equals its own, it stops (unless the
   command had `"force": true`).
3. Downloads the image into its other app slot and checks it: the image
   header, chip, project name, length, the SHA-256 against the manifest,
   and ESP-IDF's own image check. Only then does it mark the new slot for
   the next boot and restart.
4. The new firmware runs **on trial**. When it reaches the MQTT broker it
   keeps itself and publishes a `kept` reply (below). If it restarts before
   that, or has not reached the broker 15 minutes after starting, the
   gateway goes back to the previous firmware. With no broker configured,
   it keeps the new firmware after 1 minute.

## MQTT topics

| Topic | Direction | Retained | Payload |
|---|---|---|---|
| `<prefix>/gateway/<id>/status` | from gateway | yes | `online` / `offline` (last will) / `testing` (off the broker for a `test_only` check) |
| `<prefix>/gateway/<id>/info` | from gateway | yes | JSON: firmware, Wi-Fi, cache, settings |
| `<prefix>/gateway/<id>/config/set` | to gateway | may be | JSON: settings to change (retained rules below) |
| `<prefix>/gateway/<id>/cmd` | to gateway | **no** | JSON: a command |
| `<prefix>/gateway/<id>/reply` | from gateway | no | JSON: results |
| `<prefix>/<DROP serial>`, `<prefix>/<id>` | from gateway | no | CBOR readings (README) |

The gateway subscribes to `config/set` and `cmd` with QoS 1 while the
setting `remote_config` is true. Messages may be up to 24 KB. The broker
should let only the command center publish to these topics; the gateway
itself never publishes to them.

**Commands** (`cmd`) are never taken from a retained message: publish them
with retain off.

**Settings** (`config/set`) may be retained, so a gateway that is offline
picks them up when it next connects:

* A retained settings message must carry an `id`; one without is ignored.
* The gateway acts on each `id` once. It remembers the last 16 ids (kept
  across restarts), so a retained message is not applied again on every
  reconnection. Use a new id for every change.
* A retained message must seal passwords and secret headers (below): a
  retained plain message holding `pass`, `wifi_pass`, `ota_pass` or a secret
  header value is rejected.
* An **empty** retained payload clears the message on the broker; the
  gateway ignores empty payloads. That is how to **cancel** a change that
  has not been applied yet, and how to clear one once its final reply
  (`applied`, `unchanged`, `kept`, `reverted`, `rejected`, `test ok`,
  `test failed`) has come.
* Replies for a change picked up this way come as for any other; a reply
  that cannot be sent at once (the gateway restarted, or was off the broker)
  is sent when it reconnects, and the last outcome also shows in `info`
  as `last_change`.

Settings can also arrive **sealed** to the gateway's own key, as
`{"id": ..., "sealed": {...}}`; see [provisioning.md](provisioning.md),
section 4. `info` carries the key as `"box"`.

Every request may carry `"id"` (a string up to 64 characters). It is echoed
in the replies to that request, so the command center can match them.

### Replies

```json
{"cmd": "config", "id": "req-42", "ok": true, "state": "applied", "message": "Saved and in use."}
```

`ok` is JSON true or false: false when something failed, and `message`
says what. `id` is null for replies that answer no request (a scheduled
update); trial results (`kept`, `reverted`, `moved`) carry the id of the
settings message that started the trial.

| `cmd`     | `state` values |
|-----------|----------------|
| `config`  | `rejected`, `unchanged`, `applied` (in use, no restart), `restarting` (saved; restarting), `kept` (after the restart, the broker was reached with the new settings), `reverted` (`ok` false: the new settings did not reach the broker within 5 minutes; the message gives the last error; sent with the earlier settings), `moved` (sent to the **earlier** broker and topic when the new settings moved the gateway elsewhere), `testing`, `test ok`, `test failed` (for `test_only`), `current` (answer to the `config` command; adds `"config": {…}`) |
| `update`  | `checking`, `up to date`, `downloading` (message: the URL, then `25%`, `50%`, `75%`), `installed` (restarting), `failed`, `busy`, `kept` (after the restart: the new firmware reached the broker; message: its version) |
| `restart` | `restarting` |
| `info`    | (none; the info message is republished) |

A scheduled update check (not asked for) replies only when it downloads,
installs or fails.

### Commands (`cmd`)

```json
{"cmd": "restart", "id": "a1"}
{"cmd": "update", "id": "a2"}
{"cmd": "update", "force": true, "id": "a3"}
{"cmd": "info"}
{"cmd": "config", "id": "a4"}
```

* `restart`: restarts in about 1.5 s.
* `update`: checks the manifest now and installs if the version differs
  (`force`: even if it is the same).
* `info`: republishes the retained info message.
* `config`: replies with the current settings (as in info).

### Settings (`config/set`)

A JSON object with any of the keys below. Keys that are not given keep their
values. The whole message is checked first: an unknown key, a wrong type or
an out-of-range value rejects it all, and nothing changes.

| Key | Type | Notes | Applies |
|---|---|---|---|
| `wifi_ssid` | string ≤ 32 | | restart |
| `wifi_pass` | string ≤ 64 | `""` for an open network; else 8–64 characters | restart |
| `wifi_band` | `"prefer-5"`, `"2.4"`, `"5"` | 5 GHz when available / 2.4 GHz only / 5 GHz only | restart |
| `scheme` | `"ws"`, `"wss"`, `"mqtt"`, `"mqtts"` | | restart |
| `host` | string ≤ 64 | `""`: no broker (console only) | restart |
| `port` | 1–65535 | | restart |
| `path` | string ≤ 64 | WebSocket path | restart |
| `user`, `pass` | string ≤ 64 | broker login | restart |
| `client_id` | string ≤ 64 | | restart |
| `topic` | string ≤ 64 | topic prefix; no `#` or `+`, and over MQTT one level (no `/`) | restart |
| `qos` | 0 or 1 | for readings | restart |
| `keepalive` | 10–3600 | seconds | restart |
| `ntp` | string ≤ 64 | `""`: none | restart |
| `headers` | list of `{"name", "value", "secret"}` | replaces all extra WebSocket headers; at most 10, 1 KB in all. A secret header given without `value` (or `null`) keeps its saved value. `info` and the `config` reply never show the value of a secret header, nor of one whose name contains secret, token, auth, password, key or cookie. | restart |
| `ca_pem` | string (PEM) or `""` | broker CA; `""`: public CAs | restart |
| `remote_config` | bool | false turns this interface off (setup page only, after that) | restart |
| `report_s` | 10–3600 | report window, seconds | at once |
| `sample_s` | 0–3600, ≤ `report_s` | | at once |
| `console_json` | bool | | at once |
| `ota_url` | string ≤ 192 | manifest URL, `https://`; `""`: no updates | at once |
| `ota_user`, `ota_pass` | string ≤ 64 | | at once |
| `ota_check_h` | 0–720 | hours between checks; 0: only when told | at once |
| `ota_ca_pem` | string (PEM) or `""` | update site CA; `""`: public CAs | at once |
| `test_only` | bool | see "Testing first" below; nothing is saved | — |

If any "restart" setting changes, the gateway saves everything, replies
`restarting` and restarts. The new settings run **on trial**: if the gateway
has not reached the broker 5 minutes after the restart, it restores the
settings it had before, restarts again, and replies `reverted` (with the
reason, such as a refused login or a Wi-Fi network not found) once back on
the earlier broker. A `kept` reply confirms the new settings.

**Moving to another broker or topic.** When the kept settings name another
broker (scheme, host, port or path) or topic, the `kept` reply goes to the
new place. The gateway then connects once more to the earlier broker, with
the earlier settings, and publishes there a `moved` reply (message: the new
broker and topic) and empty retained `status` and `info` messages, which
removes the gateway from the earlier broker's view. If the earlier broker
cannot be reached within 20 s, this farewell is skipped. After the farewell the gateway
reconnects with the new settings and publishes `status` (`online`) and
`info` again, so a move to the same broker by another route (for example
from `wss` through a proxy to `mqtts` on the LAN) leaves it shown as online. The new broker must
already know the gateway's login (`user`, `pass`, `client_id`): set them in
the same sealed message.

**Testing first.** Add `"test_only": true` to check settings without saving
them. The gateway replies `testing`, sets its retained status to `testing`,
leaves the broker, joins the given Wi-Fi network and connects to the given
broker, then goes back to its own settings and replies `test ok` or
`test failed` (the message says what failed). Nothing is saved. This takes
up to about a minute.

Examples:

```json
{"id": "r1", "report_s": 120, "sample_s": 60}
{"id": "r2", "ota_url": "https://cc.example/firmware/kestrel-esp32/esp32c5/manifest.json",
 "ota_user": "gw-3844beaa4980", "ota_pass": "…", "ota_check_h": 12}
{"id": "r3", "wifi_ssid": "Field-AP", "wifi_pass": "…", "wifi_band": "prefer-5"}
{"id": "r4", "headers": [{"name": "CF-Access-Client-Id", "value": "abc.access"},
                         {"name": "CF-Access-Client-Secret", "secret": true}]}
```

### Info (retained)

```json
{
  "gateway": "3844beaa4980",
  "firmware": {"project": "kestrel-esp32", "version": "v1.3.0", "idf": "v6.1.1",
               "built": "Dec 28 2026 18:40:12", "chip": "esp32c5", "partition": "ota_1",
               "update": "up to date: version v1.3.0 is running"},
  "uptime_s": 312,
  "reset": "restart",
  "wifi": {"ssid": "Aeronauts_Only", "bssid": "b0:95:75:fa:fd:32", "band": "5",
           "channel": 36, "rssi": -52},
  "cache": {"size": 10354688, "pending": 0, "dropped": 0},
  "config": {"wifi_ssid": "Aeronauts_Only", "wifi_pass_set": true, "host": "…", "…": "…",
             "headers": [{"name": "CF-Access-Client-Secret", "value": null, "secret": true}]}
}
```

`last_change` (present once a settings message has been handled) gives
the outcome of the latest one:

```json
"last_change": {"id": "r7", "ok": false, "state": "reverted",
                "message": "The new settings did not reach the broker within 5 minutes (…); the earlier settings are back."}
```

In `config`, passwords appear only as `<key>_set` (true when one is saved),
certificates as `ca_pem_set` and `ota_ca_pem_set`, and secret header values
as `null`. `cache.pending` is about how many bytes wait to be sent.
