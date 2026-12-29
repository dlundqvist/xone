#!/usr/bin/env bash

set -euo pipefail

SRC_DIR="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
WORK_DIR=/root/xone

# The new dongle runs on mt76x2u and xone_mtnet, the built-in ones on
# xone_dongle when it's asked to (and mt76x2u once udev adds their ID to it)
DONGLE_ALIAS='usb:v045Ep02FEd0000dc00dsc00dp00ic00isc00ip00in00'
BUILTIN_ALIAS='usb:v045Ep02F9d0000dc00dsc00dp00ic00isc00ip00in00'
XBOX_ONE_ALIAS='usb:v045Ep0B12d0000dc00dsc00dp00icFFisc47ipD0in00'
XBOX_360_ALIAS='usb:v045Ep028Ed0000dc00dsc00dp00icFFisc5Dip01in00'

is_loaded() {
    cut -d' ' -f1 /proc/modules | grep -qx "$1"
}

assert_not() {
    if "$@"; then
        echo "expected failure: $*" >&2
        return 1
    fi
}

run_logged() {
    local log="$1"
    shift
    if ! "$@" >"$log" 2>&1; then
        tail -n 60 "$log" >&2
        return 1
    fi
}

rm -rf "$WORK_DIR"
cp -a "$SRC_DIR" "$WORK_DIR"
cd "$WORK_DIR"

KVER="$(uname -r)"
run_logged /tmp/apt.log env DEBIAN_FRONTEND=noninteractive bash -c \
    "apt-get update && apt-get install -y --no-install-recommends dkms build-essential linux-headers-$KVER linux-modules-extra-$KVER iw"

# 1. Dongle-only DKMS install preserves in-tree xpad.
run_logged /tmp/install-dongle.log ./install.sh --dongle-only
dkms status xone | grep -q 'installed'
modinfo xone_dongle >/dev/null
assert_not modinfo xone_wired >/dev/null 2>&1
modinfo xone_mtnet >/dev/null
assert_not grep -Eq '^[[:space:]]*blacklist[[:space:]]+mt76x2u' /etc/modprobe.d/xone-blacklist.conf
assert_not grep -Eq '^[[:space:]]*(blacklist|softdep|install)[[:space:]]+xpad' /etc/modprobe.d/xone-blacklist.conf

modprobe -b "$DONGLE_ALIAS"
modprobe -b "$BUILTIN_ALIAS"
modprobe -b "$XBOX_ONE_ALIAS"
modprobe -b "$XBOX_360_ALIAS"
is_loaded mt76x2u
is_loaded xone_mtnet
is_loaded xone_dongle
is_loaded xone_gip
is_loaded xpad
assert_not is_loaded xone_wired

# 2. Default DKMS install over dongle-only adds xone_wired, which is loaded before xpad.
run_logged /tmp/install-default.log ./install.sh
dkms status xone | grep -q 'installed'
modinfo xone_dongle >/dev/null
modinfo xone_wired >/dev/null
grep -qx 'softdep xpad pre: xone_wired' /etc/modprobe.d/xone-blacklist.conf
assert_not grep -q 'blacklist xpad' /etc/modprobe.d/xone-blacklist.conf
assert_not grep -Eq '^[[:space:]]*blacklist[[:space:]]+mt76x2u' /etc/modprobe.d/xone-blacklist.conf
assert_not is_loaded xpad
# the softdep loads xone_wired too, even if it doesn't support the device
modprobe -R "$XBOX_ONE_ALIAS" | grep -qx xone_wired

modprobe -b "$DONGLE_ALIAS"
modprobe -b "$BUILTIN_ALIAS"
modprobe -b "$XBOX_ONE_ALIAS"
is_loaded mt76x2u
is_loaded xone_mtnet
is_loaded xone_dongle
is_loaded xone_wired
is_loaded xone_gip
is_loaded xpad
# USB devices are offered to the drivers in the order they were loaded
xpad_line=$(grep -n '^xpad ' /proc/modules | cut -d: -f1)
wired_line=$(grep -n '^xone_wired ' /proc/modules | cut -d: -f1)
# the last loaded module is listed first
test "$xpad_line" -lt "$wired_line"

# 2b. The xone_mtnet setup installs its udev rule and setup script, and keeps
# xone_wired loading before xpad.
run_logged /tmp/install-mtnet.log ./install/mtnet/install.sh
test -x /usr/libexec/xone-mtnet-setup
grep -q '02e6|02fe|02f9|091e' /etc/udev/rules.d/70-xone-mtnet.rules
grep -qx 'softdep xpad pre: xone_wired' /etc/modprobe.d/xone-blacklist.conf
assert_not grep -Eq '^[[:space:]]*blacklist[[:space:]]+mt76x2u' /etc/modprobe.d/xone-blacklist.conf
# the built-in dongles stay off xone_dongle unless ms_firmware is set
test "$(cat /sys/module/xone_dongle/parameters/ms_firmware)" = N
# without an interface for it, the setup script fails rather than touching anything
assert_not /usr/libexec/xone-mtnet-setup 999999 2>/dev/null

# 3. Uninstall removes DKMS modules and blacklist.
run_logged /tmp/uninstall.log ./uninstall.sh --no-firmware
status=$(dkms status xone)
test -z "$status"
test ! -e /etc/modprobe.d/xone-blacklist.conf
test ! -e /etc/udev/rules.d/70-xone-mtnet.rules
test ! -e /usr/libexec/xone-mtnet-setup
modules=$(find /lib/modules/ -name 'xone_*.ko*')
test -z "$modules"
assert_not grep '^xone_' /proc/modules

# 4. make load / make unload switches cleanly between default and XONE_WIRED=0.
run_logged /tmp/make-default.log make
modprobe xpad
modinfo -F depends xone_*.ko | tr ',' '\n' | grep -vE '^(xone_|$)' | sort -u | xargs -r modprobe -a
run_logged /tmp/make-default-load.log make load
is_loaded xone_gip
is_loaded xone_dongle
is_loaded xone_wired
assert_not is_loaded xpad

run_logged /tmp/make-dongle.log bash -c 'make XONE_WIRED=0 && make load'
is_loaded xone_gip
is_loaded xone_dongle
assert_not is_loaded xone_wired

modprobe xpad
run_logged /tmp/make-dongle-reload.log make load
is_loaded xpad
is_loaded xone_dongle
assert_not is_loaded xone_wired

run_logged /tmp/make-unload.log make unload
assert_not grep -q '^xone_' /proc/modules
is_loaded xpad
