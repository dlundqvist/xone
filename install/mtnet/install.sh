#! /usr/bin/env bash
# Sets up the wireless dongles to run on mt76x2u and xone_mtnet with MediaTek's
# firmware, including wake on wireless. Run by install.sh --mtnet, which also
# builds the modules for it (XONE_MTNET=1). --dongle-only leaves xpad in charge of
# all wired controllers. To go back, install again without --mtnet.
set -eu

case "${1:-}" in
    ''|--dongle-only)
        ;;
    *)
        echo "Unknown option: $1" >&2
        echo "Usage: $0 [--dongle-only]" >&2
        exit 1
        ;;
esac

if [ "$(id -u)" -ne 0 ]; then
    echo 'This script must be run as root!' >&2
    exit 1
fi

cd "$(dirname "$(readlink -f "$0")")"

install -D -m 755 xone-mtnet-setup /usr/libexec/xone-mtnet-setup
install -D -m 644 70-xone-mtnet.rules /etc/udev/rules.d/70-xone-mtnet.rules
if [ "${1:-}" == --dongle-only ]; then
    rm -f /etc/modprobe.d/xone-blacklist.conf
else
    install -D -m 644 modprobe.conf /etc/modprobe.d/xone-blacklist.conf
fi

udevadm control --reload
echo 'Done. Replug the dongle.'
