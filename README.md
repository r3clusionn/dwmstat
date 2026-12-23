# dwmstat

A status bar program for dwm in one C file: the power plan, CPU and GPU temperature, brightness, volume, Bluetooth, webcam, Wi-Fi signal, battery with time left, and the clock, written to the root window name that dwm shows. Unlike status programs that redraw on a timer, it sleeps until something changes: the kernel's uevents and network link messages, a signal from the scripts that change volume or brightness, or the next half minute for the clock and temperatures. It is made for one laptop (HP OmniBook 7, Ryzen AI 9 HX 475, Gentoo with dwm, PipeWire and Bluetooth started on demand). It never starts PipeWire or bluetoothd, it only looks at whether they are running.

**Status:** working, in daily use since October 2026 on the target laptop.

![The right end of the dwm bar at 2x scale, light grey on black, each part with an icon and separated by bars: "auto:perf | 78°/55° | 50% | 100% | off | 100% | 98% | Wed 23 Dec 15:42", meaning the performance power plan chosen automatically, CPU and GPU temperature, backlight 50%, volume 100%, Bluetooth off, Wi-Fi signal 100%, battery charging at 98%, and the date and time](docs/images/bar.png)

## Features

- **Power plan** from the `powerprofile` script's state file (`/run/powerprofile`): `bal` for a plan picked by hand, `auto:bal` when it follows the charger (bat, bal, perf, game). Shown only if the file exists.
- **Temperature:** `52°/49°`, the CPU (`k10temp` Tctl) then the GPU (`amdgpu` edge), found by hwmon name and read every 30 seconds.
- **Brightness** from `/sys/class/backlight`.
- **Volume** from `wpctl` (PipeWire's default sink), with its own icon when muted; "off" when PipeWire isn't running. A stale socket from a killed daemon counts as off.
- **Bluetooth:** off, on, or the number of connected devices, read from the HCI device and its links in sysfs. No bluez libraries needed. Off without asking when the kernel's Bluetooth module isn't loaded.
- **Webcam:** "cam" while its driver (`uvcvideo`) is loaded, nothing otherwise.
- **Wi-Fi:** the signal in percent (−50 dBm or better is 100%), asked from the kernel through nl80211; "off" when no wireless link is up.
- **Battery:** percentage, an icon that fills in steps of 10% (with a lightning bolt while charging, a plug when plugged in but not charging), and the time left while discharging, from the battery's own energy and power readings, refreshed every 30 seconds and at once when the charger is plugged or unplugged.
- **Clock:** day, date and time, updated on the minute.
- **Less memory for X.** On each wakeup it reads a small piece of the screen, which makes Mesa give freed GPU buffers back (44.4 to 24.6 MiB after a burst of drawing).
- **No polling.** Between events it is blocked in `poll()`.
- **Exits with X:** when the X server goes away, so it never outlives a session.

## How to install

Requires a C compiler, make, libX11 and the Linux kernel headers. The icons need a font with the Material Design icons of [Nerd Fonts](https://www.nerdfonts.com) (Symbols Nerd Font) as a second font in dwm's `config.h`; without it they show as boxes.

```sh
git clone https://github.com/r3clusionn/dwmstat
cd dwmstat
make install            # to ~/.local/bin; PREFIX=/usr/local for system-wide
```

## How to use

Start it before dwm in `~/.xinitrc`:

```sh
dwmstat &
exec dwm
```

Anything that changes what the bar shows sends it `SIGUSR1` so the bar updates at once. These are the scripts on the target laptop:

```sh
pkill -USR1 -x dwmstat
```

| Change | Who signals |
|---|---|
| Volume, mute | `vol` (a `wpctl` wrapper bound to the volume keys) |
| Brightness | `bl` (bound to the brightness keys) |
| Audio on/off | `audio toggle` (F2), `audio ensure` from the media players |
| Bluetooth power | `bt-toggle` |
| Power plan | `powerprofile` |

Battery, power source, Wi-Fi and Bluetooth connections need no signal: they come from the kernel.

## How it works

- **One `poll()` over four descriptors:**
  - a `signalfd` for SIGUSR1 (update) and SIGTERM/SIGINT/SIGHUP (exit);
  - a `NETLINK_KOBJECT_UEVENT` socket, filtered to the `power_supply`, `rfkill` and `bluetooth` subsystems (plugging in, battery status, radio switches, Bluetooth links);
  - a socket filter on it drops the battery's own `change` uevents in the kernel: while charging, the firmware re-reports the battery about once a second, which would wake dwmstat 60 times a minute. Battery percentage and time left come from the half-minute timer instead; the charger (`ACAD`, USB-C) is a separate device and still shows at once;
  - a `NETLINK_ROUTE` socket for link changes (Wi-Fi connecting or dropping);
  - the X connection, readable when the server shuts down.
- **The timeout** is computed to land 20 ms after the next half-minute boundary, so the clock changes on time and the temperatures refresh with two wakeups a minute.
- **Volume** is the only value that needs another program (`wpctl`), so it is read only on SIGUSR1 and once a minute (not on the half-minute wakeup), never on other events. A hung `wpctl` is killed after one second.
- **The root window name** is only set when the text changed, so dwm doesn't redraw its bar for nothing.

## Measurements

On the target laptop, idle, over 60 seconds. Wakeups and CPU are from October, before the Wi-Fi signal and the screen read were added; memory and binary are from 2026-12-23:

| | |
|---|---|
| Wakeups | 5 in 60 s |
| CPU | 20 ms in 24 minutes of running |
| Memory | 455 kB PSS (352 kB private) |
| Binary | 30 kB |

For comparison, slstatus redraws every second by default (60 wakeups a minute), and its volume module starts a program on each of them.

## Verification

- `bl +5` then `bl -5` (the brightness script, which sends SIGUSR1): the root window name read back with `XFetchName` showed 75% and then 70% within 0.2 s of each.
- Wakeups and CPU measured from `/proc/PID/status` and `/proc/PID/stat` over 60 s (see Measurements).
- Charger, Wi-Fi and Bluetooth changes arrive as kernel uevents and link messages; they are in daily use but weren't re-tested for this README.

## Limits

- Linux only (netlink, signalfd, sysfs). It reads the first backlight and the first system battery it finds.
- The format and the order of the parts are in the source; change `snprintf` in `main` to rearrange them.
- Volume needs PipeWire's `wpctl`; Bluetooth reads `hci0` only.

## License

MIT (see `LICENSE`).
