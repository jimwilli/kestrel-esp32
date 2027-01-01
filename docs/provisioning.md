# Provisioning new gateways

A board is flashed with shared defaults: a Wi-Fi network, the MQTT broker and
a **provisioning login**. On its first boot it checks in on a topic named
after its MAC address. An operator approves it on the administration page
(gas-intelligence `telemetry-admin`), which creates the gateway's own login
and sends it, with its balloon's topic, over MQTT. The gateway restarts with
its own login and stops using the provisioning one.

This document has three parts: what the gateway does, how the broker must be
set up, and what the administration page must do. The gateway topics,
settings keys and replies are in [command-center.md](command-center.md).

## 1. The gateway

### Flashing

The C5 layout has a 16 KB `provision` partition (data, subtype 0x41, at
0x24000). `tools/provision_image.py` builds its contents from a defaults file
and, with `--port`, writes them to the board and deletes the image:

    . ~/.espressif/tools/activate_idf_v6.1.1.sh
    idf.py -B build-8mb -p /dev/ttyACM0 flash        # firmware (8 MB boards)
    tools/provision_image.py ~/projects/defaults.json --port /dev/ttyACM0

The defaults file (JSON, keep it mode 600 and out of any repository):

| Key | Becomes | Notes |
|---|---|---|
| `wifi_ssid`, `wifi_pass` | `wifi_ssid`, `wifi_pass` | required: SSID |
| `mqtt_scheme`, `mqtt_host`, `mqtt_port`, `mqtt_path` | `scheme`, `host`, `port`, `path` | required: host |
| `prov_user`, `prov_pass` | `user`, `pass` | the provisioning login |
| `cf_access_client_id`, `cf_access_client_secret` | `headers` | a Cloudflare Access service token, when the broker is behind Access |
| `topic` | `topic` | default `provision` |
| `ca_pem_file` | `ca_pem` | a PEM file, for a broker with a private CA |
| `settings` | anything | other config/set keys, applied last |

The image is "KPV1", the JSON's length and CRC-32 (32-bit little-endian
each), then the JSON, which uses the config/set keys. The script prints the
settings with passwords and secret headers left out.

### First boot

1. NVS starts up. With NVS encryption (C5 builds), the first boot generates
   an HMAC key, burns it into eFuse block KEY5 read-protected, and derives
   the NVS keys from it; nothing secret is stored in flash. NVS that cannot
   be read (for example written before without encryption) is erased.
2. If the board has no saved settings, the provisioning data is checked
   (magic, length, CRC), applied to the defaults with the same code as
   config/set, checked with the same rules, and saved. Then the partition is
   erased. If the board already has settings, the provisioning data is
   erased and the settings are kept. Data that is refused is erased too, and
   the board opens its setup page as an unconfigured board does.
3. A provisioned board's MQTT **client ID is its gateway ID** (12 hex digits
   of the Wi-Fi MAC, e.g. `10bda3cf522c`), so the broker can limit the
   provisioning login to the gateway's own topics. `remote_config` is on.
4. It makes its X25519 key pair if it has none (section 4) and prints the
   key's fingerprint on the console: `Gateway <id> key fingerprint:
   XXXX-XXXX-XXXX-XXXX`, at every boot. `provision_image.py --port` restarts
   the board after flashing and prints it; give it to the operator, for
   example on a label.
5. The gateway joins the Wi-Fi and connects to the broker. It publishes
   `provision/gateway/<id>/status` (`online`, retained, with `offline` as its
   last will) and `provision/gateway/<id>/info` (retained JSON: firmware,
   Wi-Fi, cache, settings without passwords), and subscribes to
   `provision/gateway/<id>/config/set` and `.../cmd`.

While it uses the provisioning login, the gateway's readings (published to
`provision/<DROP serial>` and `provision/<id>`) are refused by the broker
and lost. A board being provisioned is not flying.

### The switch

The administration page publishes the gateway's own login and topic to
`provision/gateway/<id>/config/set`. These settings take effect after a
restart, so they run **on trial**:

1. The gateway replies on `provision/gateway/<id>/reply`:
   `{"cmd": "config", "id": "<request id>", "ok": true, "state": "restarting", ...}`.
2. It restarts with the new settings. When it reaches the broker it keeps
   them, deletes the earlier ones (the provisioning login is then gone from
   the board), and replies on `<topic>/gateway/<id>/reply`:
   `{"cmd": "config", "id": null, "ok": true, "state": "kept", ...}`.
3. If it does not reach the broker within 15 minutes, or restarts first,
   the earlier settings come back: it reappears on `provision/gateway/<id>/...`.

## 2. The broker

Mosquitto 2.1 with the dynamic security plugin, as `telemetry-admin`
already requires. The `mqtt-broker` playbook's `mosquitto.conf.j2` does not
load the plugin yet; it needs `plugin` and `plugin_opt_config_file` lines,
and the plugin's default ACL access set as the `telemetry-admin` README says
(everything denied but unsubscribe).

### The provisioning role and login

A role `provisioning` whose ACLs use `%c`, the connecting client's ID. The
plugin substitutes `%c` and `%u` only in the four pattern ACL types used
here, and `%c` must be the whole topic level, as here.

| ACL type | Topic | Allow |
|---|---|---|
| `publishClientSend` | `provision/gateway/%c/status` | yes |
| `publishClientSend` | `provision/gateway/%c/info` | yes |
| `publishClientSend` | `provision/gateway/%c/reply` | yes |
| `subscribePattern` | `provision/gateway/%c/config/set` | yes |
| `subscribePattern` | `provision/gateway/%c/cmd` | yes |
| `publishClientReceive` | `provision/gateway/%c/config/set` | yes |
| `publishClientReceive` | `provision/gateway/%c/cmd` | yes |

With `mosquitto_ctrl`:

    mosquitto_ctrl <connection options> dynsec createRole provisioning
    mosquitto_ctrl ... dynsec addRoleACL provisioning publishClientSend 'provision/gateway/%c/status' allow 0
    (... one line per row above ...)
    mosquitto_ctrl ... dynsec createClient <prov_user>          # asks for the password
    mosquitto_ctrl ... dynsec addClientRole <prov_user> provisioning

Requirements:

* **No client ID on the provisioning client.** All boards share it; each
  connects with its own gateway ID.
* **A long random password** (the gateway takes up to 64 characters). It is
  in every board's provisioning data until the first boot. It can only
  check in, but it is **not low-value**: see below.
* **Disabled except while boards are being set up** (`disableClient` /
  `enableClient`; the page can have a switch for it).
* **Not a topic user.** It is a plugin client like the gateways' logins,
  so the page lists it; it should show it as the provisioning login and not
  offer to give it topics.

What this does not stop (confirmed on a test broker): anyone holding the
provisioning login can connect with a waiting board's gateway ID and
receive what is sent to it, **including that board's new login**. The broker
cannot tell them apart, and checking the MAC does not help, since the real
board exists and the impostor uses its ID. Mosquitto drops the earlier of two
connections with the same client ID, so the real board goes offline and
online repeatedly, which the page can show. **Sealed settings** (section 4)
close this: the page encrypts the login to the board's own key, after the
operator has compared its fingerprint. Until the page seals, keep the
provisioning client disabled except while boards are being set up.

### Gateway logins

One login per gateway, made by the page when it approves one:

* Name `gw-<id>` (e.g. `gw-10bda3cf522c`), a random password of 32 to 64
  characters, and the balloon's topic as its role (the existing
  `telemetry-admin` roles allow `<topic>/#`, which covers
  `<topic>/gateway/<id>/...` and the readings on `<topic>/<serial>`).
* **Bound to its client ID**: `createClient` with `"clientid": "<id>"`, so
  the login is refused under any other client ID.

### Cloudflare Access

`telemetry.gas-balloon.racing` is behind Cloudflare Access: a WebSocket
upgrade without credentials gets 401. Gateways send a service token as
`CF-Access-Client-Id` and `CF-Access-Client-Secret` headers
(`cf_access_client_id` and `cf_access_client_secret` in the defaults file).
The Access application's policy needs a Service Auth rule for that token.
One token for all boards is simplest; it is in the provisioning data like
the provisioning login.

## 3. The administration page

`telemetry-admin` gains a **Gateways** section. Its broker login (a
password-file service login) needs, besides `$CONTROL/dynamic-security/#`:

| Access | Topic |
|---|---|
| read | `provision/gateway/+/status`, `provision/gateway/+/info`, `provision/gateway/+/reply` |
| write | `provision/gateway/+/config/set`, `provision/gateway/+/cmd` |
| write (retained, to clear) | `provision/gateway/+/status`, `provision/gateway/+/info` |
| read | `+/gateway/+/reply`, `+/gateway/+/status` |

These go in its ACL the same way its `$CONTROL` rights do (`mqtt_acl`).

### Waiting gateways

Subscribe to `provision/gateway/+/info` and `provision/gateway/+/status`
(both retained). Show, per gateway ID:

* the ID, and the MAC with colons (`10:bd:a3:cf:52:2c`), which is printed on
  the console and by esptool when the board is flashed;
* online or offline, and when it was last seen;
* from `info`: firmware version, Wi-Fi SSID and signal, uptime;
* a warning if a client `gw-<id>` exists already: the board was provisioned
  before (re-flashed), or someone is using its ID.

### Approving

The operator picks a topic (an existing one, or a new one as today) and
presses **Approve**. The page:

1. Refuses if `gw-<id>` exists (the operator deletes it first, knowingly).
2. Makes a password: 40 characters from `[A-Za-z0-9]` (within both the
   page's password rule and the gateway's 64-character limit).
3. Creates the client `gw-<id>` with `"clientid": "<id>"` and the topic's
   role, in one `$CONTROL` request.
4. Publishes to `provision/gateway/<id>/config/set`, **QoS 1, not
   retained** (the gateway ignores retained messages, and a retained one
   would leave the password on the broker):

   ```json
   {"id": "approve-<uuid>", "user": "gw-<id>", "pass": "<password>", "topic": "<topic>"}
   ```

   Other settings can go in the same message (`report_s`, `ota_url`,
   `ota_user`, `ota_pass`, ...; see command-center.md).
5. Waits for `provision/gateway/<id>/reply` with the same `id`:
   * `"ok": false, "state": "rejected"`: show `message`, delete `gw-<id>`.
   * `"state": "restarting"`: show "restarting with its own login".
   * nothing within 30 s: the board did not get it (offline?); delete
     `gw-<id>` and let the operator try again.
6. Waits up to 16 minutes for `{"cmd": "config", "state": "kept"}` on
   `<topic>/gateway/<id>/reply` (or `online` on `<topic>/gateway/<id>/status`):
   * kept: publish empty retained messages to `provision/gateway/<id>/info`
     and `.../status` to clear them, and show the gateway as provisioned;
   * not kept (it reappears on `provision/...`, or time runs out): show
     "went back to the provisioning login" and delete `gw-<id>`.

The page must never log or show the password after sending it, and logs the
approval with who made it (as it logs other changes).

### Other actions

* **Dismiss**: clear the retained `info` and `status` of a waiting gateway
  (for example a board that was flashed by mistake). It reappears the next
  time it connects.
* **New login for a provisioned gateway** (a password to rotate, or another
  topic): a client has one password, and the gateway can only receive the
  new one while the old one works. So create a new client
  (`gw-<id>-2`, bound to the same client ID), send its name and password to
  `<topic>/gateway/<id>/config/set`, and delete the old client after the
  gateway replies `kept`. The page needs write access to
  `+/gateway/+/config/set` for this; add it when this is built.

## 4. Sealed settings

The page encrypts the gateway's login to a key that only that board holds,
so that whoever else holds the provisioning login cannot read it. Version 1,
agreed with the broker session. All binary values are base64url without
padding (RFC 4648 §5). `tools/box_vectors.py` is a reference implementation
(`seal()`, `fingerprint()`, `same_fingerprint()`) and writes the test vectors
in [box-test-vectors.json](box-test-vectors.json); the firmware checks
itself against them with `CONFIG_KESTREL_BOX_SELFTEST`.

### The board's key

* An X25519 key pair (RFC 7748), made at the first boot that finds none.
  The private key is kept in NVS (encrypted on the C5), namespace `box`. It
  changes only when NVS is wiped, that is with a new setup.
* In `info`: `"box": {"v": 1, "pub": "<32 bytes>", "fp": "<fingerprint>"}`.
* **Fingerprint:** SHA-256 over `kestrel-gw-key-v1` || 0x00 || gateway ID
  (12 lowercase hex ASCII) || 0x00 || public key (32 bytes); the first 10
  bytes in RFC 4648 base32 (upper case, 16 characters), shown as 4 groups
  of 4 joined by `-`. It covers the gateway ID.

### What the page does

1. Takes `pub` from the gateway's retained `info`, checks that it decodes to
   exactly 32 bytes, and computes the fingerprint itself. It never trusts
   `info`'s `fp`: an impostor can publish its own `info`.
2. Approves only when the fingerprint the operator types matches, ignoring
   case, spaces and dashes. It decides on the gateway ID and `pub` as they
   are at that moment; if `pub` changed since it was shown, it asks again.
3. Once sealing exists, it never sends a plain login to a gateway whose
   `info` has `"box"`.

### The message

On `<prefix>/gateway/<id>/config/set`, QoS 1, not retained; nothing else
next to `id` and `sealed`:

```json
{"id": "<request id>", "sealed": {"v": 1, "epk": "<32 bytes>", "nonce": "<12 bytes>", "ct": "<ciphertext and 16-byte tag>"}}
```

* `epk`: the public half of a fresh X25519 key pair for each message;
  shared = X25519(ephemeral private, board public). An all-zero shared
  secret is refused.
* key = HKDF-SHA256(IKM = shared, salt = `epk` || board public,
  info = `kestrel-gw-provision-v1`), 32 bytes.
* AES-256-GCM with a random 12-byte nonce and a 16-byte tag.
* AAD: `kestrel-gw-provision-v1` || 0x00 || gateway ID || 0x00 || request id
  (the outer `id`, UTF-8, at most 64 characters). A message opened by another
  board, or moved to another request, fails.
* Plaintext: a JSON object of ordinary config/set keys, e.g.
  `{"user": "gw-<id>", "pass": "...", "topic": "<topic>"}`. An `id` inside it
  is ignored.

The gateway applies the plaintext exactly like a plain config/set (the same
checks, the same trial). If it cannot open the message it replies
`{"cmd": "config", "id": "<request id>", "ok": false, "state": "rejected",
"message": "Could not decrypt the sealed settings."}`. Plain config/set
still works; refusing plain passwords can be switched on later, once the
page seals.
