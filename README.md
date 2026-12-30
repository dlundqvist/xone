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

> [!NOTE]
> The [original project](https://github.com/medusalix/xone) is in maintenance mode, please refer to this one for updates and issues.
>
> Huge thanks to medusalix for all the work and creating this driver!

## Compatibility

- [x] Wired devices (via USB)
- [x] Wireless devices (with Xbox Wireless Dongle)
- [ ] Bluetooth devices (check out [`xpadneo`](https://github.com/atar-axis/xpadneo))

If the `xpad` kernel driver is built as a module, installing `xone` makes `xone_wired` load before it, so that `xone`
handles wired Xbox One and Xbox Series X|S controllers. `xpad` still handles Xbox and Xbox 360 controllers. If you only
use the Xbox Wireless Dongle, you can install in dongle-only mode (`sudo make install-dongle`) to keep using `xpad` for
all wired controllers.

## Important notes

This driver is still in active development. Use at your own risk!
If you are running `xow`, upgrading to `xone` is *highly recommended*! Uninstall `xow` first.
Always update your Xbox devices to the latest firmware version!
**Any feedback including bug reports, suggestions or ideas is [*greatly appreciated*](https://discord.gg/T3dSC3ReuS).**

## Features

- [x] Input and force feedback (rumble)
- [x] Rumble can be turned off globally (`disable_rumble`)
- [x] Trigger rumble that follows the main motors (`trigger_rumble`, off by default)
- [x] Powering off idle gamepads (`idle_timeout`, off by default)
- [x] Battery reporting (`UPower` integration)
- [x] LED control (using `/sys/class/leds`)
- [x] Audio capture/playback (through `ALSA`)
- [x] Power management (suspend/resume, and remote wakeup over USB)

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

## Wireless dongle

The Xbox Wireless Dongles, old (`045e:02e6`) and new (`045e:02fe`), and the ones built into some laptops (`045e:02f9`
in some ASUS and Lenovo laptops, `045e:091e` in the Surface Book 2), run on the kernel's `mt76x2u` driver and Mediatek's
firmware from `linux-firmware`, through the `xone_mtnet` module. No firmware from Microsoft is needed. `make install`
sets this up, and the dongle is ready once it's replugged (or, for a built-in dongle, after a reboot).

`mt76x2u` doesn't list the built-in dongles, so the udev rule adds their IDs to it. They haven't been tested with
`xone_mtnet` yet; if one doesn't work, run it on Microsoft's firmware instead (see *Using Microsoft's firmware for
the built-in dongles*).

The dongle's button and LED work as usual: press the button to start pairing, and the LED blinks while pairing, stays
on while a controller is connected, and is off otherwise.

Connected controllers are turned off when the computer goes to sleep, and after 15 minutes without input (moving a
stick or trigger, pressing a button, or headset audio). Two module parameters control the idle power-off, and both
take effect immediately when changed:

- `idle_poweroff`: `Y` (default) or `N`. With `N`, controllers stay on however long they're idle. Idle time doesn't
  build up while it's off, so turning it back on doesn't immediately power off a controller left idle meanwhile.
- `idle_timeout`: the idle time in minutes (default 15).

```
# keep controllers on while idle, for the running module
echo N | sudo tee /sys/module/xone_mtnet/parameters/idle_poweroff

# turn them off after 30 minutes instead
echo Y | sudo tee /sys/module/xone_mtnet/parameters/idle_poweroff
echo 30 | sudo tee /sys/module/xone_mtnet/parameters/idle_timeout

# make it the default from the next boot
echo 'options xone_mtnet idle_poweroff=N' | sudo tee /etc/modprobe.d/xone-mtnet-idle.conf
```

These work under kernel lockdown and enforced module signatures too (such as Nobara's EAC kernel): they're ordinary
module parameters of the signed module.

### Wake on wireless

With `xone_mtnet`, turning on a paired controller wakes the computer from suspend (the `wake` module parameter, on by
default). It works with whichever sleep mode the system uses, s2idle or S3 (deep), and has been tested with both. For
S3 the motherboard has to keep the USB port powered while asleep and allow USB devices to wake it; on some boards that
is a firmware setup option. After waking, the dongle is re-probed and the controller reconnects within a few seconds.

Known limits:

- The module uses the channel the dongle has the most transmit power on, preferring 5 GHz, and stays on it: it doesn't
  look for a quiet channel. If yours is busy, set another one with the `channel` module parameter. The channel in use is
  in `/sys/module/xone_mtnet/parameters/active_channel`.
- Your country has to allow transmitting on the channel. While none is set (`country 00` in `iw reg get`), no 5 GHz
  channel does, so the module uses 2.4 GHz, which is untested. Set your country with `sudo iw reg set <country code>`
  and replug the dongle. If you set a channel that isn't allowed, the kernel log says so.
- More than one dongle isn't supported.
- The built-in dongles (`045e:02f9`, `045e:091e`) are untested with `xone_mtnet`.
- Waking takes up to about 10 seconds longer than the controller's normal connection time, because the dongle checks
  for a controller about every 10 seconds while the computer sleeps.
- Wake on wireless relies on a small patch to Mediatek's firmware in the dongle's memory that is specific to the
  firmware build in `linux-firmware`.
- Only the Xbox One S (1708) and Elite Series 1 controllers have been tested. Wireless headset audio is untested.

### Using Microsoft's firmware for the built-in dongles

The `xone_dongle` module can still drive the built-in dongles (`045e:02f9`, `045e:091e`) with Microsoft's firmware.
The firmware can't be redistributed, so it's downloaded from Microsoft, under Microsoft's Terms of Use, and needs
`curl` and `bsdtar`. Then set `xone_dongle.ms_firmware=1` and reboot:

```shell
sudo ./install/firmware.sh
echo 'options xone_dongle ms_firmware=1' | sudo tee /etc/modprobe.d/xone-dongle-ms-firmware.conf
```

Remove that file and reboot to go back to `xone_mtnet`. The old and new dongles (`045e:02e6` and `045e:02fe`) always
use `xone_mtnet`; `xone_dongle` no longer claims them.

> [!TIP]
> The `xone-dongle.fw_override=0x0000` module parameter can be used to load a different firmware file than the one selected automatically by the driver. The value is the USB PID contained in the fw file eg. `xone_dongle_02e6.bin`

## Releases

[![Packaging status](https://repology.org/badge/vertical-allrepos/xone.svg?exclude_unsupported=1)](https://repology.org/project/xone/versions)

Feel free to package `xone` for any Linux distribution or hardware you like.
Any issues regarding the packaging should be reported to the respective maintainers.

## Building and testing

### Prerequisites

- Linux 6.5+
- Linux headers
- make and a C compiler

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

### Protocol tests
These don't need any hardware: a kernel module sends packets through a virtual
adapter. A bug can crash the kernel, so use a virtual machine. xone must not be
loaded.
```shell
make -C /lib/modules/$(uname -r)/build M=$PWD XONE_TEST=1 modules
modinfo -F depends xone_gip.ko | tr , '\n' | xargs -r sudo modprobe -a
sudo insmod xone_gip.ko
sudo insmod xone_gip_test.ko
sudo dmesg | grep xone_gip_test
```
The second `insmod` fails if a test fails.

## Installation

### Prerequisites

- Linux (kernel 6.5+ and headers)
- git, make and a C compiler
- DKMS
- iw (to set up the wireless dongle)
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

Use `install-debug` instead of `install` to enable debug logging, or `install-dongle` to skip `xone_wired` and leave
the in-tree `xpad` driver in charge of all wired controllers.

4. Plug in your Xbox devices.

### Updating

Just install it again after pulling the newest changes from the repository.

```
git pull
sudo make install
```

If you installed in dongle-only mode, run `sudo make install-dongle` instead of `sudo make install`.

Reboot after updating.

### Uninstalling

```
sudo make remove
```

This also removes the firmware for the wireless dongle. If you installed a package, use your package manager instead.

### Steam Deck/SteamOS
#### Automatic install
First, let's set a password
```bash
# (optional, skip if you've already done this in the past)
passwd deck
```
Run installation script
```bash
sudo bash -c "$(curl -fsSL https://raw.githubusercontent.com/dlundqvist/xone/master/install/steam-deck-install.sh)"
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

`xone` doesn't support Xbox 360 controllers at all, the in-tree `xpad` driver handles them. `xpad` also supports wired
Xbox One controllers, so `xone_wired` has to be loaded before it. `install/modprobe.conf` takes care of that. If `xpad`
is part of your initramfs, regenerate it after installing `xone`, and make sure that it also includes `xone_wired` and
the installed modprobe configuration.

If you only use the Xbox Wireless Dongle, install with `sudo make install-dongle` (`./install.sh --dongle-only` and then
`./install/mtnet/install.sh --dongle-only`, or build with `XONE_WIRED=0` and use `install/modprobe-dongle.conf`).
That omits `xone_wired` and leaves the in-tree `xpad` driver enabled for both Xbox 360 and wired Xbox One controllers.

## Wireless pairing

Xbox devices have to be paired to the wireless dongle. They may have to be paired again if they were used with something
else in the meantime, such as a console or Bluetooth.

Instructions for pairing your devices can be found
[here](https://support.xbox.com/en-US/help/hardware-network/controller/connect-xbox-wireless-controller-to-pc)
(see the section on *Xbox Wireless*).

## Kernel interface

### LED control

The guide button LED can be controlled via `sysfs`:

```
echo 1 | sudo tee /sys/class/leds/gip*/mode
echo 5 | sudo tee /sys/class/leds/gip*/brightness
```

Changing the LED in the above way is temporary, it will only last until the device disconnects. To apply these settings
automatically when a device connects, you can create a new `udev` rule in `/etc/udev/rules.d/50-xone.rules` with
the following content:

```
ACTION=="add", SUBSYSTEM=="leds", KERNEL=="gip*", ATTR{mode}="1", ATTR{brightness}="5"
```

Replace the wildcard (`gip*`) if you want to control the LED of a specific device.
The brightness goes from `0` to `50`, and the modes are `0` (off), `1` (on), `2` to `4` (blinking: fast, normal, slow),
`8` and `9` (fading: slow, fast). Not every device supports all of them.

### Pairing mode

The pairing mode of the dongle can be queried via `sysfs`:

```
cat /sys/module/xone_mtnet/parameters/pairing
```

You can enable (`1`) or disable (`0`) the pairing using the following command. Pairing mode ends by itself after 60
seconds or when a controller pairs.

```
echo 1 | sudo tee /sys/module/xone_mtnet/parameters/pairing
```

With Microsoft's firmware, use `/sys/bus/usb/drivers/xone-dongle/*/pairing` instead.

### Number of active clients and forcing poweroff

These are only available with Microsoft's firmware. With `xone_mtnet`, controllers are powered off automatically when
idle and when the computer sleeps (see *Wireless dongle*).

```
# show the number of connected controllers and their indices
cat /sys/bus/usb/drivers/xone-dongle/*/active_clients

# power off selected client (possible values from 0 to 15)
echo 1 | sudo tee /sys/bus/usb/drivers/xone-dongle/*/poweroff

# power off all connected clients
echo -1 | sudo tee /sys/bus/usb/drivers/xone-dongle/*/poweroff
```

## Module parameters

To set a parameter, add a line to a file in `/etc/modprobe.d`, such as `/etc/modprobe.d/xone-options.conf`:

```
options xone_gip_gamepad trigger_rumble=1 idle_timeout=10
```

Or add it to your kernel command line, for example in GRUB: `xone_gip_gamepad.trigger_rumble=1`. Reboot to apply it.

Some parameters can also be changed until the next reboot:

```
# check the current value
cat /sys/module/xone_gip_gamepad/parameters/trigger_rumble

# change it
echo 1 | sudo tee /sys/module/xone_gip_gamepad/parameters/trigger_rumble
```

### Disable rumble/vibration

`xone_gip_gamepad.disable_rumble=1` disables rumble/vibration globally. It can't be changed at runtime.

### Trigger rumble

With `xone_gip_gamepad.trigger_rumble=1`, the triggers rumble along with the main motors, stronger the further they are
pressed. It can be changed at runtime. Games can't control the triggers separately, because Linux has no interface for
that yet.

### Power off idle gamepads

`xone_gip_gamepad.idle_timeout=10` powers off gamepads after 10 minutes without input. The default is `0` (never), the
maximum is `14400` (10 days). Pressing a button or moving a trigger or stick counts as input; small stick drift does not.
It can be changed at runtime and applies to the next input.

### Firmware of the wireless dongle

`xone_dongle.fw_override=0x091e` loads `xone_dongle_091e.bin` instead of the firmware that the driver selects
automatically. The value is the USB product ID in the name of the file. It can be changed at runtime as root, and applies
when the dongle is plugged in again.

### MAC address of the wireless dongle

Some counterfeit dongles share the same MAC address, which is a problem if two of them are used near each other. You can
give the dongle on one of the PCs another address, for example with
`xone_dongle.override_mac=0x62,0x45,0xbd,0x12,0x34,0x56`. Devices only connect to addresses that start with `62:45:b`,
so keep the first three bytes and change the others. Pair your devices again afterwards. It applies to all dongles on
that PC and can't be changed at runtime.

## Troubleshooting

Install a debug build of `xone` with `sudo make install-debug` (see installation guide) and reboot. In dongle-only
mode, use `sudo ./install.sh --debug --dongle-only` instead. If you installed a package, uninstall it first.
Run `sudo dmesg` to gather logs and check for any error messages related to `xone`.
If `xone` is not being loaded automatically you might have to reboot your system.

### Error messages

- `Direct firmware load for xone_dongle_02fe.bin failed with error -2` (the number depends on the dongle)
    - A built-in dongle is set to use Microsoft's firmware, but it isn't installed. Download it (see *Using Microsoft's
      firmware for the built-in dongles*).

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
