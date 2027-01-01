# Secure Boot and flash encryption (ESP32-C5)

A secured gateway runs only firmware signed with one of our three Secure Boot
keys, and its flash is encrypted. It can still be flashed over USB (with
signed, pre-encrypted images) and its partitions can still be changed. Every
board shares one flash encryption key: a trade of some security for being
able to reuse boards for other firmware.

**Burning eFuses is permanent.** A mistake can make a board useless.

## What is burned

| eFuse | Value | Written by |
|---|---|---|
| KEY0 | digest of `sb-primary` (SECURE_BOOT_DIGEST0) | `secure_board.sh burn` |
| KEY1 | digest of `sb-backup-1` (SECURE_BOOT_DIGEST1) | `secure_board.sh burn` |
| KEY2 | digest of `sb-backup-2` (SECURE_BOOT_DIGEST2) | `secure_board.sh burn` |
| KEY3 | shared flash encryption key (XTS_AES_128_KEY), read-protected | `secure_board.sh burn` |
| KEY4 | unused, and can never hold a read-protected key afterwards | |
| KEY5 | NVS HMAC key, made on the chip at its first boot (before this) | firmware |
| SECURE_BOOT_EN, SPI_BOOT_CRYPT_CNT, DIS_DOWNLOAD_MANUAL_ENCRYPT, SPI_DOWNLOAD_MSPI_DIS, DIS_PAD_JTAG, DIS_USB_JTAG, SOFT_DIS_JTAG, DIS_DIRECT_BOOT, XTS_DPA_PSEUDO_LEVEL, ENABLE_SECURITY_DOWNLOAD, WR_DIS for RD_DIS and the cache/JTAG group | | the bootloader, at the first boot of secure firmware |

The keys live in `kestrel-secrets`: public keys and digests in `public/`
(checked against `public/FINGERPRINTS.txt` after burning), `sb-primary` in
esp32-dev's vTPM, the backups in `offline-only/`, the flash encryption key in
`fe/flash-encryption-key.bin.sops.json`.

## After securing

- Only images signed with a key whose digest is in KEY0-KEY2 (and not
  revoked) boot. Releases are signed with `sb-primary`.
- USB download mode is in Secure Download Mode: flash can be written but not
  read, and eFuses can no longer be read or burned with `espefuse`.
  `secure_board.sh check` then fails; that is expected.
- The chip no longer encrypts what it is sent over USB: images are encrypted
  on the host with the shared key (`secure_board.sh flash`).
- The partition table can change (it is written encrypted like the
  bootloader; otadata is encrypted too). Partitions not marked `encrypted`, such as `provision`, `nvs`
  and `cache`, are written in plain, so `provision_image.py` works as before.
- OTA images are the signed, **unencrypted** app: the running firmware
  encrypts as it writes. The OTA pipeline must sign with `tools/sign.sh`.
- JTAG is off. The USB console stays.
- Settings in NVS (encrypted with KEY5) survive.

## Procedure, per board

Build once:

    . ~/.espressif/tools/activate_idf_v6.1.1.sh
    idf.py -B build-secure -D SDKCONFIG=build-secure/sdkconfig \
      -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.c5-8mb;sdkconfig.secure" \
      set-target esp32c5 build

(16 MB boards: leave out `sdkconfig.c5-8mb`.) Then for each board:

1. Flash ordinary (unsecured) firmware and let it boot once, so it burns KEY5;
   provision it if wanted.
2. `tools/secure_board.sh check`: note the MAC; KEY0-KEY4 must be `USER`,
   KEY5 `HMAC_UP`.
3. `tools/secure_board.sh burn <MAC>` shows what will be burned;
   `tools/secure_board.sh burn <MAC> --really` burns it and checks the digests.
   The board still runs its old, unsecured firmware after this.
4. `tools/secure_board.sh first-flash build-secure` signs the images (vTPM)
   and writes them in plain. On the next boot the bootloader finds the keys,
   encrypts the bootloader, partition table and apps in place, turns on
   Secure Boot and the other protections, and restarts. Don't unplug it
   during this.

Order matters: burn the keys (step 3) **before** writing secure firmware
(step 4). A secure bootloader that boots with no keys burned makes its own:
a random flash encryption key nobody has, and a Secure Boot digest of
`sb-primary` only, with the backup slots revoked.

Later updates over USB:

    tools/secure_board.sh flash build-secure              # bootloader, table, app
    tools/secure_board.sh flash build-secure --app-only   # app (and otadata)

A board whose app doesn't verify restarts over and over, and USB may drop
out while flashing it. Hold BOOT while plugging it in: it then waits in
(Secure) Download Mode, and `secure_board.sh flash` works. Then unplug it
and plug it in again without BOOT: until it is powered off it keeps
starting in download mode, and Secure Download Mode can't start the app.

## Lost or compromised keys

- `sb-primary` lost or leaked: sign with `sb-backup-1`. Revoking KEY0
  (eFuse SECURE_BOOT_KEY_REVOKE0) must then be done by the firmware itself,
  since `espefuse` no longer works; that code is not written yet.
- Flash encryption key leaked: it protects the firmware on every board at
  once; settings stay protected by each board's own KEY5. It cannot be
  changed on burned boards.
