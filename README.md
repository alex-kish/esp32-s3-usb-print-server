# ESP32-S3 USB Print Server

[Русская версия](README_ru.md)

Turn a USB-only printer into a Wi-Fi network printer with an ESP32-S3 — no Raspberry Pi,
no always-on computer. The ESP32-S3 acts as a USB host for the printer and exposes it as a
**RAW / JetDirect / AppSocket printer on TCP port 9100**. Your computer renders the job with
the normal printer driver; the board forwards the bytes to the printer unchanged.

```
computer ──Wi-Fi──> ESP32-S3 ──USB (native OTG port)──> printer
```

Written with plain **ESP-IDF** (no Arduino). Tested with a **Canon PIXMA MG2550S**
(a host-based inkjet that only understands Canon's own raster format), printing from
**macOS** and **Windows 11** with Canon's own drivers.

## Features

- **USB host** on the ESP32-S3 native port: finds the USB Printer class interface (0x07)
  of any printer or multifunction device and streams to its bulk OUT endpoint.
- **4 MB job buffer in PSRAM**: the computer hands off a job quickly even if the printer is slow.
- **Automatic model detection** via the IEEE 1284 Device ID (manufacturer, model, printer
  languages), published over **Bonjour/mDNS** (`_pdl-datastream._tcp`) so the printer shows
  up under its own name, e.g. "Canon MG2500 series (Wi-Fi)".
- **Status page** with job counters, USB state, model and a live log.
- **Firmware updates over Wi-Fi (OTA)**, protected by a password.
- **Wi-Fi setup without reflashing**: hold BOOT for 3 s (or lose the home network for 3 min)
  and the board starts a WPA2-protected setup access point with a web page to pick a network.
- **RGB status LED**.

Not supported: ink levels and printer error status (data flows one way only), AirPrint /
driverless printing from phones, scanning.

## Will it work with my printer?

Probably, if both of these hold:

1. The printer has a standard USB Printer class interface (almost all USB printers do).
2. Your computer has a driver that can print to a **RAW port 9100** queue:
   macOS "HP Jetdirect – Socket", Windows "Standard TCP/IP port" in RAW mode,
   Linux/CUPS `socket://host:9100`.

Likely problems: printers whose driver needs two-way communication during printing
(e.g. Canon LBP lasers with CAPT), printers that need firmware uploaded on every power-on
(HP LaserJet 1018/1020), printers behind a USB hub (hubs are not enabled).
The native USB port is full speed only (12 Mbit/s): fine for documents, slower for big photos.

## Hardware

- An ESP32-S3 board with PSRAM and the native USB OTG port on a connector. Tested on the
  **YD-ESP32-S3 N16R8** (VCC-GND Studio and its clones): 16 MB flash, 8 MB octal PSRAM.
- A USB-C (male) → USB-A (female) OTG adapter and the printer's USB-A → USB-B cable.
- A **USB-A** phone charger and a USB-A → USB-C cable to power the board.

### YD-ESP32-S3: the gotchas

| Top | Bottom |
|---|---|
| ![Board, top side](docs/board-front.jpg) | ![Board, bottom side with the USB-OTG jumper](docs/board-back.jpg) |

The board has two USB-C ports, labelled on the bottom side:

| Port | What it is | Use it for |
|---|---|---|
| **COM** (next to the CH343 chip) | USB-UART bridge | **power** (USB-A charger, A→C cable) |
| **USB** | native USB, GPIO19/20 | **printer**; also flashing from a computer |

- **Solder the `USB-OTG` jumper** (two arrow-shaped pads on the bottom, near the USB port).
  It connects VBUS of both ports. Without it the USB port gets no 5 V, the printer never
  turns on its USB interface and the board sees *nothing* — not even an error.
  To check: with power on COM, the USB-A socket of the adapter should show ~5 V
  (without the jumper we measured 1.5 V of leakage).
- The `IN-OUT` jumper (top side) bypasses the diode between VBUS and the 5V pin.
  It is **not** needed for the printer.
- **After soldering USB-OTG, never power the board from two sources at once** (a charger on
  one port and a computer on the other, or USB plus 5 V on the 5V pin): the VBUS lines are
  tied together with no diode in between.
- **Use a USB-A charger.** USB-C (C-to-C, PD) chargers don't power the COM port at all, and
  may power the USB port for a second and then cut out: the board's CC resistors are not
  what those chargers expect.
- The RGB LED on GPIO48 worked on our board without soldering the `RGB` jumper.

## Build and first flash

Install [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/)
v5.3 or newer (tested with v5.5), then in every new terminal:

```bash
. ~/esp/esp-idf/export.sh
```

```bash
cd firmware
```

Configure under **Print server**: Wi-Fi SSID and password (2.4 GHz), hostname
(default `usb-printer`), and an **OTA password** of 8–63 characters (also used for the setup
access point). Press `S` to save, `Q` to quit.

```bash
idf.py menuconfig
```

Flash over the native port (no driver needed):

1. Nothing on the COM port, printer unplugged.
2. Hold **BOOT**, plug the computer into the **USB** port, release **BOOT**.
3. Build, flash and restart:

```bash
idf.py -p /dev/cu.usbmodem* build flash
```

```bash
esptool.py -p /dev/cu.usbmodem* --before no_reset --after watchdog_reset chip_id
```

On Linux the port is usually `/dev/ttyACM0`, on Windows a `COMx` port.

Then unplug the computer, power the board from the COM port and connect the printer to the
USB port. The LED turns green when the printer is ready.

## Using it

**Status page:** <http://usb-printer.local/> (Wi-Fi, USB state, model, jobs, log).

**LED:** red — no Wi-Fi; yellow — Wi-Fi up, no printer; green — printer ready;
blinking blue — printing; blinking magenta — setup access point is on.

## Adding the printer

Before you start: find the board's IP address on the status page or in your router, and
reserve it in the router's DHCP settings (bind it to the board's MAC address, shown in the
log). Windows in particular works best with a fixed IP.

### macOS

1. Install the printer's own macOS driver (or Gutenprint for Canon PIXMA:
   `brew install --cask gutenprint`).
2. **System Settings → Printers & Scanners → Add Printer → IP** tab.
3. Address: `usb-printer.local` (or the IP). Protocol: **HP Jetdirect – Socket**.
   Leave Queue empty.
4. **Use → Select Software…** and pick your printer's driver. Click **Add**.

The board also shows up by itself in the **Default** tab under the printer's model name;
you still need to pick the driver. Same thing from the terminal, e.g. with Canon's driver:

```bash
lpadmin -p MyPrinter -D "My printer (Wi-Fi)" -v socket://usb-printer.local:9100 -m Library/Printers/PPDs/Contents/Resources/CanonIJMG2500series.ppd.gz -E
```

### Windows 10 / 11

1. Install the printer's full driver from the manufacturer's site. If the installer insists
   on a USB connection, unpack the installer (e.g. with 7-Zip) and use its `.inf` file in
   step 5 via **Have Disk…**.
2. **Settings → Bluetooth & devices → Printers & scanners → Add device → Add manually**.
3. **Add a printer using an IP address or hostname** → Device type **TCP/IP Device**,
   address = the board's IP. **Untick** "Query the printer and automatically select the driver".
4. "Additional port information required" → **Custom → Settings…**: protocol **Raw**,
   port **9100**, **untick SNMP Status Enabled**.
5. Pick the driver (manufacturer → model, or **Have Disk…**), name the printer, don't share it.
6. **Printer properties → Ports** tab: **untick "Enable bidirectional support"** → Apply.
   The manufacturer's status monitor may still say the printer is offline or show no ink
   levels: the board passes data one way only, printing is not affected.
7. Print a test page.

### Check it worked

While printing, the LED blinks blue, and the status page shows `jobs: 1 ok` with a growing
byte count. If a job hangs in the queue and the status page still says `0 bytes sent`, the
job never reached the board: check the IP address in the port settings (a typo there is the
most common mistake) and that the computer is on the same network, not a guest Wi-Fi.

## Updates and Wi-Fi

**Firmware update over Wi-Fi**, from `firmware/` after `idf.py build`:

```bash
./ota.sh
```

Reboot the board:

```bash
./ota.sh reboot
```

`ota.sh` reads the OTA password and hostname from `sdkconfig` and sends the password in the
`X-Password` header, so it never appears on the command line. Use `HOST=<ip> ./ota.sh` to
target an IP address. The board only accepts firmware built from this project.

**Rollback.** If an updated firmware does not get back onto Wi-Fi within 5 minutes, the board
reboots into the previous one. This is on by default (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`
in `sdkconfig.defaults`), but it lives in the bootloader, so it only takes effect after a flash
over the cable; turning it on later via OTA does nothing.

**Change the Wi-Fi network:**

1. Hold **BOOT** for 3 s (not RST): the LED blinks magenta. The access point also starts by
   itself if the home network is unreachable for 3 minutes, or if no network is configured.
2. Join **`<hostname>-setup`** with the OTA password.
3. Open <http://192.168.4.1/setup>, scan, pick the network, enter its password and the admin
   (OTA) password, save.

The page is also reachable from the home network at `/setup`. Saved credentials live in NVS
and take priority over menuconfig. The access point turns itself off once the home network is
up, no earlier than 10 minutes after it started and after 2 minutes without clients.
Printing through the setup access point is refused.

## Security

- The board is not reachable from the internet unless your router forwards a port to it or
  puts it in a DMZ. The firmware does not use UPnP and has IPv6 autoconfiguration off.
- **Set an OTA password.** Without it any device on your network — or any web page open in a
  browser on it — could upload its own firmware. With it, requests without the right
  `X-Password` get 403, and every wrong attempt costs one second. Changing Wi-Fi and the setup
  access point stay disabled until a password is set.
- Passwords are stored in `sdkconfig` and compiled into the firmware; `sdkconfig` and `build/`
  are git-ignored. On your LAN they travel over plain HTTP.
- Printing (port 9100) and the status page are open to everyone on the local network.

## How it works

| File | Role |
|---|---|
| `firmware/main/usb_printer.c` | USB host: enumeration, Printer class interface, IEEE 1284 Device ID, bulk OUT in 16 KB chunks from the PSRAM stream buffer, replug handling |
| `firmware/main/raw_server.c` | TCP port 9100: one connection = one job; the socket closes only after all data reached the printer; the job is aborted if the printer goes away; a client silent for 5 minutes is dropped so it cannot block others |
| `firmware/main/wifi.c` | station, credentials in NVS, setup access point, BOOT button |
| `firmware/main/web.c` | status page, `/setup`, `/scan`, `/wifi`, `/ota`, `/reboot` |
| `firmware/main/main.c` | start-up, mDNS / Bonjour records built from the printer model |
| `firmware/main/status_led.c` | WS2812 status LED |
| `firmware/main/log_buffer.c` | in-memory log for the status page |

Settings (`idf.py menuconfig` → Print server): Wi-Fi SSID and password, hostname, RAW port,
buffer size, OTA password, LED GPIO.

## Related

[WARMW00D/ESP32-S3-PrintServer](https://github.com/WARMW00D/ESP32-S3-PrintServer) is an
independent Arduino-based project with the same idea; it adds LPR, PJL status for HP printers
and experimental IPP printing from Android for one HP model.

## License

MIT, see [LICENSE](LICENSE). Provided as is: tested on one board and one printer, from macOS and Windows 11.
