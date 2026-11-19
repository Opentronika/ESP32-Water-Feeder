# ESP32 Water Feeder → Home Assistant

Firmware for an ESP32 that keeps a water tank full and exposes everything to
Home Assistant over MQTT, with automatic discovery (no YAML needed in HA).

The firmware:

- Checks the float sensor every 30 minutes (configurable) and reports the water
  state to Home Assistant on every check.
- Fills the tank automatically when the float reports low.
- Stops the pump when the tank is full **or** after a safety timeout
  (10 seconds by default).
- Reports every fill: start, progress per second, result, duration, and totals.
- Keeps the fill counter and total pump time in NVS, so they survive reboots.
- Provides Home Assistant buttons for manual fill, refresh, statistics reset,
  device restart, and an **emergency pump stop** for a pump that is stuck on.
- Provides an **Automation** switch that stops sensor checks and fills (and
  keeps them stopped across reboots) so components can be disconnected safely.
- Publishes availability with an MQTT Last Will, so HA shows the device as
  offline when it disconnects.
- Supports over-the-air (OTA) firmware updates from HTTP(S), with a native
  Home Assistant **Update** entity and automatic update checks.

---

## 1. How it works

```
                 ┌──────────────────────────── ESP32 ───────────────────────────┐
                 │                                                              │
  Float switch ──┤ GPIO12 (input, pull-up)        GPIO23 (relay output) ├── Relay ── Pump
  (closes to GND │                                                              │
   when full)    │  every 30 min: read float → publish state → fill if low      │
                 └───────────────────────────────┬──────────────────────────────┘
                                                 │ MQTT
                                         Home Assistant / Mosquitto
```

Every **wakeup** (every `CHECK_INTERVAL_MIN` minutes) the device:

1. Reads the float switch.
2. Publishes the water state (`full` / `low`) to `<base>/state`.
3. If low, runs the pump until the float is full or the maximum fill time is
   reached, publishing progress each second.
4. Publishes the final result (`filled` / `max_time` / `already_full`),
   duration, fill count, and total pump time.
5. Sleeps until the next wakeup, but wakes immediately if an MQTT command
   arrives.

Commands do not interrupt a fill in progress; they are handled right after it.
The two exceptions are the emergency pump stop and disabling automation, which
abort a running fill within one second.

---

## 2. Hardware

### Parts

- ESP32 development board with **at least 4 MB of flash** (needed for the two
  OTA application slots)
- 5 V relay module with optocoupler (or a relay board with a transistor input)
- 12 V / 5 V water pump and a suitable power supply
- Float switch (vertical or horizontal, normally open, closes when the tank is full)
- Flyback diode if the pump is driven directly by a relay coil (most relay
  modules already include one)
- Fuse and proper isolation for the pump circuit

### Wiring

| Signal | ESP32 pin | Notes |
| ------ | --------- | ----- |
| Float switch | GPIO 12 | Other terminal to GND. Internal pull-up is enabled. Reading `LOW` means **full**. |
| Relay input | GPIO 23 | The default relay module is active-high and expects a high-impedance input for OFF. |
| GND | GND | Common ground between ESP32 and relay module (not the mains side). |

Both pins can be changed at build time (see [Configuration](#4-configure-the-firmware)).

> ⚠️ **Mains safety:** the relay contacts may switch mains voltage. Use a
> properly rated relay, fuse, and enclosure. This project is a convenience
> controller, not a certified safety device — always keep a mechanical
> overflow path and do not rely on software alone.

If your float switch is normally closed (or wired the other way around), invert
`is_full()` in `main/app_main.c` or swap the wiring. If your relay is a normal
push-pull type instead of the high-impedance type, set
`RELAY_OFF_IS_HIGH_Z` to `0` in `main/app_main.c`.

---

## 3. Home Assistant prerequisites

1. Install and start the **Mosquitto broker** add-on
   (*Settings → Add-ons → Add-on Store → Mosquitto broker*).
2. Create a dedicated MQTT user in HA (*Settings → People → Users*), or use an
   existing user. Write down the username and password.
3. Make sure the **MQTT** integration is installed
   (*Settings → Devices & services → Add integration → MQTT*), pointing at your
   broker. The default discovery prefix is `homeassistant`.
4. Find the broker's **IP address**. Do not use `homeassistant.local` in the
   firmware: the ESP32 resolves names through plain DNS, not mDNS, unless you
   add mDNS support.

---

## 4. Configure the firmware

### Install ESP-IDF

Use ESP-IDF **5.3 or newer** (this project is tested with ESP-IDF 6.2):

```bash
git clone --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf
cd ~/esp/esp-idf
./install.sh esp32
. ./export.sh
```

### Configure Wi-Fi with `.env`

Wi-Fi credentials are kept outside the source code in a `.env` file in the
project root. Create it once:

```bash
cp .env.example .env
nano .env
```

Edit the two values:

```dotenv
WIFI_SSID=your_network
WIFI_PASSWORD=your_password
```

Then build as usual. The build reads `.env`, generates
`main/wifi_config.h`, and compiles the credentials into the firmware.

Notes:

- `.env` and the generated `main/wifi_config.h` are excluded by `.gitignore`,
  so real credentials are never committed.
- After editing `.env`, run `idf.py build`; CMake detects the change
  automatically. If in doubt, run `idf.py reconfigure`.
- Values may contain `#`, `;`, and `=`. Do not add an inline comment after a
  value; everything after `=` is part of the value.
- For CI or temporary builds, you can skip `.env` and export the variables
  instead:
  ```bash
  WIFI_SSID=your_network WIFI_PASSWORD=your_password idf.py build
  ```

> The ESP32 only supports 2.4 GHz Wi-Fi. If your router uses the same SSID for
> 2.4 and 5 GHz, the ESP32 will still connect to the 2.4 GHz radio.

### Configure MQTT and feeder options

```bash
. ~/esp/esp-idf/export.sh
idf.py menuconfig
```

Go to **Water Feeder Configuration**:

| Option | Default | Description |
| ------ | ------- | ----------- |
| Enable Wi-Fi and MQTT | on | Turn off for bench tests without a network. |
| Float sensor GPIO | 12 | GPIO of the float switch. |
| Relay GPIO | 23 | GPIO that drives the relay input. |
| Relay pulse width (ms) | 80 | Pulse length for a latching/impulse relay. Increase it if the relay misses pulses. |
| Automatic check interval (minutes) | 30 | How often the tank is checked and reported. |
| Maximum pump run time per fill (seconds) | 10 | Safety stop for the pump. |
| MQTT broker URI | `mqtt://192.168.1.10:1883` | **Change to your broker IP.** Use `mqtt://IP:1883` for a plain local broker or `mqtts://IP:8883` for TLS. |
| MQTT username | empty | Mosquitto username. |
| MQTT password | empty | Mosquitto password. |
| MQTT base topic | `water_feeder` | Prefix for all topics. **Use a unique value per feeder.** |
| Home Assistant discovery prefix | `homeassistant` | Must match the discovery prefix in HA. |
| Device name in Home Assistant | `Water Feeder` | Friendly name shown in HA. |
| Enable OTA firmware updates | on | Adds the HA update entity and OTA commands. Requires 4 MB flash. |
| Check the OTA manifest every N hours | 6 | Background update check interval (1–168 hours). |

Notes:

- Plain `mqtt://` on port `1883` is the simplest setup for a local Mosquitto
  broker and is what the examples below assume.
- With `mqtts://`, the built-in ESP-IDF certificate bundle verifies the broker.
  Use a certificate trusted by the bundle (for example, Let's Encrypt) or add
  your CA to the project.
- The base topic is also used as the Home Assistant device identifier, so it
  must be unique per device. Keep it to letters, numbers, and underscores.

### Build and flash

```bash
idf.py set-target esp32
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

Replace `/dev/ttyUSB0` with your port (`/dev/ttyACM0`, `COM3`, …). Exit the
monitor with `Ctrl+]`.

The project uses `partitions.csv` (two OTA slots) and a 4 MB flash size. The
**first** OTA-capable firmware must be written over USB. After that, updates
can be installed over the network. If your board only has 2 MB of flash, the
partition table will not fit — use a 4 MB module or reduce the application
size first.

`sdkconfig` is gitignored and is not overwritten by `sdkconfig.defaults`. If
you already had an `sdkconfig` from a pre-OTA build, either delete it and let
the project regenerate it, or run `idf.py menuconfig` and set
**Partition Table → Custom partition table CSV** to `partitions.csv`, plus
**Serial flasher config → Flash size → 4 MB**. The build log should say
`App version: 1.2.0` (or your `PROJECT_VER`) and show a partition table with
`ota_0`, `ota_1`, and `otadata`.

Check the flash size if you are unsure:

```bash
esptool -p /dev/ttyUSB0 flash_id
```

On first boot the device fills the tank immediately if the float is low, then
starts its periodic checks.

Firmware versioning is one line in `CMakeLists.txt`:

```cmake
set(PROJECT_VER "1.2.0")
```

Bump it for every release. The value is compiled into the image and shown to
Home Assistant as the installed version.

---

## 5. Add the device to Home Assistant

After the ESP32 connects to Wi-Fi and MQTT, discovery messages are published
retained to:

```
homeassistant/<component>/<base_topic>/<object_id>/config
```

Home Assistant automatically creates the device and all entities. To find it:

1. Go to **Settings → Devices & services → MQTT**.
2. Open the **Devices** tab.
3. The device named **Water Feeder** appears with all entities.
4. If it does not appear, restart Home Assistant once. The ESP32 republishes
   discovery on every MQTT connect, so you can also power-cycle the feeder to
   trigger a fresh discovery cycle.

Inspect the discovery messages with:

```bash
mosquitto_sub -h 192.168.1.10 -u your_user -P your_password \
  -t 'homeassistant/#' -v
```

### Entities

| Entity | Type | Meaning |
| ------ | ---- | ------- |
| `sensor.water_feeder_water_level` | sensor | `full`, `low`, or `unknown` (while automation is disabled) |
| `binary_sensor.water_feeder_tank_full` | binary sensor | `ON` when the float reports full, `unknown` while disabled |
| `binary_sensor.water_feeder_pump_running` | binary sensor | `ON` while the pump is commanded on (not measured) |
| `sensor.water_feeder_status` | sensor | `full`, `low`, `filling`, or `disabled` |
| `sensor.water_feeder_last_fill_duration` | sensor | Duration of the last fill in seconds |
| `sensor.water_feeder_last_fill_result` | sensor | `filled`, `max_time`, `already_full`, `aborted`, or `none` |
| `sensor.water_feeder_fill_count` | sensor | Number of fills (persisted in NVS) |
| `sensor.water_feeder_total_fill_time` | sensor | Total pump seconds (persisted in NVS) |
| `button.water_feeder_manual_fill` | button | Run one fill cycle now |
| `button.water_feeder_refresh_state` | button | Read the float and publish the state **without** filling |
| `button.water_feeder_reset_statistics` | button | Reset the persisted counters |
| `button.water_feeder_restart` | button | Reboot the ESP32 |
| `button.water_feeder_emergency_pump_stop` | button | Send one relay pulse to stop a pump that is stuck on |
| `switch.water_feeder_automation` | switch | Enable/disable sensor checks and fills (persisted across reboots) |
| `update.water_feeder_firmware` | update | Installed/latest firmware version and **Install** action |
| `text.water_feeder_ota_manifest_url` | text | URL of the JSON update manifest |
| `button.water_feeder_ota_check` | button | Fetch the manifest now |
| `sensor.water_feeder_ota_status` | sensor | `idle`, `checking`, `update_available`, `downloading`, `failed`, … |

The entity IDs are based on the default base topic `water_feeder`. If you change
the base topic, the IDs change accordingly (for example,
`sensor.tank_water_level`).

The firmware uses the `default_entity_id` discovery option, available in Home
Assistant 2025.10 and newer. On older versions the entities are still created,
but Home Assistant may choose different entity IDs; you can rename them in the
UI if needed.

---

## 6. MQTT topics and manual commands

All topics are derived from the configured base topic. The default is
`water_feeder`.

| Topic | Direction | Retained | Payload |
| ----- | --------- | -------- | ------- |
| `water_feeder/state` | ESP32 → HA | yes | JSON state (see below) |
| `water_feeder/availability` | ESP32 → HA | yes | `online` / `offline` |
| `water_feeder/cmd/fill` | HA → ESP32 | no | any payload (button sends `PRESS`) |
| `water_feeder/cmd/refresh` | HA → ESP32 | no | any payload |
| `water_feeder/cmd/reset` | HA → ESP32 | no | any payload |
| `water_feeder/cmd/restart` | HA → ESP32 | no | any payload |
| `water_feeder/cmd/enabled` | HA → ESP32 | no | `ON` or `OFF` (`1`/`0`, `true`/`false` also accepted) |
| `water_feeder/cmd/pump_toggle` | HA → ESP32 | no | any payload; sends one emergency relay pulse |
| `water_feeder/cmd/ota_manifest` | HA → ESP32 | no | manifest URL, or empty to clear |
| `water_feeder/cmd/ota_check` | HA → ESP32 | no | any payload; fetch the manifest now |
| `water_feeder/cmd/ota` | HA → ESP32 | no | `install` (use manifest URL) or a direct image URL |
| `water_feeder/ota/state` | ESP32 → HA | yes | Update entity JSON (installed/latest/progress) |
| `water_feeder/ota/status` | ESP32 → HA | yes | Human-readable OTA status |
| `water_feeder/ota/manifest_url` | ESP32 → HA | yes | Current manifest URL |

State payload example:

```json
{
  "level": "low",
  "full": false,
  "pump": true,
  "status": "filling",
  "enabled": true,
  "last_fill_seconds": 7,
  "last_fill_result": "filled",
  "fill_count": 42,
  "total_fill_seconds": 420
}
```

### Manual commands with Mosquitto

```bash
BROKER=192.168.1.10
USER=your_user
PASS=your_password

# Fill now (stops at full or after the configured maximum time)
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/fill -m ''

# Read and publish the current state without filling
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/refresh -m ''

# Reset the persisted fill statistics
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/reset -m ''

# Reboot the device
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/restart -m ''

# Stop a pump that is stuck on (one relay pulse)
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/pump_toggle -m ''

# Disable automation for maintenance (persisted across reboots)
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/enabled -m 'OFF'

# Re-enable automation (runs an immediate sensor check and fill if low)
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/enabled -m 'ON'

# OTA: set the manifest URL, check it, then install
mosquitto_pub -h $BROKER -u $USER -P $PASS \
  -t water_feeder/cmd/ota_manifest -m 'http://192.168.1.50:8080/manifest.json'
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/ota_check -m ''
mosquitto_pub -h $BROKER -u $USER -P $PASS -t water_feeder/cmd/ota -m 'install'

# OTA: or install directly from an image URL
mosquitto_pub -h $BROKER -u $USER -P $PASS \
  -t water_feeder/cmd/ota -m 'https://example.com/water_feeder.bin'
```

Watch the state live:

```bash
mosquitto_sub -h 192.168.1.10 -u your_user -P your_password \
  -t 'water_feeder/#' -v
```

---

## 7. Firmware updates (OTA)

The firmware uses two application slots (`ota_0` and `ota_1`) and the ESP-IDF
OTA bootloader. A new image is written to the passive slot, validated, and only
then selected for the next boot. If the download is interrupted, the running
firmware is untouched.

Home Assistant gets a native **Update** entity that shows the installed and
latest versions, a **Check for update** button, a **Firmware manifest URL**
text entity, and an **OTA status** diagnostic sensor.

### How it works

1. The device fetches a small JSON manifest over HTTP(S).
2. The manifest names the new version and the firmware image URL.
3. HA shows an update when `version` differs from the running version.
4. Pressing **Install** streams the image into the passive OTA slot.
5. The device validates the image, reboots, and reconnects with the new
   version. **The first OTA-capable firmware still has to be flashed over USB.**

Manifest format (`ota/manifest.example.json`):

```json
{
  "version": "1.2.0",
  "url": "https://example.com/water_feeder/water_feeder-1.2.0.bin",
  "release_url": "https://example.com/water_feeder/releases/1.2.0",
  "release_summary": "Emergency pump stop button and persistent maintenance switch"
}
```

| Key | Required | Meaning |
| --- | -------- | ------- |
| `version` | yes | Version string shown in HA. Must differ from the running version to show an update. |
| `url` | yes | Absolute `http://` or `https://` URL of the `.bin` file. |
| `release_url` | no | Link to release notes shown by the HA update entity. |
| `release_summary` | no | Short changelog (keep it under 255 characters). |

### Quick local test (recommended first)

**Step 1 — flash the OTA-capable base firmware over USB (once).**

```bash
# PROJECT_VER is 1.2.0 in CMakeLists.txt
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

Wait until MQTT connects and HA creates the new entities. After this, every
later release goes over the air — no USB needed.

**Step 2 — bump the version and build the next release.**

Edit `CMakeLists.txt`:

```cmake
set(PROJECT_VER "1.3.0")
```

Then build:

```bash
idf.py build
```

The version must differ from the installed one (`1.2.0` here), otherwise the
device reports `up_to_date`.

**Step 3 — one command serves, publishes and (optionally) installs.**

From the project root, while the device is running and connected to MQTT:

```bash
python3 tools/serve_ota.py --version 1.3.0 --install
```

That single command:

1. serves `build/water_feeder.bin` and a generated `manifest.json` over HTTP,
2. publishes the manifest URL to `water_feeder/cmd/ota_manifest`,
3. publishes `water_feeder/cmd/ota_check`,
4. and, with `--install`, publishes `water_feeder/cmd/ota` = `install` a few
   seconds later so the device downloads and reboots on its own.

It needs no extra Python packages (`paho-mqtt` is not required). The PC must
stay awake until the download finishes.

**Configure the addresses.** The editable defaults are at the top of
`tools/serve_ota.py`:

```python
OTA_HOST = ""              # empty = auto-detect this PC's LAN IP
OTA_PORT = 8080            # HTTP port for image + manifest
MQTT_HOST = "192.168.1.8"  # your Mosquitto broker
MQTT_PORT = 1883
MQTT_USERNAME = ""
MQTT_PASSWORD = ""
MQTT_BASE_TOPIC = "water_feeder"
AUTO_INSTALL = False       # True = always act like --install
```

Every value has a matching flag (`--host`, `--port`, `--mqtt-host`,
`--mqtt-port`, `--mqtt-username`, `--mqtt-password`, `--base-topic`) if you
prefer not to edit the file.

Port **8080** is the default because some PC firewalls block inbound 8000.
If the device cannot reach the PC, allow the chosen port through the firewall
and confirm both machines are on the same subnet. Use `--no-mqtt` to only
serve the files and set the URL in HA by hand.

**Step 4 — watch it (or use Home Assistant).**

```bash
mosquitto_sub -h 192.168.1.8 -t 'water_feeder/ota/#' -v
```

With `--install` you will see `checking` → `update_available: 1.3.0` →
`downloading` (0–100 %) → `success_rebooting`, then after the reboot
`installed_version: 1.3.0` and `up_to_date`.

To drive it from HA instead, omit `--install` and use:

1. Open **Settings → Devices & services → Entities**.
2. `sensor.water_feeder_ota_status` shows `update_available: 1.3.0` after the
   automatic check (`button.water_feeder_ota_check` re-fetches the manifest).
3. Open `update.water_feeder_firmware`; it shows version `1.3.0` available.
4. Press **Install** and watch the status as above.
5. After the reboot the same entity shows `1.3.0` installed and “Up to date”.

The manifest URL is stored in NVS, so the next release reuses it — just bump
`PROJECT_VER`, rebuild, and re-run `serve_ota.py` with the new `--version`.

You can skip the manifest and install a URL directly:

```bash
mosquitto_pub -h 192.168.1.8 \
  -t water_feeder/cmd/ota -m 'http://192.168.1.50:8080/water_feeder.bin'
```

Add `-u USER -P PASS` to any `mosquitto_pub`/`mosquitto_sub` call if your
broker requires authentication.

### Host the files on Home Assistant

Home Assistant can serve the firmware itself from its `config/www` folder:

1. Create `config/www/ota/` on the HA host (File editor, Samba, or SSH).
2. Copy `build/water_feeder.bin` there.
3. Create `config/www/ota/manifest.json` pointing at HA's IP address:

```json
{
  "version": "1.2.0",
  "url": "http://192.168.1.10:8123/local/ota/water_feeder.bin",
  "release_summary": "OTA test from Home Assistant"
}
```

4. Set `text.water_feeder_ota_manifest_url` to
   `http://192.168.1.10:8123/local/ota/manifest.json`.

Use the HA **IP address**, not `homeassistant.local`: the ESP32 does not use
mDNS for this. Files under `/local/` are served without authentication. If your
HA uses HTTPS with a self-signed certificate, the ESP32 will reject it; use the
plain HTTP port for local tests, or add your CA to the firmware.

### Host the files on a public HTTPS server

For production, put the `.bin` on any HTTPS host with a certificate trusted by
the ESP-IDF certificate bundle (for example Let's Encrypt). GitHub Releases is
a convenient free option:

1. Create a release, for example `v1.2.0`, and upload
   `build/water_feeder.bin` as a release asset.
2. Host `manifest.json` in the repository (raw GitHub URL), GitHub Pages, or a
   gist.
3. Use the release asset URL in the manifest:

```json
{
  "version": "1.2.0",
  "url": "https://github.com/YOUR_USER/water_feeder/releases/download/v1.2.0/water_feeder.bin",
  "release_url": "https://github.com/YOUR_USER/water_feeder/releases/tag/v1.2.0",
  "release_summary": "OTA support"
}
```

HTTPS redirects (including GitHub asset redirects) are followed, and the
built-in certificate bundle verifies the server.

> 🔐 **Security:** plain `http://` OTA is enabled in `sdkconfig.defaults` only
> to make local testing easy. Anyone who can spoof the download could replace
> the firmware. Use HTTPS for anything outside a trusted LAN. The manifest is
> not cryptographically signed, so protect it with HTTPS too. For stronger
> guarantees enable Secure Boot and signed app images.

### OTA status values

| Status | Meaning |
| ------ | ------- |
| `idle` | No update operation is running. |
| `checking` | Fetching the manifest. |
| `update_available: X` | Manifest offers version `X`. |
| `up_to_date` | Manifest version equals the running version. |
| `queued` | Install request received. |
| `downloading` | Streaming the image to the passive OTA slot. |
| `success_rebooting` | Image validated; rebooting into it. |
| `failed: …` | Download/validation failed; the old firmware keeps running. |
| `no_manifest_url` / `no_image_url` | Configure the manifest or pass a direct image URL. |

The serial monitor also prints the image version and the download result. If
the new image cannot start at all, the bootloader’s rollback support can return
to the previous application; application-level crash loops after `app_main`
are not automatically rolled back in the default configuration, so test new
firmware before releasing it.

---

## 8. Example dashboard card

Add a card to a Lovelace dashboard (**Edit dashboard → Add card → Manual**):

```yaml
type: entities
title: Water Feeder
entities:
  - entity: sensor.water_feeder_water_level
  - entity: binary_sensor.water_feeder_tank_full
  - entity: binary_sensor.water_feeder_pump_running
  - entity: sensor.water_feeder_status
  - entity: sensor.water_feeder_last_fill_duration
  - entity: sensor.water_feeder_last_fill_result
  - entity: sensor.water_feeder_fill_count
  - entity: sensor.water_feeder_total_fill_time
  - entity: button.water_feeder_manual_fill
  - entity: button.water_feeder_refresh_state
  - entity: button.water_feeder_reset_statistics
  - entity: button.water_feeder_emergency_pump_stop
  - entity: switch.water_feeder_automation
  - entity: update.water_feeder_firmware
  - entity: text.water_feeder_ota_manifest_url
  - entity: button.water_feeder_ota_check
  - entity: sensor.water_feeder_ota_status
```

Add a history graph for the fill count and total fill time to see usage over
time. Both are `total_increasing`, so HA long-term statistics work directly.

---

## 9. Behaviour details

- **Automatic fill:** at every wakeup, if the float is low, the pump starts.
  The pump stops as soon as the float reports full, or after
  `MAX_FILL_SECONDS`. A fill that reaches the timeout is reported as
  `max_time` and the next automatic attempt happens at the next scheduled
  wakeup (not immediately).
- **Manual fill:** the button uses exactly the same safety rules as an
  automatic fill. If the tank is already full, nothing runs and the result is
  `already_full`.
- **Emergency pump stop:** the relay is an impulse/latching module, so the
  firmware cannot set an absolute pump state without feedback. The button
  sends **one relay pulse** and records the pump as OFF. Press it when the pump
  is stuck on (for example after a missed OFF pulse); do not press it while the
  pump is already off, because the same pulse will start it. If a fill is
  running, the button aborts it within one second. The `Pump running` entity
  shows the state the firmware last commanded, not a measured state.
- **Automation switch:** turning `switch.water_feeder_automation` off stops the
  automatic checks, refuses manual fills, aborts a fill in progress, and forces
  the pump off if the firmware believes it is running. The float sensor is no
  longer read, so the water level is reported as `unknown` while disabled.
  The flag is stored in NVS: the device stays idle after a reboot or OTA until
  the switch is turned back on. OTA updates, restart, statistics reset and the
  emergency pump stop still work while disabled. Turning it on runs an
  immediate check and fills the tank if it is low.
- **Refresh state:** only reads the float and publishes the state. It never
  turns the pump on. While automation is disabled, the sensor is not read and
  only the disabled state is published.
- **Reset statistics:** sets `fill_count` and `total_fill_seconds` to zero and
  clears the last-fill fields. It is stored in NVS.
- **Restart:** turns the pump off first if the firmware believes it is running
  (a latching relay keeps its state through a reboot), publishes `offline`,
  reboots, and publishes `online` again after reconnecting. The fill counters
  and the automation flag survive because they are stored in NVS.
- **Availability:** the MQTT Last Will publishes retained `offline` if the
  device disconnects ungracefully. Home Assistant marks the entities
  unavailable until the device reconnects and publishes `online`.
- **Reporting:** the state is published at each wakeup, at the start of a fill,
  once per second during the fill, and at the end of the fill. All state
  messages are retained.
- **Connectivity:** the device stays connected to Wi-Fi and MQTT between
  checks. It does not deep-sleep, which keeps buttons and commands responsive
  and lets HA show live availability.
- **OTA checks:** after every MQTT connection and every `OTA check interval`,
  the device fetches the manifest if a URL is configured. The manifest URL is
  stored in NVS. Downloads run in a separate task; fills are skipped while an
  OTA update is in progress, and an OTA is refused while a fill is running.

---

## 10. Troubleshooting

### No device or entities in Home Assistant

- Check the serial monitor: you should see `MQTT connected` and
  `Home Assistant discovery published`.
- Confirm the discovery prefix in HA matches
  `WATER_FEEDER_HA_DISCOVERY_PREFIX` (default `homeassistant`).
- Confirm the MQTT integration in HA is connected to the same broker.
- Check retained discovery topics:
  ```bash
  mosquitto_sub -h BROKER -u USER -P PASS -t 'homeassistant/#' -v
  ```
- Restart Home Assistant after the first discovery publish if the MQTT
  integration was added later.
- If the serial log says `Wi-Fi not connected yet`, check `WIFI_SSID` and
  `WIFI_PASSWORD` in `.env`, rebuild, and reflash. The feeder keeps running and
  MQTT retries automatically once Wi-Fi connects.

### Entities show "Unavailable"

- The availability topic is `water_feeder/availability`; subscribe to it and
  check that it is `online`.
- Verify the broker credentials and that the ESP32 has network access.
- Check the serial log for TLS errors (`MQTT transport error`).

### Broker connection fails

- Use the broker's **IP address**, not `homeassistant.local`.
- For TLS, use `mqtts://IP:8883` and make sure the broker certificate is valid
  for that IP/hostname. For a self-signed certificate with a plain IP, either
  add the CA to the project or use plain `mqtt://` on the local network.
- Verify the port: `1883` for plain MQTT, `8883` for MQTT over TLS.
- Recheck the username and password in menuconfig (they are stored in
  `sdkconfig`, which is gitignored).

### OTA update never appears

- Set `text.water_feeder_ota_manifest_url` (or publish
  `water_feeder/cmd/ota_manifest`) first.
- Check `sensor.water_feeder_ota_status`; `no_manifest_url`,
  `manifest_failed: connect`, or `manifest_failed: HTTP 404` explains most
  cases.
- The manifest `version` must be different from the running version.
- Confirm the ESP32 can reach the host. Use an IP address, not a `.local` name.
- Allow the server port through the PC firewall.
- For HTTPS, the certificate must be trusted by the ESP-IDF bundle. A
  self-signed HA certificate will fail; use plain HTTP locally or add your CA.

### OTA download fails

- Check the serial monitor for `OTA begin failed`, HTTP status, or TLS errors.
- Use `water_feeder/ota/status` and `water_feeder/ota/state` to see progress.
- Make sure the URL points at the **application** `.bin`
  (`build/water_feeder.bin`), not the bootloader or a merged factory image.
- Verify that the board has 4 MB flash and that the partition table contains
  `ota_0`, `ota_1`, and `otadata`:
  ```bash
  esptool -p /dev/ttyUSB0 flash_id
  ```
- If the image is larger than 1984 KB, reduce the application size or use a
  larger flash/partition layout.
- `ESP_ERR_OTA_ROLLBACK_INVALID_STATE` means the running image was still
  pending verification; the firmware confirms it on startup, so reboot once
  and retry.

### Device no longer boots after an OTA

- Reconnect USB and flash the known-good image:
  ```bash
  idf.py -p /dev/ttyUSB0 flash monitor
  ```
- If the partition table or OTA data is inconsistent, erase and reflash:
  ```bash
  idf.py -p /dev/ttyUSB0 erase-flash
  idf.py -p /dev/ttyUSB0 flash monitor
  ```
  This also clears the persisted fill statistics.

### Brownout detector was triggered (boot loop)

The serial log ends shortly after `phy_init: phy_version ...` or
`esp_wifi_start()` with:

```
E BOD: Brownout detector was triggered
rst:0x3 (SW_RESET),boot:0x13 (SPI_FAST_FLASH_BOOT)
```

First check the log for a firmware panic above the reset, such as
`***ERROR*** A stack overflow in task ...`, `Guru Meditation`, or an assert.
A panic puts the board into a fast reboot loop, and the repeated radio startup
can brown out an otherwise adequate supply. Fix the panic first; the device
should then boot normally.

If you see **only** the BOD lines with no panic, the 3.3 V rail is collapsing
when the Wi-Fi radio/PHY powers up. The detector is already at its lowest
level (`CONFIG_ESP_BROWNOUT_DET_LVL_SEL_0`, about 2.43 V), so the supply is
dropping very far. Fix the power path, in this order:

- Power the board from a **5 V / 2 A** supply through a short, thick USB cable.
  Avoid unpowered hubs, very long cables, and weak USB ports.
- Power the relay module and pump from their **own** supply (common ground
  only). Never power the relay coil or pump from the ESP32's 3.3 V rail.
- Add bulk capacitance near the ESP32: a **470–1000 µF** electrolytic plus a
  **100 nF** ceramic across 3.3 V and GND. Check the 3.3 V regulator and its
  input capacitor; a tired regulator or missing input cap causes exactly this.
- Measure 3.3 V while the board boots. If it dips below ~3.0 V, the supply
  needs fixing.
- If the supply is only marginal, you can lower the radio current with
  `CONFIG_ESP_PHY_MAX_WIFI_TX_POWER` (for example `13` dBm) in `menuconfig`.
  This reduces range and may not be enough on a poor supply.

As a **diagnostic only**, `CONFIG_ESP_BROWNOUT_DET=n` will confirm whether the
reset comes from the supply. Do not ship that setting: running below the
specified voltage can corrupt flash/NVS and behave unpredictably.

### Water state is inverted

The firmware assumes the float switch closes to GND when the tank is full
(`LOW` = full). If your switch is the opposite type, invert the condition in
`is_full()` or rewire the switch.

### Pump does not run

- Check the relay wiring and that GPIO 23 is actually driving the relay input.
- The default firmware expects an active-high relay with a high-impedance OFF
  state. For a normal push-pull relay, set `RELAY_OFF_IS_HIGH_Z` to `0` in
  `main/app_main.c` and rebuild.
- Check the serial log for `Starting ... fill` and `Filling water ...`.
- Power the pump from its own supply; do not draw pump current from the ESP32.

### Pump stays on after a fill (stuck relay)

The relay is toggled by a pulse, so a missed pulse leaves it out of sync with
the firmware. Options:

- Press `button.water_feeder_emergency_pump_stop` once to send another pulse
  and record the pump as OFF.
- Increase **Relay pulse width** in menuconfig (for example 100–150 ms) if this
  happens regularly.
- Check the relay module's input circuit and power supply. A weak supply or a
  slow optocoupler can miss short pulses.
- Note that the emergency button sends exactly one pulse. If the pump is
  already off, that pulse turns it on; press it again to stop it.
- Restarting the device does **not** reset a latching relay. If the pump is
  stuck on, use the emergency button; a reboot alone will not stop it.

### I need to disconnect the float sensor or relay

Turn off `switch.water_feeder_automation` (or publish `OFF` to
`water_feeder/cmd/enabled`) before touching the wiring. Automatic checks and
fills stop immediately and the setting survives reboots and OTA updates.
Turn it back on when the work is done; the device then checks the sensor and
fills if necessary. Do not forget to re-enable it, or the tank will not be
refilled automatically.

### Counters reset unexpectedly

Counters are stored in NVS. They are lost after `idf.py erase-flash`, a full
flash erase, or NVS corruption. The **Reset statistics** button clears them on
purpose.

### Old entities remain after changing the base topic

Discovery configs are retained on the broker. If you change
`WATER_FEEDER_MQTT_BASE_TOPIC`, the old retained configs still create the old
device in HA. Delete them with (replace the topics with the old ones):

```bash
mosquitto_pub -h BROKER -u USER -P PASS -r -n \
  -t 'homeassistant/sensor/old_topic/water_level/config'
```

Or remove the stale device from Home Assistant and clear its retained topics.
Keeping one base topic per device avoids this.

---

## 11. Project layout

```
.
├── CMakeLists.txt            # PROJECT_VER (firmware version) and Wi-Fi header generation
├── partitions.csv            # 4 MB layout: nvs, phy_init, otadata, ota_0, ota_1
├── .env.example              # Wi-Fi credential template (copy to .env)
├── .env                      # your Wi-Fi credentials (gitignored)
├── sdkconfig.defaults        # non-secret defaults (TLS bundle, 4 MB flash, OTA on)
├── ota/
│   └── manifest.example.json # example OTA manifest for a public host
├── tools/
│   ├── generate_wifi_config.py  # builds main/wifi_config.h from .env
│   └── serve_ota.py             # local HTTP OTA server + generated manifest
├── main/
│   ├── CMakeLists.txt
│   ├── Kconfig.projbuild     # all Water Feeder Configuration options
│   ├── idf_component.yml     # MQTT component + optional Wi-Fi remote support
│   ├── wifi_config.h.in      # template for the generated Wi-Fi header
│   ├── wifi_config.h         # generated from .env at build time (gitignored)
│   ├── firmware_version.h.in # template for the generated version header
│   ├── firmware_version.h    # generated from PROJECT_VER (gitignored)
│   └── app_main.c            # feeder logic, MQTT, HA discovery, OTA engine
└── README.md
```

Wi-Fi credentials live in `.env`, which is excluded from version control by
`.gitignore`. Broker URI and MQTT credentials live in `sdkconfig`, which is
also gitignored.

---

## 12. Multiple feeders

Give each device a unique `WATER_FEEDER_MQTT_BASE_TOPIC` (for example
`water_feeder_balcony` and `water_feeder_garden`) and a unique device name.
Each base topic creates its own Home Assistant device and entity IDs.

OTA works per device. All feeders can use the same manifest URL if they run the
same firmware; each device stores its own manifest URL and checks/installs on
its own schedule. To roll out different versions, give each device a different
manifest URL.
