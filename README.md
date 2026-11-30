<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/iris-logo-dark.svg">
    <img src="assets/iris-logo-light.svg" alt="Iris-AirASIX" width="420">
  </picture>
</p>

<p align="center"><b>Wi-Fi to USB-Ethernet for QNX head units.</b></p>

<p align="center">
  <img alt="version" src="https://img.shields.io/badge/version-0.1.0-6366f1">
  <img alt="ESP-IDF" src="https://img.shields.io/badge/ESP--IDF-v5.4.2-0ea5e9">
  <img alt="target" src="https://img.shields.io/badge/target-ESP32--S3-14b8a6">
  <img alt="status" src="https://img.shields.io/badge/USB%20emulation-in%20progress-f59e0b">
</p>

---

An ESP32-S3 dongle that pretends to be an ASIX AX88772 USB Ethernet adapter (0b95:7720) for
Harman-Becker QNX head units (Audi MMI 3G+, RNS-850, Porsche PCM 3.1). It joins a home Wi-Fi
network or a phone hotspot as a client and NATs the car's traffic out over it. The head unit's
stock ASIX driver picks it up, so nothing on the unit needs patching.

```
 head unit ──USB── [ Iris: fake AX88772 ── DHCP/NAT ── Wi-Fi client ] ))) hotspot / home Wi-Fi ── internet
            10.42.0.x                                                   any upstream
```

## Status

| Part | State |
|---|---|
| Wi-Fi client: priority list, backoff, roaming, internet check | ✅ working (classic ESP32 bench) |
| NAT router + DHCP on a fixed car-side subnet | ✅ working (bench SoftAP) |
| Desktop tool: networks, settings, flashing | ✅ working |
| USB AX88772 emulation (ESP32-S3) | 🚧 next, once the S3 boards are on the bench |
| In-car test (MMI 3G+, PCM 3.1) | ⏳ after USB emulation |

## Supported head units

| Unit | How it gets online |
|---|---|
| Audi MMI 3G / 3G+ | Factory "DLink" LAN mode: `en5` becomes the default route with DHCP DNS |
| Porsche PCM 3.1 | PCM-Forge "USB Ethernet" module |
| VW RNS-850 and other Harman QNX units | Same stock `devn-asix` driver; untested |

## Hardware

Any **ESP32-S3** board with the native USB port broken out works (full-speed USB is enough;
the driver has no high-speed assumptions). Boards with an external antenna connector help in a car.
A classic ESP32 has no USB device port, so it can only run the Wi-Fi side for bench testing.

## Behaviour
- **Network list:** an ordered list of known networks, up to 16. Index 0 has the highest priority.
- **Search:** scan, then connect to the highest-priority visible network above `min_rssi`. It rescans every 4 s for the first minute (phone hotspots come up late), then every 15 s.
- **Hidden networks:** tried blind when they aren't seen by name.
- **Failures:** per-network backoff of 5 s → 120 s (30 s base for wrong passwords).
- **Roaming up:** while on a lower-priority network, it scans every `roam_interval`. It switches once a higher-priority network is at or above `roam_rssi` in 2 scans in a row, and never in the first 30 s after connecting.
- **Weak signal:** below `min_rssi` for 3 samples drops the network and searches again.
- **Internet check:** pings `inet_target`. After `inet_fail_max` failures the network is marked no_internet and skipped for `noinet_penalty` seconds, but only if another usable network exists; no internet still beats no network.
- **Car side:** fixed subnet (`car_ip`/`car_mask`) with DHCP, and a fixed DNS server so upstream network switches stay invisible to the car.
- **Bench mode (classic ESP32):** a SoftAP called `IRIS-TEST` (password `iris-test`) stands in for the car. Join it from a laptop or phone to test routing and switching.

## Build / flash
ESP-IDF v5.4.2 in WSL (`~/esp/esp-idf`):

    . ~/esp/esp-idf/export.sh
    cd /mnt/d/MMI/Iris-AirASIX && idf.py -B ~/iris-build set-target esp32 build

Flash from Windows using `flash_args` from the build dir: `python -m esptool --chip esp32 -p COM3 -b 921600 write-flash @flash_args`.

## Desktop tool
`tool/iris_tool.py` is a single-file Tkinter app; install its dependencies with `pip install -r tool/requirements.txt`. It can:
- **Networks:** add, change a password, move up or down, connect now, delete. Scan, then double-click a network in range to add it.
- **Status:** live view of state, network, signal, IP, channel, car clients and uptime.
- **Settings:** edit the firmware settings, and offer a reboot when a change needs one.
- **Firmware:** flash the firmware (esptool runs inside the tool, chip auto-detected, saved list kept) and factory reset.
- **Log:** raw log plus a command box.

Passwords never appear in the log. `--port COM3` connects on launch.

## Serial protocol
UART0, 115200 baud. One command per line, and each reply is a single `@{json}` line. See `main/console.h`.

    add "Home WiFi" "password"     add "Phone" "pw12345678" hidden
    list | scan | status | get | move <from> <to> | del <i> | clear
    connect <i> | set <key> <value> | reboot | factory

Passwords are write-only over the protocol, but they are stored in plain text in NVS (flash encryption is a later item).

## Project layout

    main/      firmware (Wi-Fi manager, NAT/DHCP car side, serial console)
    tool/      desktop tool (Tkinter)
    assets/    logo and icons; regenerate the SVGs with `python assets/gen_logo.py`
