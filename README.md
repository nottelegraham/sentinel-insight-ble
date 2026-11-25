# Sentinel InSight BLE

Local Home Assistant readings from the **AvidAqua InSight Pro**. A small ESP32 board sits near the InSight, reads it over Bluetooth, and serves the readings on your network. A Home Assistant integration picks them up.

No cloud, no AvidAqua account, and no changes to the InSight.

## What you get

- **CO2, room temperature, humidity and TVOC** from the InSight's own sensors, as Home Assistant sensors.
- **Every tile on the InSight's screen** as a sensor too, including readings it shows from a connected Apex.
- Updates every few seconds.
- **Firmware updates over Wi-Fi** from the bridge's own web page, after the first install.
- Works with InSight firmware from before and after the November 2026 update (2026.11.12), which changed how the InSight shares its data.
- Works on desktop and in the Home Assistant phone app.

## What's in this repository

| Path | What it is |
|---|---|
| `firmware/sentinel-insight-ble/` | The bridge firmware (Arduino, ESP32) and the script that builds the installer page |
| `custom_components/avidaqua_insight/` | The Home Assistant integration (installable with HACS) |
| `docs/protocol.md` | How the InSight shares its data over Bluetooth, decoded |

## What you need

- An AvidAqua InSight Pro
- A classic **ESP32** development board (ESP32-WROOM-32 or similar) and a USB data cable. Other ESP32 chips with Bluetooth may work but are untested. The ESP32-S2 has no Bluetooth and won't work.
- A computer with **Chrome or Edge**, for the first install
- Home Assistant 2024.7 or later

Place the ESP32 within Bluetooth range of the InSight; the same room is best.

## Install

### 1. Install the bridge firmware

1. Download `Sentinel-InSight-BLE-Setup.html` from the latest [release](https://github.com/nottelegraham/sentinel-insight-ble/releases).
2. Plug the ESP32 into your computer with the USB cable.
3. Open the downloaded file in Chrome or Edge and follow the steps: pick the board's USB port, name the bridge, and choose your Wi-Fi network. The page erases the board, installs the firmware and sets up Wi-Fi. No Arduino software is needed.
4. Unplug the board and power it near the InSight with any USB power supply.

The bridge finds the InSight by itself. Open `http://insight-pro-bridge.local` (or the bridge's IP address) to see its status page.

**Close the AvidAqua app on your phone** when you aren't using it. The InSight accepts one Bluetooth connection at a time.

### 2. Add the integration to Home Assistant

**With HACS (recommended):**

1. In Home Assistant, open **HACS**, click the **⋮** menu (top right) and choose **Custom repositories**.
2. Paste `https://github.com/nottelegraham/sentinel-insight-ble`, choose the type **Integration**, and click **Add**.
3. Search HACS for **Sentinel InSight BLE**, open it and click **Download**.
4. Restart Home Assistant.

**Without HACS:** copy the `custom_components/avidaqua_insight` folder into your Home Assistant `/config/custom_components/` folder, then restart Home Assistant.

**Then:** the bridge should appear under **Settings → Devices & services** as discovered. Click **Add**. If it doesn't appear, click **Add integration**, search for **AvidAqua InSight**, and enter the bridge's IP address.

### 3. Set an update password

Open `http://insight-pro-bridge.local/update` and choose a password. The user name is `admin`. Do this right after installing: until a password is set, anyone on your network could set one.

## Updating the bridge

1. Download the new `.bin` file from the [releases](https://github.com/nottelegraham/sentinel-insight-ble/releases).
2. Open `http://insight-pro-bridge.local/update`, sign in, choose the file and click **Upload and install**.

The bridge restarts into the new firmware. If the new firmware doesn't start properly, the bridge goes back to the previous one by itself.

Forgot the update password? Connect the bridge to a computer by USB, open a serial monitor at 115200 baud, and send `TTOTARESET`.

**Upgrading from v0.7.5 or earlier:** those versions can't update over Wi-Fi. Install v0.7.6 or later once over USB with the setup page (step 1 above). After that, updates work over Wi-Fi.

**If a Wi-Fi update fails with "Could not start: No Error":** the bridge ran short of memory for the updater (v0.7.6 and v0.7.7). Install v0.7.8 or later once over USB with the setup page; it keeps memory set aside for updates.

## The bridge's pages

| Page | What it shows |
|---|---|
| `/` | Status and links |
| `/insight` | The readings, as JSON (what Home Assistant reads) |
| `/diag` | Connection and memory health |
| `/notify` | A log of everything the InSight sends |
| `/dump` | Every value the InSight offers, read once. Use it before and after an InSight firmware update to see what changed. |
| `/provider` | The InSight's linked-controller datasets (discovery, links, link status) and its sensor calibration, read on demand |
| `/gatt`, `/raw` | The InSight's Bluetooth layout and the latest raw data |
| `/update` | Firmware update |

## Building the firmware yourself

You need [arduino-cli](https://arduino.github.io/arduino-cli/) with the ESP32 core (tested with 3.3.12). From `firmware/sentinel-insight-ble/`:

```
python3 build_installer.py
```

This compiles the firmware and writes the setup page. The firmware `.bin` for Wi-Fi updates is in `build/esp32/`.

## Limits

- The bridge reads the InSight; it doesn't change its settings.
- AvidAqua can change how the InSight shares data in any firmware update, as it did in November 2026. If readings stop after an InSight update, open `/dump` and `/notify` on the bridge and [open an issue](https://github.com/nottelegraham/sentinel-insight-ble/issues) with what they show. Remove your Wi-Fi network names and device serial numbers first.
- This is beta software.

## License

Copyright (C) 2026 TelegrahamTested.

Licensed under the [GNU General Public License v3.0](LICENSE). You may use, change and share this project, including commercially. If you distribute it or a device running it, modified or not, you must keep this copyright notice and make the complete source code available under the same license.

Independent project; not affiliated with AvidAqua.
