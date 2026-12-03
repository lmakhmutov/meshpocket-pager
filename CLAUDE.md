# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

LoRa pager system: MeshPocket pagers (`meshpocket/`), Wireless Stick V3 bases (`base/`), shared protocol (`common/pager_proto/`). Orientation is in @INIT.md, working rules in @AGENT.md, user-facing behaviour in `README.md`.

## Hard rules

- Never build, test or install toolchains on this machine. Everything runs on the builder; how to reach it and the exact sync, build, test and image commands are in `.claude/memory/builder.md`. Stop at the first failed build: the merge step would otherwise pick up an old `firmware.bin`.
- Builder addresses, credentials and other projects never go into tracked files.
- Commit only when the owner asks, and push only to `origin` (`git@github.com:lmakhmutov/meshpocket-pager.git`, branch `main`) when asked.
- The project belongs to Lmakhmutov studio and follows `../agent.md`: commit as `Lenar Makhmutov <admin@lmdev.tech>`, push with the studio SSH key, and keep the studio credentials out of the tree.
- Every commit message ends with the trailer `Co-Authored-By: Claude <noreply@anthropic.com>` (the owner asked for it).
- Project memory lives in `.claude/memory/` (excluded from git). Update it there.

## After a code change

1. Build `meshpocket/`, then `base/` on the builder; run `cd tests && pio test` if the protocol, the codec, `config_text.cpp` or `regions.h` changed.
2. Copy the images into `out/` (`meshpocket.uf2`, `meshpocket-dfu.zip`, `base-merged.bin`) along with the pager's `firmware.elf` as `meshpocket.elf` and a copy `out/elf/meshpocket-<stamp>.elf`. `meshpocket/scripts/build_stamp.py` gives every build a UTC stamp (it is a string in the ELF). After a hang or a fault the diagnostics screen shows the PC and the stamp; only the ELF with that stamp turns the PC into a function and line (copy it to the builder and run `arm-none-eabi-addr2line -f -e <elf> <PC>` with the PlatformIO toolchain there).
3. Check new and changed comments and docs, then get an independent review of the diff and fix what holds up.
4. Update `README.md` (Russian, for the user) and `INIT.md`/`AGENT.md` when behaviour, files or rules change.
5. Report to the owner in Russian: what changed, the power cost on the pager, and whether a reflash of the bases and a re-release of the pagers is needed.

## Tests

Host tests live in `tests/` (env `native`, built with `-DPAGER_PROTO_NATIVE`). On the builder: `cd tests && pio test` for everything, `pio test -f <suite>` for one suite (suites are the folders under `tests/test/`).

## How the pieces fit

- Radio link. The pager sleeps in SX1262 RX duty-cycle mode (`listen()` in `meshpocket/src/main.cpp`), so base packets carry a long preamble (`preambleSymbols()`) that a sleeping pager can catch. The base listens all the time, so pager packets use the short preamble.
- Delivery. The base sends `Msg` and retries with jitter until an `Ack` arrives (`Read` follows when the button is pressed). Both carry battery mV and the RSSI/SNR of the acked packet. Pagers ACK a broadcast in one of `kBroadcastAckSlots` random slots. Every base transmission counts against the channel's hourly duty limit from `regions.h`.
- Time and sensors. A starting pager broadcasts `TimeReq`; each base answers `Time` in a random `timeSlotMs()` slot. Bases also send a periodic un-ACKed `Beacon` with time and, when present, sensor values.
- Base tasks. `loop()` (core 1) owns the radio logic, storage, OLED and sensors and holds `stateLock` for each pass. The `web` task serves HTTP and the AP's DNS; its handlers run under `stateLock` via `locked()` and answer through `reply()`, which is sent after the lock is released. The `mqtt` task (core 0) is the only user of `PubSubClient`: `loop()` builds payloads and queues them with `mqttSend()`, incoming commands come back through a queue. The `radio` task (core 1, above `loop()`) is woken by DIO1: it ends a TX and, the moment a packet lands, reads it into `rxQueue` and restarts RX; `loop()` parses the queue. Every SX1262 call takes `radioLock` (after `stateLock`, never before), and while a packet is on air only the `radio` task touches the chip.
- Packet format. The header travels in clear because it holds the addressing. The payload is AES-128-CTR, followed by a 4-byte AES-CMAC over header and ciphertext. `kDefaultKey` applies until a key is configured.
- Build chain. `meshpocket/scripts/make_uf2.py` writes the pager UF2 after the build. `base/scripts/embed_pager.py` copies it into `base/embed/pager.uf2` before the base build, and that file is served at `/pager.uf2`. If the pager was not built, an empty file is embedded and the web page reports the firmware as missing. `base/scripts/merge_image.py` then writes the merged flash image. That is why `meshpocket/` builds first.
- Release. The base finds the UF2 blocks holding the `kProvisionMarker` slot and writes the settings text into them. The pager reads the text with `config_text.cpp`.

## Things that are easy to get wrong

- `pager_proto.h` is compiled into both firmwares and into the host tests (`PAGER_PROTO_NATIVE` hides RadioLib). Any protocol change means both firmwares and a re-release of every pager; no compatibility between versions is kept.
- Pager settings travel inside the pager image: a 4 KB slot (`kSettingsSlot` in `meshpocket/src/config.cpp`) that the base overwrites on release. The UF2 bootloader drops blocks outside its app area and then never finishes the copy, so nothing may be written outside the firmware's own address range.
- Range-test pings have their own seq counter and are answered with Pong, not Ack, so a late answer can never mark a message delivered. Keep new request types apart the same way.
- The base's OLED is 64x32 (0.49"), with the top 5 rows under a sticker.
- The pager links with `meshpocket/linker/meshpocket.ld`, the core's script plus a 64-byte NOINIT region at the start of RAM. The reset record in `main.cpp` lives there because the core's startup copies `.data` up to `__bss_start__` and clears `.bss`, so any other placement is wiped at boot.
- Screen and web text is Russian; code, comments and logs are English.
