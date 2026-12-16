# Super Mario 64 on the T-Deck (ESP32-S3)

A port of the Super Mario 64 decompilation to the LilyGo T-Deck
(ESP32-S3, 16 MB flash, 8 MB PSRAM, 320×240 display).

The port uses a fixed-point software rasteriser, the T-Deck keyboard and
trackball for input, and I²S audio through the MAX98357A amplifier on the
T-Deck Plus. Saves persist in flash via NVS.

## Requirements

- LilyGo T-Deck with ESP32-S3, 16 MB flash and 8 MB PSRAM (tested on the
  T-Deck Plus for audio)
- PlatformIO CLI
- Host `make`, a C/C++ compiler and Python 3 for the first-time asset build
- A US Super Mario 64 ROM (SHA-1
  `9bef1128717f958171a4afac3ed78ee2bb4e86ce`), placed at
  `sm64/baserom.us.z64`

No copyrighted game assets are included in this repository. On the first
build, the game assets are generated from your ROM into `gen/`, which is
ignored by git. Keep `sm64/baserom.us.z64` out of commits.

## Build and flash

Connect the T-Deck over USB and adjust the port if needed (`/dev/ttyACM0` on
Linux):

```sh
# Playable 320×240 build (free-running, no frame limit)
pio run -e tdeck-soft-run -t upload --upload-port /dev/ttyACM0
```

For the faster, lower-resolution play build (160×120 doubled to the full
panel, sky/fog disabled, audio reverb off):

```sh
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN" \
  pio run -e tdeck-soft-160x2-nosky -t upload --upload-port /dev/ttyACM0
```

Other environments in `platformio.ini` are measurement/development builds and
stop after 120 frames. Build without `-t upload` first if you only want to
compile.

## Performance

All numbers are from the T-Deck at the standard 120-frame `LEVEL_BOB` test
(`SM64_BOOT_LEVEL=LEVEL_BOB`, no free-run):

| Build | Resolution | Engine time | Frame rate | Checksum |
|---|---|---:|---:|---|
| `tdeck-soft-160x2-nosky` | 160×120, doubled | ~50.3 ms/frame | ~19.8 fps | `13c298d1` |
| `tdeck-soft-nosky` | 320×240 | ~82.0 ms/frame | ~12.2 fps | `4ee559ee` |

The 160×120 build is the recommended play configuration. These are the
120-frame measurement builds; see [`bench/RESULTS.md`](bench/RESULTS.md) for
the full breakdown and more configurations.

## Controls

| N64 input | T-Deck |
|---|---|
| Stick | `W` `A` `S` `D` |
| A — jump | `L` or `Space` |
| B — punch / grab | `J` |
| Z — crouch / ground pound | `K` |
| Start | `Enter` |
| L — camera centre | `Q` |
| R | `E` |
| C buttons — camera | Trackball up / down / left / right |
| Volume down / up | `I` / `O` (audio builds) |

## Saves

Progress is stored automatically in NVS and survives resets and normal
firmware uploads. On a blank device, save file A is pre-seeded as a new file
so the game skips the intro cutscene and goes to the title screen.

Back up or restore the standard 512-byte SM64 save file (`.eep`):

```sh
# Save the board's current save to a standard 512-byte file
python3 tools/sm64_save.py backup sm64-save.eep

# Restore a standard 512-byte save file to the board
python3 tools/sm64_save.py restore sm64-save.eep
```

Both use `/dev/ttyACM0` by default; pass `--port /dev/ttyUSB0` to change it.
The tool extracts/rebuilds the save from the `nvs` partition's `sm64/eeprom`
blob, so normal firmware uploads don't affect saves. A full chip erase or the
`-DESP_SAVE_WIPE` debug build erases saves.

## Documentation

The engineering notes live alongside the code:

- [`01-architecture.md`](01-architecture.md) — system design
- [`04-platform-spec.md`](04-platform-spec.md) — display, input, audio, storage
- [`08-testing-and-debug.md`](08-testing-and-debug.md) — testing and debugging
- [`bench/RESULTS.md`](bench/RESULTS.md) — on-device measurements
- [`00-decisions.md`](00-decisions.md) — design decisions
