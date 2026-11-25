# InSight Pro Bluetooth protocol

How the AvidAqua InSight Pro shares its readings over Bluetooth Low Energy, as decoded for this project. Nothing here is from AvidAqua; it was worked out from the InSight's GATT table, from reads, and from a Bluetooth log of the AvidAqua app. It can change with any InSight firmware update.

The InSight advertises service UUID `69d6d6d1-485d-4202-9f4f-7d6869c5e04a`, and its manufacturer data contains its serial number, which starts with `INSP-`.

Byte order is little-endian throughout.

## Firmware 2026.11.12 and later: the ASB protocol

The InSight sends nothing until asked. A client writes requests and the InSight answers in chunks. No pairing, login or encryption is involved.

| Characteristic | Handle* | Properties | Use |
|---|---|---|---|
| `33cc22bb-11aa-0000-8010-00d0cefa0b01` | 0x002a | read, notify | `ASBC` capabilities |
| `33cc22bb-11aa-0000-8010-00d0cefa0b02` | 0x002d | write | `ASBQ` requests |
| `33cc22bb-11aa-0000-8010-00d0cefa0b03` | 0x002f | read, notify | Answers |
| `33cc22bb-11aa-0000-8010-00d0cefa0b04` | 0x0032 | write | Not used by the app in the captured session |
| `33cc22bb-11aa-0000-8010-00d0cefa0b05` | 0x0034 | read, notify | `ASCR` block, not yet decoded |

All five are in service `0x040b`. *Handles are as seen on one unit; find characteristics by UUID.

Turn on notifications for `…0b03` (write `01 00` to its client configuration descriptor) before sending requests.

### Capabilities (`ASBC`)

Reading `…0b01` returns 20 bytes, for example:

```
41 53 42 43  01 00  02 00  01 00  0b 00  e0 00  16 00  1d 00  10 00
```

After `ASBC`, eight 16-bit values: 1, 2, 1, 11, 224, 22, 29, 16. Known so far: 224 is the largest answer chunk, 22 matches the highest dataset ID seen, 29 matches the number of command kinds, and 16 is the dataset that lists them (the command registry). The rest are not yet decoded.

### Requests (`ASBQ`)

Written to `…0b02`, with a write that expects a response:

| Bytes | Field |
|---|---|
| 4 | `ASBQ` |
| 1 | version, `01` |
| 1 | operation: `01` read one chunk, `02` subscribe or unsubscribe |
| 1 | flag: for operation 2, `01` subscribe, `00` unsubscribe; `00` for operation 1 |
| 1 | number of dataset IDs that follow |
| 2 | chunk size: the app asks for 224 (`e0 00`) for reads and 160 (`a0 00`) for subscriptions |
| 4 | offset, for reads |
| 2 × n | dataset IDs |

Read the first chunk of dataset 1:

```
41 53 42 51 01 01 00 01 e0 00 00 00 00 00 01 00
```

Subscribe to datasets 1 and 5:

```
41 53 42 51 01 02 01 02 a0 00 00 00 00 00 01 00 05 00
```

After a subscription, the InSight sends each dataset whenever it changes; dataset 1 arrives about every 2 seconds. The app renews its subscriptions every few seconds; this bridge does so every 20 seconds.

### Answers

Each notification or read of `…0b03` carries one chunk:

| Bytes | Field |
|---|---|
| 1 | version, `01` |
| 1 | `01` if this is the last chunk, else `00` |
| 2 | dataset ID |
| 4 | offset of this chunk in the dataset |
| 4 | total size of the dataset |
| 2 | size of this chunk |
| n | data |

Join the chunks in order until the total size is reached.

### Datasets

A complete dataset is [CBOR](https://cbor.io), starting with the self-describe tag (`d9 d9 f7`), then a map:

```
{"v": 1, "ds": <id>, "t": <timestamp ms>, "f": [<field names>], "r": [[<row>], ...]}
```

`f` names the columns; each row in `r` has one value per column. Sensors are identified by a uid such as `insight:123456:SCD30_CO2` (the number is the InSight's serial without the letters and dashes) or `apex:AC5L:000000:base_pH` for a reading taken from a connected Apex.

Dataset 16, the command registry, names every dataset. The names below are the InSight's own; the contents are what was seen.

| ID | Name | Contents |
|---|---|---|
| 0 | sensors_schema | Sensor list: uid, display_name, metric, unit, hardware_model, source, alarm settings |
| 1 | sensors_status | **Live values**: uid, status, origin, signal_class, attention_level, value (number), display_value (text), observed_at_ms |
| 2 | control_points_schema | Not captured |
| 3 | control_points_status | Not captured |
| 4 | home_page_config | Home-screen slot assignments: slot_id, assignment_source, display_name, target |
| 5 | home_page_status | **Screen tiles**: slot, uid, status, title, value (text), unit, widget_type, widget_type_id, range, alert, observed_at_ms |
| 6, 7 | timers_page_config, timers_page_status | Not captured |
| 8, 9 | controls_page_config, controls_page_status | Not captured |
| 10 | display_privacy_config | Display settings: home surface, night mode, quiet hours, controls lock |
| 11 | display_privacy_status | Brightness, night mode and lock state |
| 12 | alarms_config | Alarm settings, per sensor |
| 13 | alarms_active_status | Active alarms (empty when none) |
| 14 | faults_status | Not captured |
| 15 | aquarium_current_state_status | Not captured |
| 16 | device_capabilities | Command registry: command kinds and dataset lists |
| 17 | provider_discovery_status | Controllers found on the network (see below) |
| 18 | provider_links_config | The linked controller: name, IP address, port |
| 19 | provider_links_status | The link's state and reachability |
| 20 | calibration_status | Sensor calibration: CO2 mode and baseline, temperature and humidity offsets for the SHT20 and SCD30 |
| 21 | wifi_network_status | Network, signal, nearby networks |
| 22 | insight_home_badge_status | On-screen notices (style, count, entries) |

The bridge's `/provider` page reads datasets 17 to 20 once and shows them as text.

### Controllers (Neptune Apex)

The InSight finds a Neptune Apex on its own:

1. It looks for mDNS `_http._tcp` services whose TXT record carries the keys an Apex uses: `hn` (name), `if` (`eth0`), `sn` (serial number) and `os` (Apex firmware, for example `5.15L_6B26`). Those appear in dataset 17.
2. When a controller is linked, it reads `/rest/status/health`, `/rest/config` and `/rest/status` from it with an HTTP Basic login (an Apex's factory login is `admin` / `1234`), and repeats `/rest/status` about every 10 seconds.
3. Each Apex input becomes a sensor with uid `apex:<serial>:<input did>`, for example `apex:AC5L:000000:base_pH`, and shows on the InSight like its own sensors.

It can list several controllers in dataset 17 but links only one; linking another replaces the first.

The InSight's own sensors are the Sensirion SCD30 (CO2, temperature, humidity), the SGP30 (TVOC) and an SHT20 (temperature, humidity). Temperature arrives in °F.

### Other characteristics

| Characteristic | Notes |
|---|---|
| `bbaa9988-7777-5544-3322-1100ffeedd01` | 77 bytes: a binary copy of the calibration in dataset 20 (32-bit floats from byte 8: CO2 baseline, SHT20 temperature offset, SHT20 humidity offset, SCD30 temperature offset, SCD30 humidity offset). Not live readings. |
| `99887766-5544-3322-1100-ffeeddccbb02` | Link status for a connected Apex (IP address, port, serial, name), sent every few seconds |
| `88776655-4433-2211-00ff-eeddccbbaa01` … `aa03` | Wi-Fi setup. Writing here can change the InSight's network settings. |
| `f0b12e9c-2bdd-4d9f-9bff-4f6c985a3c12` | JSON: firmware version, MAC addresses, sensor list |
| `4ad7a109-7e41-4d7c-4b6d-2b831f5a8e01` | JSON: device identity and lifecycle state |

## Firmware before 2026.11.12: the tile list

Older firmware kept the screen's tiles in one characteristic that anyone could read or subscribe to:

- Service `00000406-0000-1000-8000-00805f9b34fb`
- Characteristic `b0a09080-7060-5040-3020-10ffeeddcc02` (read, notify)

Format:

| Bytes | Field |
|---|---|
| 1 | number of tiles |
| per tile: 3 | tile number, a 0/1 flag, a widget type ID |
| per tile: 4 texts | label, key, value, unit; each is one length byte followed by that many bytes |

For example: label `CO2`, key `insight::SCD30_CO2`, value `783`, unit `ppm`. Values are text, as shown on screen.

The bridge still supports this format, so it works with InSights that haven't been updated.
