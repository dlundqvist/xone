<p align="center">
    <img src="logo.svg" alt="Logo" width="200">
</p>

<p align="center">
    <a href="https://github.com/dlundqvist/xone/releases/latest"><img src="https://img.shields.io/github/v/release/dlundqvist/xone?logo=github" alt="Release Badge"></a>
    <a href="https://discord.gg/T3dSC3ReuS"><img src="https://img.shields.io/discord/733964971842732042?label=discord&logo=discord" alt="Discord Badge"></a>
</p>

`xone` is a Linux kernel driver for Xbox One and Xbox Series X|S accessories. It serves as a modern replacement for
`xpad`, aiming to be compatible with Microsoft's *Game Input Protocol* (GIP).

> [!NOTE]
> As of December 2026, [gabrielaguiar96](https://github.com/gabrielaguiar96) helps maintain this project. [dlundqvist](https://github.com/dlundqvist) remains the owner.
>
> Changes common to all adapters are tested on a second-generation Xbox Wireless Adapter (`045e:02fe`).
> Changes specific to other hardware, such as the first-generation adapter (`045e:02e6`), third-party controllers or headsets, are merged only after someone with that hardware has tested them.
> Test reports are welcome!

> [!IMPORTANT]
> The latest release, 0.5.8, doesn't build on Linux 7.4 ([#273](https://github.com/dlundqvist/xone/issues/273)).
> Until the next release, install from `master` using the [installation guide](#installation). Remove any existing distribution package first.
>
> On Arch-based distributions, you can use `xone-dkms-git` from the AUR instead. If you already use it, rebuild and reinstall it. If you previously installed from source, run `sudo ./uninstall.sh` from the source directory first.

> [!NOTE]
> The original project is in maintenance mode, please refer to this one for updates and issues.
> 
> Huge thanks to medusalix for all the work and creating this driver!

## Compatibility

- [x] Wired devices (via USB)
- [x] Wireless devices (with Xbox Wireless Dongle)
- [ ] Bluetooth devices (check out [`xpadneo`](https://github.com/atar-axis/xpadneo))

Installing `xone` will disable the `xpad` kernel driver. If you only use the Xbox Wireless Dongle, you can install in
dongle-only mode (`sudo make install-dongle`) to keep the in-tree `xpad` driver enabled for
wired controllers. Otherwise, if you use Xbox or Xbox 360 peripherals alongside wired Xbox One controllers, install
[`xpad-noone`](https://github.com/forkymcforkface/xpad-noone) as a replacement for `xpad`.

## Important notes

This driver is still in active development. Use at your own risk!
If you are running `xow` upgrading to `xone` is *highly recommended*!
Always update your Xbox devices to the latest firmware version!
**Any feedback including bug reports, suggestions or ideas is [*greatly appreciated*](https://discord.gg/J7kgN5Wm).**

## Features

- [x] Input and force feedback (rumble)
- [x] Rumble can be turned off globally (`disable_rumble`)
- [x] Battery reporting (`UPower` integration)
- [x] LED control (using `/sys/class/leds`)
- [x] Audio capture/playback (through `ALSA`)
- [x] Power management (suspend/resume and remote/wireless wakeup)

## Supported devices

- [x] Gamepads
    - [x] Xbox One Controllers
    - [x] Xbox Series X|S Controllers
    - [x] Xbox Adaptive Controller
    - [x] Third party controllers (PowerA, PDP, etc.)
- [x] Headsets
    - [x] Xbox One Chat Headset
    - [x] Xbox One Stereo Headset (adapter or jack)
    - [x] Xbox Wireless Headset
    - [x] Third party wired and wireless headsets (SteelSeries, Razer, etc.)
- [x] Guitars & Drums
    - [x] Mad Catz Rock Band 4 Wireless Fender Stratocaster
    - [x] Mad Catz Rock Band 4 Wireless Drum Kit
    - [x] PDP Rock Band 4 Wireless Fender Jaguar
- [x] Xbox One Chatpad
- [ ] Third party racing wheels (Thrustmaster, Logitech, etc.)

## Releases

[![Packaging status](https://repology.org/badge/vertical-allrepos/xone.svg)](https://repology.org/project/xone/versions)

Feel free to package `xone` for any Linux distribution or hardware you like.
Any issues regarding the packaging should be reported to the respective maintainers.

## Building and testing

### Prerequisites

- Linux 6.5+
- Linux headers

### Automagically
Build the driver with debug flags, load modules, cleanup working directory
```shell
sudo make test
```

### Manually
Build the driver
```shell
make
# with debug
make debug
```

Load modules from the build directory
```shell
sudo make load
```

Unload all xone modules
```shell
# called automatically during load as well
sudo make unload
```

Clean all build files
```shell
make clean
```

## Installation

### Prerequisites

- Linux (kernel 5.13+ and headers)
- DKMS
- curl (for firmware download)
- bsdtar (for firmware extraction)
- For SecureBoot-enabled systems see [SecureBoot dkms guide](https://github.com/dell/dkms#secure-boot)

### Guide

1. Unplug your Xbox devices.

2. Clone the repository:

```
git clone https://github.com/dlundqvist/xone
```

3. Install `xone`:

```
cd xone
sudo make install
```

**NOTE:** You can use the `install-debug` target to enable debug logging, or `install-dongle` (`./install.sh --dongle-only`) to skip `xone_wired` and leave the in-tree `xpad` driver enabled.

4. Download the firmware for the wireless dongle (optional, makefile automatically installs firmware):

```
sudo install/firmware.sh
```
> [!NOTE]
> The `--skip-disclaimer` flag might be useful for scripting purposes.

> [!TIP]
> The `xone-dongle.fw_override=0x0000` module paramter can be used to load a different firmware file than the one selected automatically by the driver. The value is the USB PID contained in the fw file eg. `xone_dongle_02fe.bin`

5. Plug in your Xbox devices.

### Updating

Just run the install script again after pulling the newset changes from the repository.

```
git pull
sudo make install
```

If you installed in dongle-only mode, run `sudo make install-dongle` instead of `sudo make install`.

Reboot is highly suggested

### Steam Deck/SteamOS
#### Automatic install
First, let's set a password
```bash
# (optional, skip if you've already done this in the past)
passwd deck
```
Run installation script
```bash
sudo sh -c "$(curl -fsSL https://raw.githubusercontent.com/dlundqvist/xone/master/install/steam-deck-install.sh)"
```
#### Uninstall:
```bash
sudo steamos-readonly disable
sudo pacman -Rcns xone-dkms
sudo steamos-readonly enable
```
If you intentionally keep your system writable, skip both `steamos-readonly` commands.

Optionally, remove the password
```bash
# enter current one and leave the new password blank
passwd deck
```

### Using Xbox 360 controllers with xone

`xone` doesn't support Xbox 360 controllers at all. When `xone_wired` is installed, `xone` disables `xpad` because
`xpad` also handles wired Xbox One controllers.

If you only use the Xbox Wireless Dongle, install with `sudo make install-dongle` (`./install.sh --dongle-only`, or
build with `XONE_WIRED=0` and use `install/modprobe-dongle.conf`). That omits `xone_wired` and leaves the in-tree
`xpad` driver enabled for both Xbox 360 and wired Xbox One controllers.

If you also want `xone_wired` for wired Xbox One controllers alongside Xbox 360 controllers, use
[xpad-noone](https://github.com/forkymcforkface/xpad-noone) as a replacement for `xpad`.

## Wireless pairing

Xbox devices have to be paired to the wireless dongle. They will not automatically connect to the dongle if they have
been previously plugged into a USB port or used via Bluetooth.

Instructions for pairing your devices can be found
[here](https://support.xbox.com/en-US/help/hardware-network/controller/connect-xbox-wireless-controller-to-pc)
(see the section on *Xbox Wireless*).

## Kernel interface

### LED control

The guide button LED can be controlled via `sysfs`:

```
echo 2 | sudo tee /sys/class/leds/gip*/mode
echo 5 | sudo tee /sys/class/leds/gip*/brightness
```

Changing the LED in the above way is temporary, it will only last until the device disconnects. To apply these settings
automatically when a device connects, you can create a new `udev` rule in `/etc/udev/rules.d/50-xone.rules` with
the following content:

```
ACTION=="add", SUBSYSTEM=="leds", KERNEL=="gip*", ATTR{mode}="2", ATTR{brightness}="5"
```

Replace the wildcard (`gip*`) if you want to control the LED of a specific device.
The modes and the maximum brightness can vary from device to device.

### Pairing mode

The pairing mode of the dongle can be queried via `sysfs`:

```
cat /sys/bus/usb/drivers/xone-dongle/*/pairing
```

You can enable (`1`) or disable (`0`) the pairing using the following command:

```
echo 1 | sudo tee /sys/bus/usb/drivers/xone-dongle/*/pairing
```

## Number of active clients and forcing poweroff
```
# show number of connected controllers
cat /sys/bus/usb/drivers/xone-dongle/*/active_clients

# power off selected client (possible values from 0 to 15)
sudo tee /sys/bus/usb/drivers/xone-dongle/*/poweroff <<< 1

# power off all connected clients
sudo tee /sys/bus/usb/drivers/xone-dongle/*/poweroff <<< -1
```

### Disable rumble/vibration ###

You can globally disable rumble/vibration with module parameter `disable_rumble` `0|1`. Default is `0`.

Add line `options xone_gip_gamepad disable_rumble=1` to your modprobe.d folder configuration files.

or

Add `xone_gip_gamepad.disable_rumble=1` to your GRUB command-line parameter.

Reload the module or reboot if you changed the GRUB parameter.

```
# You can check if the feature is on/off
cat /sys/module/xone_gip_gamepad/parameters/disable_rumble
```

### Power off idle gamepads ###

You can make gamepads power off after a number of minutes without input with module parameter `idle_timeout`. Default is `0` (never).
Pressing a button or moving a trigger or stick counts as input; small stick drift does not.

Add line `options xone_gip_gamepad idle_timeout=10` to your modprobe.d folder configuration files.

or

Add `xone_gip_gamepad.idle_timeout=10` to your GRUB command-line parameter.

The value can also be changed at runtime and applies to the next input:

```
# check the current value
cat /sys/module/xone_gip_gamepad/parameters/idle_timeout

# change it until the next reboot
sudo tee /sys/module/xone_gip_gamepad/parameters/idle_timeout <<< 10
```

## Troubleshooting

Uninstall the release version and install a debug build of `xone` (see installation guide).
Run `sudo dmesg` to gather logs and check for any error messages related to `xone`.
If `xone` is not being loaded automatically you might have to reboot your system.

### Error messages

- `Direct firmware load for xow_dongle.bin failed with error -2`
    - Download the firmware for the wireless dongle (see installation guide).

### Input issues

You can use `evtest` and `fftest` to check the input and force feedback functionality of your devices.

### Other problems

Please join the [Discord server](https://discord.gg/T3dSC3ReuS) in case of any other problems.

## License

`xone` is released under the [GNU General Public License, Version 2](LICENSE).

```
Copyright (C) 2021 Severin von Wnuck-Lipinski

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.
```
