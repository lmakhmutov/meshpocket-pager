# Working on this project

Rules for anyone (person or agent) changing the code here.

## Building

- Never build on the workstation and never install toolchains there. All builds run on the builder in its PlatformIO directory; access, paths and the exact commands are in `.claude/memory/builder.md`.
- Sync the tree to the builder without `.pio`, `.claude`, `out`, `.git` and `base/embed`, run `pio run` in `meshpocket/` first and then in `base/`, and stop if either fails.
- The builds make the flash images themselves: the pager build writes `firmware.uf2`, the base build embeds it (served at `/pager.uf2`) and writes `firmware-merged.bin`. Copy `firmware.uf2`, `firmware.zip` and `firmware-merged.bin` into `out/` as `meshpocket.uf2`, `meshpocket-dfu.zip`, `base-merged.bin`, and the pager's `firmware.elf` as `meshpocket.elf`, with a copy `out/elf/meshpocket-<stamp>.elf` named after the build stamp the diagnostics screen shows (needed to look up the PC that the diagnostics screen shows after a hang or a fault).
- Library and platform versions are pinned in each `platformio.ini`. Pin new ones to a release that is at least a couple of weeks old.

## Changing things

- There is no compatibility between firmware versions while the project is in active development. Protocol and config formats change freely; after such a change all bases and pagers are reflashed together.
- `pager_proto.h` is shared. A change there affects both firmwares: build both.
- The pager runs on a battery. Any feature that wakes the CPU, the radio or the e-ink costs power; say how much when proposing it. Delivery reliability wins over small savings: do not shorten the RX window or the preamble margin for a few percent of battery.
- Pagers are configured only by the base, through the settings page baked into the released UF2. There is no config drive or other settings path on the pager.
- Deleting a pager on the base needs the typed name or ID; keep that confirmation for any new destructive action.
- On the base, shared state (message log, pagers, `cfg`, OLED) is touched only under `stateLock`. A new HTTP route goes through `locked()` and answers with `reply()`/`sendJson()`; anything slow (a LittleFS write, a large download, a WiFi scan) runs with the lock released; the few NVS writes of a settings change stay under it. Only the `mqtt` task touches `PubSubClient`, so publish through `mqttSend()`. Every radio call takes `radioLock`; received packets arrive in `loop()` through `rxQueue`.
- Bases are updated over the web (`POST /api/update`), which writes only the app into the other OTA slot. A change to the partition table, the bootloader or the flash layout therefore needs a USB flash of every base; say so when proposing one. A web-updated firmware runs on trial until `confirmFirmware()`; a timer restarts one that does not finish `setup()` within a minute, so the bootloader goes back to the previous firmware.
- Frequency and TX power are user settings. The pager enforces only hardware limits (863-870 MHz, -9..22 dBm). The base checks them against the selected region in `regions.h` and keeps its own transmissions within the channel's hourly duty limit. EU868 is the default region.

## Tests

Host tests in `tests/` cover `pager_proto.h` (formats, codec, airtime), the pager settings parser (`meshpocket/src/config_text.cpp`) and the region tables. Run them on the builder with `cd tests && pio test` whenever those files change; add a test for any new pure function.

## Review

Each change goes through, in order:

1. a successful build of both firmwares, and passing host tests when protocol or parser code changed;
2. a pass over new and changed comments and docs, removing ones that only make sense with the conversation history;
3. an independent correctness review of the diff, then fixes and a rebuild.

Commit when the owner asks, with a conventional-commit message that says what changed and why. The repository is `lmakhmutov/meshpocket-pager` on GitHub; commits go out as `Lenar Makhmutov <admin@lmdev.tech>`, never under a personal address.

## Style

- C++: Arduino framework, 4-space indent, `namespace {}` for file-local code, `constexpr` for constants.
- Comments explain why, not what. Use `NOTE:` for a known limit that is fine as is and `TODO:` for something to come back to.
- User-facing text on screens and web pages is in Russian; code, comments and logs are in English.
