#!/bin/bash
# Secure Boot v2 and flash encryption for C5 gateways (docs/secure-boot.md).
#
#   tools/secure_board.sh check                     read the board's security eFuses
#   tools/secure_board.sh burn  <MAC> [--really]    burn KEY0-2 (Secure Boot digests) and
#                                                   KEY3 (the shared flash encryption key)
#   tools/secure_board.sh first-flash <build-dir>   sign, then write plaintext images to a
#                                                   board that has the keys but is not yet
#                                                   secured; its next boot secures it
#   tools/secure_board.sh flash <build-dir> [--app-only]
#                                                   sign, encrypt with the shared key, and
#                                                   write to a secured board
#
# Build with sdkconfig.secure (see that file). Signing uses the key in the
# vTPM (kestrel-secrets/tools/sign.sh); the flash encryption key is decrypted
# from kestrel-secrets into /dev/shm and shredded afterwards.
#
# burn without --really only shows what it would do. Burning is permanent.
# Environment: PORT (default /dev/ttyACM0), KESTREL_SECRETS (default
# ~/projects/kestrel-secrets).
. ~/.espressif/tools/activate_idf_v6.1.1.sh >/dev/null 2>&1
set -euo pipefail

PORT=${PORT:-/dev/ttyACM0}
SECRETS=${KESTREL_SECRETS:-$HOME/projects/kestrel-secrets}
CHIP=esp32c5
KEYS=(sb-primary sb-backup-1 sb-backup-2)
FE_SOPS=$SECRETS/fe/flash-encryption-key.bin.sops.json

die() { echo "error: $*" >&2; exit 1; }
umask 077
tmp=$(mktemp -d /dev/shm/secure.XXXXXX)
trap 'find "$tmp" -type f -exec shred -u {} + 2>/dev/null; rm -rf "$tmp"' EXIT

summary() {   # eFuse summary as JSON; fails on a board in Secure Download Mode
    espefuse -p "$PORT" --chip $CHIP summary --format json --file "$tmp/efuse.json" >/dev/null 2>&1 ||
        return 1
    cat "$tmp/efuse.json"
}
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]]["value"])' "$tmp/efuse.json" "$1"; }
board_mac() {
    esptool -p "$PORT" --chip $CHIP read-mac 2>/dev/null | awk '/^BASE MAC:/ {print tolower($3); exit}'
}
fe_key() {    # decrypt the shared key into $tmp/fe.bin
    [ -f "$FE_SOPS" ] || die "no $FE_SOPS"
    sops -d --output-type binary "$FE_SOPS" > "$tmp/fe.bin"
    [ "$(stat -c %s "$tmp/fe.bin")" = 32 ] || die "flash encryption key is not 32 bytes"
}
cfg() { sed -n "s/^$1=//p" "$build/sdkconfig" | tr -d '"'; }

sign_images() {   # signed bootloader and app into $tmp
    build=$1
    [ -f "$build/sdkconfig" ] || die "$build is not a build directory"
    [ "$(cfg CONFIG_SECURE_BOOT_V2_ENABLED)" = y ] && [ "$(cfg CONFIG_SECURE_FLASH_ENCRYPTION_MODE_RELEASE)" = y ] ||
        die "$build was not built with sdkconfig.secure"
    app=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["app"]["file"])' "$build/flasher_args.json")
    "$SECRETS/tools/sign.sh" "$build/bootloader/bootloader.bin" "$tmp/bootloader.bin"
    "$SECRETS/tools/sign.sh" "$build/$app" "$tmp/app.bin"
    bl_off=$(cfg CONFIG_BOOTLOADER_OFFSET_IN_FLASH)
    pt_off=$(cfg CONFIG_PARTITION_TABLE_OFFSET)
    read -r ota_off app_off < <(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["otadata"]["offset"], d["app"]["offset"])' "$build/flasher_args.json")
    [ $((bl_off + $(stat -c %s "$tmp/bootloader.bin"))) -le $((pt_off)) ] ||
        die "the signed bootloader runs into the partition table"
    cp "$build/partition_table/partition-table.bin" "$tmp/table.bin"
    cp "$build/ota_data_initial.bin" "$tmp/otadata.bin"
}

case ${1:-} in
check)
    summary >/dev/null || die "cannot read eFuses (a secured board is in Secure Download Mode: that is expected)"
    echo "MAC $(board_mac)"
    for f in KEY_PURPOSE_0 KEY_PURPOSE_1 KEY_PURPOSE_2 KEY_PURPOSE_3 KEY_PURPOSE_4 KEY_PURPOSE_5 \
             SECURE_BOOT_EN SPI_BOOT_CRYPT_CNT ENABLE_SECURITY_DOWNLOAD DIS_DOWNLOAD_MANUAL_ENCRYPT \
             DIS_USB_JTAG DIS_PAD_JTAG XTS_DPA_PSEUDO_LEVEL RD_DIS; do
        printf '%-28s %s\n' "$f" "$(field $f)"
    done
    ;;
burn)
    want=$(tr 'A-F' 'a-f' <<<"${2:-}"); [ -n "$want" ] || die "give the board's MAC (tools/secure_board.sh check)"
    really=${3:-}
    summary >/dev/null || die "cannot read eFuses"
    mac=$(board_mac); [ "$mac" = "$want" ] || die "board on $PORT is $mac, not $want"
    [ "$(field SECURE_BOOT_EN)" = False ] || die "Secure Boot is already on"
    [ "$(field SPI_BOOT_CRYPT_CNT)" = Disable ] || die "flash encryption is already on"
    for i in 0 1 2 3; do [ "$(field KEY_PURPOSE_$i)" = USER ] || die "KEY$i is already used ($(field KEY_PURPOSE_$i))"; done
    [ "$(field KEY_PURPOSE_5)" = HMAC_UP ] ||
        echo "warning: KEY5 (NVS HMAC key) is not burned; burn it first (docs/secure-boot.md)" >&2
    for k in "${KEYS[@]}"; do [ -f "$SECRETS/public/$k.pub.pem" ] || die "no public key $k"; done
    digest_args=()
    for i in 0 1 2; do digest_args+=(BLOCK_KEY$i "$SECRETS/public/${KEYS[$i]}.pub.pem" SECURE_BOOT_DIGEST$i); done
    echo "Board $mac on $PORT. Will burn:"
    for i in 0 1 2; do echo "  KEY$i  SECURE_BOOT_DIGEST$i  digest of ${KEYS[$i]}"; done
    echo "  KEY3  XTS_AES_128_KEY       shared flash encryption key (read-protected)"
    if [ "$really" != --really ]; then echo "Dry run: add --really to burn."; exit 0; fi
    espefuse -p "$PORT" --chip $CHIP --do-not-confirm burn-key-digest "${digest_args[@]}"
    fe_key
    espefuse -p "$PORT" --chip $CHIP --do-not-confirm burn-key BLOCK_KEY3 "$tmp/fe.bin" XTS_AES_128_KEY
    # Check the digests against the published ones.
    summary >/dev/null
    espefuse -p "$PORT" --chip $CHIP summary > "$tmp/summary.txt" 2>/dev/null
    for i in 0 1 2; do
        want_d=$(od -An -tx1 "$SECRETS/public/${KEYS[$i]}.digest.bin" | tr -d ' \n')
        got_d=$(grep -A3 "^BLOCK_KEY$i " "$tmp/summary.txt" | grep -oE '([0-9a-f]{2} ){31}[0-9a-f]{2}' | head -1 | tr -d ' ')
        [ "$want_d" = "$got_d" ] && echo "KEY$i matches ${KEYS[$i]}" || die "KEY$i does not match ${KEYS[$i]}"
    done
    [ "$(field KEY_PURPOSE_3)" = XTS_AES_128_KEY ] || die "KEY3 purpose is $(field KEY_PURPOSE_3)"
    (( $(field RD_DIS) & 8 )) || die "KEY3 is not read-protected"
    echo "Keys burned. Next: tools/secure_board.sh first-flash <build-dir>"
    ;;
first-flash)
    summary >/dev/null || die "cannot read eFuses: is the board already secured? Use flash."
    [ "$(field SECURE_BOOT_EN)" = False ] && [ "$(field SPI_BOOT_CRYPT_CNT)" = Disable ] ||
        die "board is already secured: use flash"
    [ "$(field KEY_PURPOSE_3)" = XTS_AES_128_KEY ] || die "KEY3 holds no flash encryption key: run burn first"
    for i in 0 1 2; do [ "$(field KEY_PURPOSE_$i)" = SECURE_BOOT_DIGEST$i ] || die "KEY$i holds no Secure Boot digest: run burn first"; done
    sign_images "${2:?build directory}"
    # no-reset: the board waits in download mode. Start its first boot by
    # opening the console (which resets it) and keep the console open: a
    # reset while it encrypts the flash can ruin the board.
    esptool -p "$PORT" --chip $CHIP --no-stub --after no-reset write-flash --flash-mode keep --flash-size keep --flash-freq keep \
        "$bl_off" "$tmp/bootloader.bin" "$pt_off" "$tmp/table.bin" "$ota_off" "$tmp/otadata.bin" "$app_off" "$tmp/app.bin"
    echo "Written. Open the console to start the first boot: the bootloader encrypts the"
    echo "flash, turns on Secure Boot and restarts. Don't unplug or reopen the port meanwhile."
    ;;
flash)
    sign_images "${2:?build directory}"
    fe_key
    enc() { espsecure encrypt-flash-data --aes-xts --keyfile "$tmp/fe.bin" --address "$1" --output "$tmp/$2.enc" "$tmp/$2.bin" >/dev/null; }
    # otadata is always encrypted (the bootloader encrypts it unconditionally).
    enc "$app_off" app; enc "$ota_off" otadata
    files=("$ota_off" "$tmp/otadata.enc" "$app_off" "$tmp/app.enc")
    if [ "${3:-}" != --app-only ]; then
        enc "$bl_off" bootloader; enc "$pt_off" table
        files=("$bl_off" "$tmp/bootloader.enc" "$pt_off" "$tmp/table.enc" "${files[@]}")
    fi
    # keep: esptool must not patch the (encrypted) headers. Secure Download Mode: no stub; --force because esptool refuses the
    # bootloader region on a Secure Boot chip otherwise.
    esptool -p "$PORT" --chip $CHIP --no-stub write-flash --force --flash-mode keep --flash-size keep --flash-freq keep "${files[@]}"
    ;;
*)
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
