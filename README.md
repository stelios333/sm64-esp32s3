# Super Mario 64 on the T-Deck (ESP32-S3)

A vibe-coded port of the Super Mario 64 decomp to the LilyGo T-Deck
(ESP32-S3, 16 MB flash, 8 MB PSRAM, 320×240 display).

The port uses a fixed-point software rasteriser, the T-Deck keyboard and
trackball for input, and I²S audio through the MAX98357A amplifier on the
T-Deck Plus. Saves persist in flash via NVS.

## Screenshots
<p float="left">
  <img src="screenshots/BOB.jpg" alt="BOB" width="200"/>
  <img src="screenshots/castle_grounds.jpg" alt="Castle grounds" width="200"/>
  <img src="screenshots/goddard.jpg" alt="Mario head" width="200"/>
</p>

## Requirements

- LilyGo T-Deck with ESP32-S3, 16 MB flash and 8 MB PSRAM (tested on the
  T-Deck Plus for audio)
- PlatformIO CLI
- Host `make`, a C/C++ compiler and Python 3 for the first-time asset build
- A **LEGALLY OBTAINED** US Super Mario 64 ROM (SHA-1
  `9bef1128717f958171a4afac3ed78ee2bb4e86ce`), placed at
  `sm64/baserom.us.z64`

No compiled binary and no copyrighted game assets are included in this repository. On the first
build, the game assets are generated from your ROM into `gen/`.

## Build and flash
**Recommended configuration:**\
160×120, sky/fog disabled, audio reverb off:
```sh
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN" pio run -e tdeck-soft-160x2-nosky -t upload
```
(Much) slower 320x240 build:
```sh
pio run -e tdeck-soft-run -t upload
```
Check `platformio.ini` for more build configurations/flags.

## Performance

| Build | Resolution | Engine time | Frame rate
|---|---|---:|---:|
| `tdeck-soft-160x2-nosky` | 160×120, doubled | ~30-60 ms/frame | ~16-30 fps
| `tdeck-soft-nosky` | 320×240 | ~60-80 ms/frame | ~10-16 fps

For more detailed benchmarks check [`bench/RESULTS.md`](bench/RESULTS.md).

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

## Known issues
In-game text is illegible at 160x120, file select screen background is too far back so it is culled (not rendered).

## Contributing
Pull requests are welcome especially those adding support for new boards/devices. 
Ensure you don't accidentally include copyrighted assets in your commits.\
AI-assisted PRs are permitted as long as:
1. You disclose its usage in the PR description.
2. You know what you're doing.
3. The PR body/description is written by YOU to prove so. \

Low-effort "slop" PRs will be immediately closed without further notice.

## Support This Project
If you find this project helpful, consider supporting it with cryptocurrency:
| | |
|---|---|
| **Bitcoin (BTC)** | `bc1qsq7kfs7w2j4de52807awzp0juqg7e3x6y9lwes` |
| **Ethereum (ETH)** | `0xc5707465ABeec5Fe0886ce7D295949104cE44B9b` |
| **Solana (SOL)** | `CHjduKqcPG1RHz7gMpAR18fwH7VQB2qRyRbovqwgdyk2` |