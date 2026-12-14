#!/bin/sh
# Read the identity and boot state of the tablet recorded in the handoff.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
adb="$root/.tools/platform-tools/adb"
fastboot="$root/.tools/platform-tools/fastboot"
serial=HA227LJ3
export ADB_LIBUSB=1

adb_devices=$("$adb" devices)
state=$(printf '%s\n' "$adb_devices" | awk -v serial="$serial" '$1 == serial { print $2 }')
if [ "$state" = device ]; then
    printf 'Android device %s\n' "$serial"
    for property in ro.product.manufacturer ro.product.model ro.product.device ro.boot.hardware ro.build.fingerprint ro.boot.slot_suffix ro.boot.verifiedbootstate sys.boot_completed; do
        value=$("$adb" -s "$serial" shell getprop "$property")
        printf '%s = %s\n' "$property" "$value" | tr -d '\r'
    done
    exit 0
fi

fastboot_devices=$("$fastboot" devices)
if printf '%s\n' "$fastboot_devices" | awk -v serial="$serial" '$1 == serial { found = 1 } END { exit !found }'; then
    printf 'Fastboot device %s\n' "$serial"
    for variable in product modelname unlocked current-slot partition-size:boot_a partition-size:boot_b version-bootloader; do
        "$fastboot" -s "$serial" getvar "$variable" || exit 1
    done
    exit 0
fi

if [ "$state" = unauthorized ]; then
    printf '%s: unlock the tablet and accept the USB debugging prompt.\n' "$serial" >&2
else
    printf '%s: expected the handoff tablet in ADB or fastboot; ADB state is %s.\n' "$serial" "${state:-absent}" >&2
fi
exit 2
