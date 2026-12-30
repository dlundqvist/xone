#! /usr/bin/env bash

set -eu

get_version() {
    dkms status | grep xone | head -n 1 | tr -s ',:/' ' ' | cut -d ' ' -f 2
}

if [ "$(id -u)" -ne 0 ]; then
    echo 'This script must be run as root!' >&2
    exit 1
fi

modules=$(lsmod | grep '^xone_' | cut -d ' ' -f 1 | tr '\n' ' ')
if [ -n "$modules" ]; then
    echo "Unloading modules: $modules..."
    # shellcheck disable=SC2086
    modprobe -r -a $modules ||
        echo 'Could not unload all modules. A reboot may be required.' >&2
fi

version=$(get_version)
while [[ -n $version ]]; do
    echo -e "Uninstalling xone $version...\n"
    dkms remove -m xone -v "$version" --all

    version=$(get_version)
done

rm -rf /usr/src/xone* || true
rm -rf /etc/modprobe.d/xone-blacklist.conf || true
if [ -e /etc/udev/rules.d/70-xone-mtnet.rules ]; then
    rm -f /etc/udev/rules.d/70-xone-mtnet.rules
    udevadm control --reload || true
fi
rm -f /usr/libexec/xone-mtnet-setup || true
rm -rf /var/lib/dkms/xone* || true
echo -e "All xone versions removed\n"

[[ ${1:-} == "--no-firmware" ]] && exit 0
rm -rf /lib/firmware/xow_dongle* || true
rm -rf /lib/firmware/xone_dongle* || true
echo -e "All dongle firmwares removed\n"
