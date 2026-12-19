# Start here

Short orientation for a new working session on this project.

1. Read `AGENT.md` for the rules: where to build, how changes are reviewed, style. Agents also get `CLAUDE.md`, which repeats the hard rules.
2. Read `README.md` for what the system does and how a user sets it up.
3. Read the project memory in `.claude/memory/` (not in git): `MEMORY.md` is the index. It holds the hardware the user owns, the builder access and commands, and workflow preferences.
4. Check the state: `git log --oneline | head`, `git status`, and whether `out/` holds images newer than the last commit.

## Map

| Path | What |
|---|---|
| `common/pager_proto/src/pager_proto.h` | Packet format, encryption, frequency/mode/power helpers, shared by both firmwares |
| `meshpocket/src/main.cpp` | Pager: radio duty-cycle RX, e-ink UI, button, clock, history, diagnostics screen |
| `meshpocket/src/config_text.cpp` | Pager settings text: parse and format (no Arduino, host-tested) |
| `meshpocket/src/config.*` | Pager settings storage in internal flash and the baked-in UF2 settings page |
| `meshpocket/scripts/`, `base/scripts/` | Build steps: pager UF2, embedding it in the base, merged base image |
| `meshpocket/variants/`, `meshpocket/boards/` | MeshPocket board definition for the Adafruit nRF52 core |
| `meshpocket/linker/` | Pager linker script: the core's plus a NOINIT region for the reset record |
| `base/src/main.cpp` | Base: WiFi/AP, HTTP API, MQTT and Home Assistant, LoRa TX with retries, airtime budget, beacons, pager registry and release, web firmware update, sensors, RTC, OLED |
| `base/src/web_page.h` | Web pages `/` and `/setup` |
| `base/src/regions.h` | Regional channel plans: channels, power ceiling and duty limit per channel |
| `tests/` | Host tests (PlatformIO native): protocol, codec, settings parser, regions |
| `docs/measurement.md` | Plan for a delivery and range check on hardware (no current measurement: the pagers are factory units) |
| `docs/i2c-wiring.svg` | Wiring of all I2C devices (BME280/BMP280, DS3231) to the base |
| `out/` | Built images, not in git |

## Hardware

Two Heltec MeshPocket (nRF52840, SX1262, 2.13" e-ink, 868 MHz) as pagers, two Heltec Wireless Stick V3 (ESP32-S3, SX1262, 0.49" OLED) as bases.
