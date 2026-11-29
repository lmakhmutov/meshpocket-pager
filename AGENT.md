# Working on this project

Rules for anyone (person or agent) changing the code here.

## Building

- Never build on the workstation and never install toolchains there. All builds run on the builder in its PlatformIO directory; access, paths and the exact commands are in `.claude/memory/builder.md`.
- Sync the tree to the builder without `.pio`, `.claude`, `out`, `.git` and `base/embed`, run `pio run` in `meshpocket/` first and then in `base/`, and stop if either fails.
- The builds make the flash images themselves: the pager build writes `firmware.uf2`, the base build embeds it (served at `/pager.uf2`) and writes `firmware-merged.bin`. Copy `firmware.uf2`, `firmware.zip` and `firmware-merged.bin` into `out/` as `meshpocket.uf2`, `meshpocket-dfu.zip`, `base-merged.bin`.
- Library and platform versions are pinned in each `platformio.ini`. Pin new ones to a release that is at least a couple of weeks old.

## Changing things

- There is no compatibility between firmware versions while the project is in active development. Protocol and config formats change freely; after such a change all bases and pagers are reflashed together.
- `pager_proto.h` is shared. A change there affects both firmwares: build both.
- The pager runs on a battery. Any feature that wakes the CPU, the radio or the e-ink costs power; say how much when proposing it.
- Frequency and TX power are user settings. The firmware enforces only hardware limits (863-870 MHz, -9..22 dBm); legality depends on the country.

## Tests

Host tests in `tests/` cover `pager_proto.h` (formats, codec, airtime), the pager settings parser (`meshpocket/src/config_text.cpp`) and the region tables. Run them on the builder with `cd tests && pio test` whenever those files change; add a test for any new pure function.

## Review

Each change goes through, in order:

1. a successful build of both firmwares, and passing host tests when protocol or parser code changed;
2. a pass over new and changed comments and docs, removing ones that only make sense with the conversation history;
3. an independent correctness review of the diff, then fixes and a rebuild.

Commit when the owner asks, with a conventional-commit message that says what changed and why.

## Style

- C++: Arduino framework, 4-space indent, `namespace {}` for file-local code, `constexpr` for constants.
- Comments explain why, not what. Use `NOTE:` for a known limit that is fine as is and `TODO:` for something to come back to.
- User-facing text on screens and web pages is in Russian; code, comments and logs are in English.
