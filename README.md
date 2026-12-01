<p align="center">
  <img src="assets/iris-logo.svg" alt="Iris-AirASIX" width="420">
</p>

<p align="center"><b>Wi-Fi to USB-Ethernet for QNX head units.</b></p>

<p align="center">
  <img alt="version" src="https://img.shields.io/badge/version-0.1.0-6366f1">
  <img alt="ESP-IDF" src="https://img.shields.io/badge/ESP--IDF-v5.4.2-0ea5e9">
  <img alt="target" src="https://img.shields.io/badge/target-ESP32--S3-14b8a6">
  <img alt="status" src="https://img.shields.io/badge/Porsche%20PCM%203.1-online%20in%20the%20car-14b8a6">
</p>

<p align="center">
  <a href="https://pages.hausofdub.com/dspl1236/Iris-AirASIX/"><b>Install the firmware from your browser</b></a>
  &nbsp;·&nbsp;
  <a href="https://pages.hausofdub.com/dspl1236/Iris-AirASIX/guide.html"><b>User guide</b></a>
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
| USB AX88772 emulation (ESP32-S3) | ✅ Windows inbox driver: DHCP, NAT, internet; 7.5 Mbit/s down / 5.5 up, 0 errors |
| Phone setup: hotspot `Iris-Setup-XXXX` + admin page with login | ✅ working (S3; tested from a Linux Wi-Fi client, not a phone yet) |
| Porsche PCM 3.1 in the car (958.2 Cayenne) | ✅ online: ping 1.1.1.1 18 ms, HTTP OK, ~4 Mbit/s to the LAN (2026-12-01) |
| Audi MMI 3G+ / RNS-850 in the car | ⏳ not run yet |

## Supported head units

| Unit | How it gets online |
|---|---|
| Audi MMI 3G / 3G+ | Factory "DLink" LAN mode: `en5` becomes the default route with DHCP DNS |
| Porsche PCM 3.1 | PCM-Forge "USB Ethernet" module |
| VW RNS-850 and other Harman QNX units | Same stock `devn-asix` driver; untested |

## Hardware

Any **ESP32-S3** board with the native USB port broken out works (full-speed USB is enough;
the driver has no high-speed assumptions). Boards with an external antenna connector help in a car.

Full-speed USB (12 Mbit/s raw) is the ceiling: about 7.5 Mbit/s down and 5.5 up through Iris.

**S3 Super Mini:** its chip antenna loses about 75 % of transmitted frames at 20 dBm, silently, which
crushes uploads. At 15 dBm or less everything gets through, so `tx_power` defaults to 60 (quarter
dBm) on S3 builds.
A classic ESP32 has no USB device port, so it can only run the Wi-Fi side for bench testing.

## Behaviour
- **Network list:** an ordered list of known networks, up to 16. Index 0 has the highest priority.
- **Search:** scan, then connect to the highest-priority visible network above `min_rssi`. It rescans every 4 s for the first minute (phone hotspots come up late), then every 15 s.
- **Hidden networks:** tried blind when they aren't seen by name.
- **Failures:** per-network backoff of 5 s → 120 s (30 s base for wrong passwords).
- **Roaming up:** while on a lower-priority network, it scans every `roam_interval`. It switches once a higher-priority network is at or above `roam_rssi` in 2 scans in a row, and never in the first 30 s after connecting.
- **Weak signal:** below `min_rssi` for 3 samples drops the network and searches again.
- **Internet check:** pings `inet_target`. After `inet_fail_max` failures the network is marked no_internet and skipped for `noinet_penalty` seconds, but only if another usable network exists; no internet still beats no network.
- **Remote access to the head unit:** mark your own networks trusted (`trust <i> 1`). While Iris
  is on a trusted network it forwards `fwd_ports` (telnet 23 by default) from its upstream address to
  the head unit (`fwd_host`, the first DHCP lease, 10.42.0.2), so `telnet <Iris's IP>` from the house
  lands on the MMI/PCM. On any other network nothing reaches the head unit: outbound NAT only.
- **Car side:** fixed subnet (`car_ip`/`car_mask`) with DHCP, and a fixed DNS server so upstream network switches stay invisible to the car.
- **Bench mode (classic ESP32):** a SoftAP called `IRIS-TEST` (password `iris-test`) stands in for the car. Join it from a laptop or phone to test routing and switching.

## Build / flash
ESP-IDF v5.4.2 in WSL (`~/esp/esp-idf`):

    . ~/esp/esp-idf/export.sh
    cd /mnt/d/MMI/Iris-AirASIX
    idf.py -B ~/iris-s3 -D SDKCONFIG=$HOME/iris-s3.sdkconfig -D IDF_TARGET=esp32s3 build   # the dongle
    idf.py -B ~/iris-build set-target esp32 build                                         # classic ESP32 bench

Flash from Windows using `flash_args` from the build dir:
`python -m esptool --chip esp32s3 -p COM5 -b 460800 write-flash @flash_args`.

A new S3 board: hold BOOT while plugging it in, then flash. After that the USB port is the
AX88772 (`usb_eth 1`), so there is no USB console. To reflash, send `flashmode` over the TCP
console: the board reboots into ROM download mode, a COM port appears, and esptool flashes it
with `--before no-reset`.

## Web flasher and user guide

`web/` is a static site: `index.html` flashes Iris from Chrome or Edge using
[ESP Web Tools](https://esphome.github.io/esp-web-tools/) (Web Serial; loaded from unpkg), and
`guide.html` is the end-user guide (setup from a phone, car install, BOOT button, troubleshooting).

    tool/build_web.sh            # in WSL: build both targets, stage web/firmware + web/manifest.json
    tool/build_web.sh --no-build # stage the last builds
    python -m http.server 8765 --directory web   # Web Serial needs https or localhost

The manifest lists each image as three parts at their own offsets (bootloader, partition table, app)
rather than one merged file: a merged image fills the NVS gap with 0xFF and would wipe the saved
networks and login on every update. `web/firmware/` and `web/manifest.json` are generated but
committed: the hosted copy is published straight from `web/`, so rerun `tool/build_web.sh` and commit
when releasing.

Hosted at **[pages.hausofdub.com/dspl1236/Iris-AirASIX](https://pages.hausofdub.com/dspl1236/Iris-AirASIX/)** ([guide](https://pages.hausofdub.com/dspl1236/Iris-AirASIX/guide.html); the `haus-pages` registry
publishes `web/` hourly at :20, on a push to haus-pages, or on a manual run of its Deploy Pages workflow).
The installer picks the build by chip: ESP32-S3 = the dongle, classic ESP32 = the `IRIS-TEST` bench build.

## Setup and admin page

A blank dongle opens a Wi-Fi hotspot called **`Iris-Setup-XXXX`** (the end of its MAC). It's open
unless `setup_pass` is set. Join it with a phone and the "sign in to network" page pops up by itself:
the hotspot's DNS answers every name with `192.168.4.1`, and every other URL redirects to the admin
page. Log in with **Iris / Iris**, add your phone's hotspot and your home Wi-Fi, and change the login.

The page shows status, saved networks (order, trust, use, forget), scan + add, the main settings,
the login, and reboot.

- **When the hotspot is up:**
  - no networks are saved;
  - optionally, no saved network has been found for `setup_auto` seconds (default **0 = off**, so a
    phone hotspot left off on a trip never opens setup; settings v6 resets an old 120 to 0 once);
  - **BOOT** was pressed (15 min);
  - or `setup on` was sent on the console.
- **When it goes down:** "Close it now" on the page shuts it at once. Otherwise it stays up while a
  phone is on it and goes down a minute after it is no longer needed. While a phone is on it, Iris
  scans only every 30 s, because each scan leaves the hotspot's channel for about 1.5 s.
- **Where the page answers (port 80):** the setup hotspot (`http://192.168.4.1/`), the car side
  (`http://10.42.0.1/`), and a trusted upstream network (`http://<Iris's IP>/`). On any other
  network it refuses.
- **Login:**
  - 5 wrong tries lock it for 30 s, doubling up to 8 min;
  - sessions end after 30 min idle;
  - changing the login logs everyone else out;
  - a reminder shows while the login is still the default Iris / Iris.
- **Factory reset:** hold **BOOT** for 10 s. Networks, settings and the login go back to new.
- **Classic ESP32 bench (`test_ap 1`):** the one SoftAP is the car side, so there is no setup
  hotspot. The admin page is at `http://10.42.0.1/` on `IRIS-TEST`.

## Consoles
- **S3 in USB-Ethernet mode:** TCP port 2323 on `10.42.0.1`, from the PC or head unit the dongle
  is plugged into. Same protocol as serial. The upstream Wi-Fi side is refused unless
  `console_lan` is 1, because the console can add networks, factory-reset and force flashmode.
- **Classic ESP32, or an S3 with `usb_eth 0`:** serial, below.

## Desktop tool
`tool/iris_tool.py` is a single-file Tkinter app; install its dependencies with `pip install -r tool/requirements.txt`. It can:
- **Networks:** add, change a password, move up or down, connect now, delete. Scan, then double-click a network in range to add it.
- **Status:** live view of state, network, signal, IP, channel, car clients and uptime.
- **Settings:** edit the firmware settings, and offer a reboot when a change needs one.
- **Firmware:** flash the firmware (esptool runs inside the tool, chip auto-detected, saved list kept) and factory reset.
- **Log:** raw log plus a command box.

Passwords never appear in the log. `--port COM3` connects on launch. For an S3 in USB-Ethernet
mode, pick "Iris over USB Ethernet - 10.42.0.1" in the port list (or type an IP); `--port 10.42.0.1`
works too.

## Serial protocol
UART0, 115200 baud. One command per line, and each reply is a single `@{json}` line. See `main/console.h`.

    add "Home WiFi" "password"     add "Phone" "pw12345678" hidden
    list | scan | status | get | move <from> <to> | del <i> | clear
    connect <i> | trust <i> 0|1 | set <key> <value> | reboot | factory
    setup on|off                    setup hotspot on for 15 min / closed now
    flashmode                       S3: reboot into ROM download mode
    usbstat | usbreqs | usbraw <i>  AX88772 emulation counters, control-request history, resync captures
    netstat | txpower [8..84]       lwIP counters; read or set Wi-Fi TX power

Settings added for the S3: `usb_eth` (0/1, reboot), `tx_power` (quarter dBm, live), `console_lan` (0/1, live),
`fwd_ports` (e.g. `23,21`, `none`; live), `fwd_host` (live).
Setup and login: `setup_auto` (seconds, 0 = off; live), `setup_pass` (`none` or 8..63; next time the hotspot opens),
`admin_user`, `admin_pass` (4..32; logs every web session out).

Passwords are write-only over the protocol, but they are stored in plain text in NVS (flash encryption is a later item).

## Project layout

    main/      firmware (AX88772 emulation, Wi-Fi manager, NAT/DHCP car side, serial + TCP console,
               setup hotspot + captive DNS (portal.c), admin web page (web.c, www/index.html))
    tool/      desktop tool (Tkinter), build_web.sh
    web/       web flasher (index.html) + user guide (guide.html)
    assets/    logo and icons; regenerate the SVGs with `python assets/gen_logo.py`
