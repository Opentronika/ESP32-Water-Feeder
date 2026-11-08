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
  and device restart.
- Publishes availability with an MQTT Last Will, so HA shows the device as
  offline when it disconnects.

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

---

## 2. Hardware

### Parts

- ESP32 development board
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
| Automatic check interval (minutes) | 30 | How often the tank is checked and reported. |
| Maximum pump run time per fill (seconds) | 10 | Safety stop for the pump. |
| MQTT broker URI | `mqtt://192.168.1.10:1883` | **Change to your broker IP.** Use `mqtt://IP:1883` for a plain local broker or `mqtts://IP:8883` for TLS. |
| MQTT username | empty | Mosquitto username. |
| MQTT password | empty | Mosquitto password. |
| MQTT base topic | `water_feeder` | Prefix for all topics. **Use a unique value per feeder.** |
| Home Assistant discovery prefix | `homeassistant` | Must match the discovery prefix in HA. |
| Device name in Home Assistant | `Water Feeder` | Friendly name shown in HA. |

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

On first boot the device fills the tank immediately if the float is low, then
starts its periodic checks.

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
| `sensor.water_feeder_water_level` | sensor | `full` or `low` |
| `binary_sensor.water_feeder_tank_full` | binary sensor | `ON` when the float reports full |
| `binary_sensor.water_feeder_pump_running` | binary sensor | `ON` while the pump is energized |
| `sensor.water_feeder_status` | sensor | `full`, `low`, or `filling` |
| `sensor.water_feeder_last_fill_duration` | sensor | Duration of the last fill in seconds |
| `sensor.water_feeder_last_fill_result` | sensor | `filled`, `max_time`, `already_full`, or `none` |
| `sensor.water_feeder_fill_count` | sensor | Number of fills (persisted in NVS) |
| `sensor.water_feeder_total_fill_time` | sensor | Total pump seconds (persisted in NVS) |
| `button.water_feeder_manual_fill` | button | Run one fill cycle now |
| `button.water_feeder_refresh_state` | button | Read the float and publish the state **without** filling |
| `button.water_feeder_reset_statistics` | button | Reset the persisted counters |
| `button.water_feeder_restart` | button | Reboot the ESP32 |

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

State payload example:

```json
{
  "level": "low",
  "full": false,
  "pump": true,
  "status": "filling",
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
```

Watch the state live:

```bash
mosquitto_sub -h 192.168.1.10 -u your_user -P your_password \
  -t 'water_feeder/#' -v
```

---

## 7. Example dashboard card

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
```

Add a history graph for the fill count and total fill time to see usage over
time. Both are `total_increasing`, so HA long-term statistics work directly.

---

## 8. Behaviour details

- **Automatic fill:** at every wakeup, if the float is low, the pump starts.
  The pump stops as soon as the float reports full, or after
  `MAX_FILL_SECONDS`. A fill that reaches the timeout is reported as
  `max_time` and the next automatic attempt happens at the next scheduled
  wakeup (not immediately).
- **Manual fill:** the button uses exactly the same safety rules as an
  automatic fill. If the tank is already full, nothing runs and the result is
  `already_full`.
- **Refresh state:** only reads the float and publishes the state. It never
  turns the pump on.
- **Reset statistics:** sets `fill_count` and `total_fill_seconds` to zero and
  clears the last-fill fields. It is stored in NVS.
- **Restart:** publishes `offline`, reboots, and publishes `online` again after
  reconnecting. The fill counters survive because they are stored in NVS.
- **Availability:** the MQTT Last Will publishes retained `offline` if the
  device disconnects ungracefully. Home Assistant marks the entities
  unavailable until the device reconnects and publishes `online`.
- **Reporting:** the state is published at each wakeup, at the start of a fill,
  once per second during the fill, and at the end of the fill. All state
  messages are retained.
- **Connectivity:** the device stays connected to Wi-Fi and MQTT between
  checks. It does not deep-sleep, which keeps buttons and commands responsive
  and lets HA show live availability.

---

## 9. Troubleshooting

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

## 10. Project layout

```
.
├── CMakeLists.txt
├── .env.example              # Wi-Fi credential template (copy to .env)
├── .env                      # your Wi-Fi credentials (gitignored)
├── sdkconfig.defaults        # non-secret defaults (TLS bundle, HA integration on)
├── tools/
│   └── generate_wifi_config.py  # builds main/wifi_config.h from .env
├── main/
│   ├── CMakeLists.txt
│   ├── Kconfig.projbuild     # all Water Feeder Configuration options
│   ├── idf_component.yml     # MQTT component + optional Wi-Fi remote support
│   ├── wifi_config.h.in      # template for the generated Wi-Fi header
│   ├── wifi_config.h         # generated from .env at build time (gitignored)
│   └── app_main.c            # feeder logic, MQTT, HA discovery
└── README.md
```

Wi-Fi credentials live in `.env`, which is excluded from version control by
`.gitignore`. Broker URI and MQTT credentials live in `sdkconfig`, which is
also gitignored.

---

## 11. Multiple feeders

Give each device a unique `WATER_FEEDER_MQTT_BASE_TOPIC` (for example
`water_feeder_balcony` and `water_feeder_garden`) and a unique device name.
Each base topic creates its own Home Assistant device and entity IDs.
