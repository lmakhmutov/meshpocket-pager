# CLAUDE.md

LoRa pager system: MeshPocket pagers (`meshpocket/`), Wireless Stick V3 bases (`base/`), shared protocol (`common/pager_proto/`). Orientation is in @INIT.md, working rules in @AGENT.md, user-facing behaviour in `README.md`.

## Hard rules

- Never build, test or install toolchains on this machine. Everything runs on the builder; how to reach it and the exact sync, build, test and image commands are in `.claude/memory/builder.md`. Stop at the first failed build: the merge step would otherwise pick up an old `firmware.bin`.
- Builder addresses, credentials and other projects never go into tracked files.
- Commit only when the owner asks. Push nowhere unless asked.
- Project memory lives in `.claude/memory/` (excluded from git). Update it there.

## After a code change

1. Build `meshpocket/`, then `base/` on the builder; run `cd tests && pio test` if the protocol, the codec, `config_text.cpp` or `regions.h` changed.
2. Copy the images into `out/` (`meshpocket.uf2`, `meshpocket-dfu.zip`, `base-merged.bin`).
3. Check new and changed comments and docs, then get an independent review of the diff and fix what holds up.
4. Update `README.md` (Russian, for the user) and `INIT.md`/`AGENT.md` when behaviour, files or rules change.
5. Report to the owner in Russian: what changed, the power cost on the pager, and whether a reflash of the bases and a re-release of the pagers is needed.

## Things that are easy to get wrong

- `pager_proto.h` is compiled into both firmwares and into the host tests (`PAGER_PROTO_NATIVE` hides RadioLib). Any protocol change means both firmwares and a re-release of every pager; no compatibility between versions is kept.
- Pager settings travel inside the pager image: a 4 KB slot (`kSettingsSlot` in `meshpocket/src/config.cpp`) that the base overwrites on release. The UF2 bootloader drops blocks outside its app area and then never finishes the copy, so nothing may be written outside the firmware's own address range.
- Range-test pings have their own seq counter and are answered with Pong, not Ack, so a late answer can never mark a message delivered. Keep new request types apart the same way.
- The base's OLED is 64x32 (0.49"), with the top 5 rows under a sticker.
- Screen and web text is Russian; code, comments and logs are English.
