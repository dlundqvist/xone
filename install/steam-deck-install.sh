#! /usr/bin/env bash

ro_status=$(steamos-readonly status)
if [[ $ro_status == "enabled" ]]; then
    echo "Disabling readonly"
    echo ""
    # make the system read-only again however the script ends
    trap 'echo "Enabling readonly"; sudo steamos-readonly enable || exit 1' EXIT
    sudo steamos-readonly disable || exit 1
fi

if [[ $1 == "remove" ]]; then
	sudo pacman -Rcns xone-dkms || exit 1

	echo ""
	echo ""
	echo "Done!"
	echo "Just reboot your Deck :)"

	exit 0
fi

pacman-key --init
pacman-key --populate archlinux
pacman-key --populate holo

mkdir xone-install
cd xone-install || exit 1

AUR_LINK="https://aur.archlinux.org/cgit/aur.git/plain/PKGBUILD?h="
ITER=0
while [[ ! -e PKGBUILD_XONE && "$ITER" -lt 5 ]]; do
	curl "${AUR_LINK}xone-dkms" -o PKGBUILD_XONE
	ITER=$(( ITER + 1 ))
done

if [[ $ITER -eq 5 ]]; then
	echo "Error when downloading PKGBUILD for xone. Exiting..."
	exit 1
fi

ITER=0
while [[ ! -e PKGBUILD_FIRMWARE && "$ITER" -lt 5 ]]; do
	curl "${AUR_LINK}xone-dongle-firmware" -o PKGBUILD_FIRMWARE
	ITER=$(( ITER + 1 ))
done

if [[ $ITER -eq 5 ]]; then
	echo "Error when downloading PKGBUILD for xone firmware. Exiting..."
	exit 1
fi

# to ABSOLUTELY make sure we have acces when running sudo -u deck
chown -R deck:deck .
chmod 777 .

echo ""
echo "Don't worry about \"error: command failed to execute correctly\""
echo ""

# Package for the running kernel (grep fallback misses variants like -drm-exec)
linux=$(cat "/usr/lib/modules/$(uname -r)/pkgbase" 2>/dev/null || pacman -Qsq linux-neptune | grep -e "[0-9]$" | tail -n 1)
pacman -Syu --noconfirm base-devel fakeroot glibc git \
    "$linux" "$linux-headers" linux-api-headers

# Install build dependencies manually
pacman -Syu --noconfirm --asdeps dkms w3m html-xml-utils

# Remove unneeded build dependencies and the build files
cleanup() {
	pacman -Rcns --noconfirm w3m html-xml-utils

	echo ""
	echo "Again, don't worry about this ^"

	cd ..
	rm -rf xone-install
}

fail() {
	echo "Error when installing xone. Exiting..."
	cleanup
	exit 1
}

# build and install separately to avoid repeated password prompts
# xone-dkms depends on xone-dongle-firmware, so install the firmware first
sudo -u deck makepkg -Ccf -p PKGBUILD_FIRMWARE || fail
pacman -U --noconfirm --asdeps xone-dongle-firmware-*.tar.zst || fail

sudo -u deck makepkg -Ccf -p PKGBUILD_XONE || fail
pacman -U --noconfirm xone-dkms-*.tar.zst || fail

cleanup

echo ""
echo ""
echo "Done!"
echo "Just reboot your Deck :)"
