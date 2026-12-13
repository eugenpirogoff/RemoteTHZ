# RemoteTHZ

Portable CAN diagnosis probe for Tecalor / Stiebel Eltron THZ heat pumps
(THZ 5.5 eco tested; THZ 504, 404 and 304 untested, see
[Supported heat pumps](#supported-heat-pumps)). Like a pocket Home Assistant: plug it
into the heat pump's CAN bus in any house, then log, inspect and change
settings from the device or a browser.

The CAN protocol and the entity set come from
[OneESP32ToRuleThemAll](https://github.com/kr0ner/OneESP32ToRuleThemAll)
(LGPL-3.0, vendored unmodified in `firmware/RemoteTHZ/src/wp_core`).

![Dashboard: live gauges, today's energy and COP, running states](docs/dashboard.png)

## Features

* **Read-only by default.** It reads every value the heat pump answers and
  never writes on its own. Writes stay locked until you unlock them.
* **Logging to SD.** Raw frames (candump), decoded frames and a value
  snapshot every 10 s. Works with or without WiFi.
* **Web dashboard.** Live gauges, today's energy and COP, every setting
  editable in place, 24 h charts and daily totals.
* **Operating mode timeline.** When the compressor, heating, hot water,
  heating rod, defrost or EVU lock switched, and why. Faults are marked at
  the exact time they were raised and cleared.
* **Fault history** with the THZ error code table.
* **Presets.** Capture all settings, compare them with the pump, write them
  back.
* **Firmware updates over WiFi** (`make ota`).

## Quick start

1. Wire the Unit CAN to Port A and the heat pump's CAN H/L (see
   [Hardware](#hardware)).
2. Build and flash once over USB: `make build upload`.
3. On the Cardputer, pick your WiFi network. The screen shows the probe's
   address.
4. Open `http://<ip>/` in a browser and enter the token `123456`.
5. Later updates over WiFi: `make ota IP=<ip> TOKEN=123456`.

With **No WiFi** at boot, the probe only listens and logs to the SD card.

## Supported heat pumps

| Model | Status |
|-------|--------|
| Tecalor THZ 5.5 eco | Tested on a real heat pump: 137 of 139 values answered |
| Tecalor THZ 504 | Included, not tested with RemoteTHZ yet |
| Tecalor THZ 404 | Included, not tested with RemoteTHZ yet |
| Tecalor THZ 304 | Included, not tested with RemoteTHZ yet |

The value tables for all four come from OneESP32ToRuleThemAll and are
generated at build time. Pick the model at boot (**Model**) or on the web
UI's Device tab. If you try a 504, 404 or 304, please open an issue with
the result.

* **SOL variants** (e.g. THZ 304 SOL, 404 SOL): they run as their base
  model. The solar values (upstream's opt-in `solar` package) are not read.
* **Not included:** the other heat pumps OneESP32ToRuleThemAll supports
  (Stiebel Eltron WPL 13/17/23/25, WPL-A 5/7, WPE-i, TTF 07). The protocol
  is the same, but RemoteTHZ only builds the THZ tables, and the
  dashboard and state tracking are built around THZ values. Adding one
  starts with `MODELS` in `tools/gen_entities.py` and needs testing on a
  real unit.

## Hardware

* [M5Stack Cardputer ADV](https://shop.m5stack.com/products/m5stack-cardputer-adv-version-esp32-s3)
  (StampS3A, ESP32-S3FN8, no PSRAM)
* [M5Stack Unit CAN](https://shop.m5stack.com/products/canbus-unitca-is3050g),
  isolated (CA-IS3050G, SKU U085), on Port A

| Unit CAN | wire   | Cardputer Port A | firmware |
|----------|--------|------------------|----------|
| RX       | white  | G1               | TWAI RX  |
| TX       | yellow | G2               | TWAI TX  |
| 5V       | red    | 5V               |          |
| GND      | black  | G                |          |

Bus side: the 4-pin HT3.96 terminal (JP1 in M5's schematic), pins 4-1 =
CAN_H, CAN_L, unused, SHIELD → heat pump CAN H, L and (optionally) shield/GND.

Before connecting:
1. Port A switch next to the connector on **5VOUT** (powers the unit).
2. No logic-level setting is needed. The unit's own LDO feeds the
   transceiver's logic side with 3.3 V (schematic U085 v1.1), which is safe
   for the S3.
3. With everything off, measure the resistance between H and L. About 60 Ω
   means the bus is terminated already, so leave out the loose 120 Ω resistor
   that comes with the unit. The board has no termination of its own.

Bus: 20 kbit/s, 11-bit ids. The probe sends with id **0x6a2**, upstream's
client id. The THZ 5.5 eco ignored requests from 0x6a3 (814 requests, no
answer, while it answered another client on 0x6a0), so the probe uses the id
the heat pump is known to answer. An esp32-can with upstream's default uses
the same id: when the probe hears another device sending with 0x6a2 it stops
transmitting (screen: "0x6A2 in use, unplug esp32", web header: "probe
silent") until that device has been quiet for 60 s.

## Boot: WiFi or logging only

On power-up the probe scans for WiFi and lists the networks (strongest
first, `*` = password, `saved` = last used). Below the list are **Rescan**,
**No WiFi: only log to SD**, **Own hotspot** and **Model**.

* **Enter on a network** asks for its password, shown in clear text while
  you type. Passwords are saved per network. A network with a saved password
  offers **Use saved password**, **Re-enter password** or **Forget
  password**. After it connects, the probe starts **Interface** mode.
* **No WiFi** (or `` ` ``) starts **Logging** mode.

### Logging (no WiFi)

Listen-only: the probe never transmits and WiFi is off. Every frame goes to
the microSD card. The screen cycles (Tab) through the live feed, key values,
a per-node summary and the properties seen. `r` starts a new file,
`` ` `` stops.

### Interface (WiFi)

* **Reads everything it can decode, never writes on its own.** It polls every
  entity of the model with CAN id 0x6a2 (one request per 250 ms,
  like upstream). Values with an upstream interval keep it. Settings are
  re-read every 15 min, so changes made on the panel or by other clients show
  up. Properties of the model table without an entity are asked for every
  30 min and decoded by their type; ones this heat pump never answers are
  dropped after 3 tries.
* **Writes are locked** at every start; the screen header shows `READ ONLY`.
  Setting values, applying presets and raw frames work only after an
  explicit unlock: the `READ ONLY` pill in the web header or key `w` on the
  status page (with a confirmation). The header then shows `WRITES ON`.
  Locking again always works: writes not sent yet are dropped (and logged).
  A write goes out only while the bus is healthy (someone acknowledges our
  frames), so nothing waits in the CAN queue for a bus to appear.
* **Records to the SD card automatically**, with the same detail as Logging
  mode plus its own requests and writes.
* Serves:
  * a web UI at `http://<ip>/` (overview, all entities with write controls,
    bus frames, property reads, logging control, log download)

  The access token is always `123456` (also shown on the Cardputer screen).

  The web server is ESP-IDF's `esp_http_server` in its own task: several
  connections at once, no waiting on idle keep-alive sockets. Handlers build
  their answer under one shared lock with the main loop and send it after
  releasing it. WiFi power save is off (the probe mostly runs on USB).

Polling is lighter than upstream in two ways:

* A due read is skipped if the value went over the bus within the last half
  interval anyway, for example because esp32-can polled it.
* Settings that never answered are asked for again after 60 s, then every
  3 min.

After a power cut the last mode resumes on its own after 10 s. Interface mode
retries the saved network (the router may still be booting) and falls back to
Logging rather than lose data.

Keys: `;` `.` up/down, `,` `/` left/right, Enter (or G0 button) select,
`` ` `` back, Tab next page. Text too long for its line (WiFi names in the
highlighted menu line, the file name on the status page) scrolls through.

## Log files (`/thz` on the SD card)

Every recording start creates three new files. They are named with a
running number and the local date and time of the start, for example
`0019_2026-12-08_21-15`. Without a clock (Logging mode has no WiFi, and this
board has no battery-backed clock) the name is just the number, for example
`0019`. If the board does have an RTC, the firmware uses it and keeps it set
from NTP.


* `<name>.log`: every raw frame in candump format
  (`(1733600000.123456) can0 180#D222FA000C0021`), readable by can-utils,
  SavvyCAN and python-can. Own transmissions are marked `; TX`.
* `<name>.csv`: every frame decoded:
  `time,dir,can_id,sender,type,target,prop,name,raw,value`. Unknown
  properties appear as `UNKNOWN` with their raw value. It also has event rows
  (`dir=EV`):
  * `session` (start/stop, model, firmware)
  * `bus` (state change or new error counts, as they happen)
  * `stats` (counters, frames/s and heap, every 60 s)
  * `write` (entity, new and old value, raw)
  * `raw_frame`, `model`, `wifi` (connect, lost, reconnected)
  * `clock`
* `<name>.values.csv`: a snapshot of every entity of the model every 10 s,
  one column per entity, ready for a spreadsheet.

Timestamps are wall-clock (NTP) in Interface mode and uptime in Logging mode.
The header line says which. If NTP arrives only after a file was started, a
`clock` event records the uptime-to-epoch offset so the file can be
converted.

### Analyzing logs

`tools/analyze_log.py` summarizes any of the three files without opening
them by hand (Python 3 standard library only, a 20 MB log takes a few
seconds): time span, fault codes, bus-error incidents, status bits
(service, hot water, defrost, utility lock, booster heater), compressor
runs, counters and their drops, extremes, setting changes, and for the raw
`.log` the registers that never answer and writes from other nodes.

```sh
tools/analyze_log.py 0150.csv --hourly
tools/analyze_log.py 0150.csv --preset presets/pirogoff-efficiency-preset.json
tools/analyze_log.py 0150.values.csv --clock-from 0150.csv   # uptime -> local time
tools/analyze_log.py 0150.log --clock-from 0150.csv --only raw
```

## Dashboard (web UI, first tab)

The same information as the THZ view of the home Home Assistant dashboard,
calculated on the probe so it works in any house:

* **Live:** needle gauges like the Home Assistant gauge cards: total power
  (compressor + fan + NHZ, 0-6000 W, amber above 3 kW), hot water (30-70 °C, red
  below 38, amber below 44, green above), flow (20-60 °C, with target and
  return), outdoor, compressor modulation and system pressure (green 1-2.5
  bar).
* **Today:** electricity (total, hot water, heating, ventilation, NHZ), heat (hot water,
  heating, recovery), COP for hot water and for heating (heating includes the NHZ).
* **Status:** chips that light up while running: program, compressor,
  heating, hot water, NHZ, ventilation, defrost, summer, EVU lock, legionella run,
  filter, fault.
* **Values:** outdoor, room, return, speed, modulation, fan power, flow rate,
  pressure, power demand, heat output.
* **Settings:** hot water, heating curve, ventilation levels and operating
  parameters, each editable in place.
* **24 h history** in 5-minute averages, with the same charts as at home:
  power, hot water, heating circuit, refrigerant circuit, pressures, fans, exhaust
  air. A red line marks the exact time a fault was raised, a dashed green
  line when it cleared.
* **Operating mode, 24 h:** one lane per state (compressor, heating, hot water,
  NHZ, defrost, EVU lock, summer, cooling) plus the program switch. Hover or
  tap a bar for the reason. Below it, the **changes and faults** table lists
  every switch with its likely cause, worked out from the values at that
  moment (for example "hot water priority, heating paused" or "tank 42.5 °C
  below target 48 °C − hysteresis"). The probe checks the states every 2 s
  and appends changes to `/sites/<site>/states.csv`.
* **Per day:** electricity and heat over the last 30 days, a monthly sum,
  heating electricity per degree day (20 °C base, only days with 5 Kd or
  more), COP per day, outdoor average, meter readings and lifetime COP.

The calculations follow the home HA helpers:
* NHZ power = stage × 230 V × 12.6 A, with stage 2 assumed when the NHZ runs
  at NE stage 0.
* Modulation = speed / 90 Hz.
* Legionella run = hot water target ≥ legionella temperature − 0.5 K.

Ventilation and NHZ energy are integrated by the probe itself, so they only
cover the time it was attached. Days marked partial are shown faded. The
probe keeps history per **site** in `/sites/<site>/history.csv` and
`daily.csv` on the SD card. The site defaults to the WiFi name and can be set
on the Device tab. On its own hotspot without internet, the browser sets the
probe's clock.

Not included, because it depends on the house and not on the THZ: PV boost,
evening buffer, party mode, house consumption without THZ, the community
statistics and voice control.

## Faults (error codes)

The THZ reports its **current** fault over CAN (`FEHLERMELDUNG`, Kessel property 0x0001; error number N
is sent as N * 256). Its internal fault memory is not in the known CAN tables, so the probe keeps its own
history.

- **Reading:** in WiFi mode the probe asks for the code every 60 s. Logging mode (no WiFi) never
  transmits, so it only sees the code when another device (for example esp32-can) asks for it.
- **Explanation:** all 53 THZ codes (names from the Tecalor commissioning manual's Meldungsliste) come
  with what they mean and what to check first. These texts are general guidance, not the
  manufacturer's; refrigerant work needs a certified technician.
- **Warnings:** service due, filter change (from the status word) and heating water pressure below 1 bar.
- **Stored:** every change (new fault, cleared, warning on/off) is appended to `/faults.csv` on the SD card:
  `epoch,uptime_s,site,event,raw,code,name`. It is also an `EV` row in the session log.
- **Where to see it:**
  - Cardputer: page "Faults" in both modes; the Values page shows `E13 Kaeltemittelmangel`.
  - Web: tab **Faults** (current fault, warnings, history, searchable code table, Read now, CSV
    download, clear), a red banner on the Dashboard, and a header pill.
  - API: `GET /api/faults[?table=1][&csv=1]`, `POST /api/faults/read`, `POST /api/faults/clear`.

## Presets

A preset is a named set of every THZ setting. It can be applied to a heat
pump as a whole. You manage presets on the web UI's **Presets** tab.

* **Capture preset** reads every entity of the model and stores it under a
  name in `/presets/<name>.json` on the SD card. Writable entities go under
  `settings`, everything else under `values`. The exact raw values are kept
  too. Entities that don't answer are asked for again twice and then listed
  under `missing`; only values read during the capture count. Numbers are stored at full precision, not rounded like the
  screen. A setting off the panel's step (e.g. 44.3 °C where the panel uses
  0.5 steps, set by a service tool) is restored exactly from its raw value,
  never outside the limits. A setting that can't be written back (a mode that
  decodes as unknown) is kept under `values` and listed in `not_restorable`.
* **Progress:** a running capture shows values read of total with a bar; an
  apply shows settings written and confirmed by read-back, and lists those
  not confirmed yet (web Presets tab and the bottom line
  of the Cardputer screen).
* **Compare / apply** shows every setting with its preset value, current
  value and status (same / differs / not read yet / invalid). You can then
  write the differing and unconfirmed settings or all of them. The first skips a setting
  only if the heat pump confirmed the same value within the last 30 minutes;
  changes made on the panel or by another client (esp32-can) are tracked.
  Before anything is written,
  every value is checked against the model's limits and the preset's model
  must match. If one setting fails, nothing is written. `values` are
  reference only and are never written.
* **Import** uploads a preset JSON. **Download** saves one to your computer.

Built-in presets come from `presets/*.json` in this repo. `make build`
validates them against the model tables (`tools/embed_presets.py`) and
compiles them in. `presets/pirogoff-efficiency-preset.json` holds all 46 writable
settings of the THZ 5.5 eco at home, copied from Home Assistant (`esp32-can`).
It also has 16 read-only setting values as reference. Six of those
(PROP_ANTEIL_HZ, INTEGRALANTEIL_INV_HZ, MAX_NE_STUFE_HZ, BIVALENZPUNKT_HZ,
ZEITSPERRE_NE_HZ, KORREKTUR_AT) are not in upstream's property table.

## Firmware update over WiFi

```sh
make ota IP=192.168.20.95 TOKEN=123456
```

Builds, then uploads `build/RemoteTHZ.ino.bin` to `POST /api/firmware` (needs
the token). The image goes into the other OTA slot and is verified before the
probe restarts into it; a broken or interrupted upload keeps the old
firmware. Takes about 10 s. The first
install still needs USB (`make upload`).

## Memory

The Cardputer ADV has no PSRAM: about 320 KB of RAM is shared by WiFi, the
screen and everything else. So:

* The screen buffer is 8-bit colour (32 KB instead of 64 KB).
* The 24 h history and the daily rows are not kept in RAM; `/api/history`
  and `/api/daily` stream them from `history.csv` / `daily.csv` on the card.
* Web answers are built in 1 KB blocks (no large contiguous buffer); big
  lists (entities, files, fault codes) are written one item at a time.
* The file list reads FAT directory entries directly instead of opening
  every file.
* In WiFi mode the serial port prints `heap free / largest / min` every 10 s;
  `/api/overview` reports the same plus the last reset reason.

## Build

Requires `arduino-cli` with the esp32 core 3.x, the libraries `M5Cardputer`
and `ArduinoJson`, and Homebrew `universal-ctags` (the bundled ctags is
x86-only). The sketch keeps `setup()`/`loop()` in `src/main.cpp`, because
arduino-cli inserts broken prototypes into the `.ino` when it runs with
universal-ctags.

```sh
make sync      # vendor upstream wp_core @ pinned commit, regenerate model tables
make test      # host tests: framing, value decoding, generated tables
make build
make upload    # USB, Cardputer in download mode if needed (hold G0 while plugging in)
```

`tools/gen_entities.py` runs upstream's `property.h` through the C
preprocessor once per model define, and walks the model's YAML packages to
build `src/thz/models_gen.h`. An entity whose property is not defined for a
model aborts generation, so upstream changes cannot drift silently.
