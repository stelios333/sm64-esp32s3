# Notes for agents working in this repo

## Default benchmark

The default benchmark build is `tdeck-soft-160x2-nosky` running the standard
120-frame test in BOB:

```sh
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB" \
    pio run -e tdeck-soft-160x2-nosky -t upload --upload-port /dev/ttyACM0
```

Do not benchmark the title screen; always boot straight into `LEVEL_BOB` and
keep the 120-frame limit (no `-DSM64_FREE_RUN`). Current reference numbers
(120 frames): engine ~50.13 ms/frame, wall ~50.31 ms/frame (19.9 fps), checksum
`13c298d1`. 320×240 (`tdeck-soft-nosky`) at 120 frames: engine ~81.72 ms/frame,
wall ~81.97 ms/frame (12.2 fps), checksum `4ee559ee`.

## Build variants

Every runnable variant is a PlatformIO env in `platformio.ini`. All of them
target the T-Deck and are compiled from the same sources; only flags differ.
`default_envs` is `tdeck-soft`.

| env | screen | frame limit | audio | notes |
|---|---|---|---|---|
| `tdeck-soft` | 320×240 | 30 | no | Default measurement build. |
| `tdeck-soft-run` | 320×240 | free-run | no | Repository's smoke-test / play build. |
| `tdeck-soft-240` | 240×180 | 30 | no | Pushes only that corner of the panel. |
| `tdeck-soft-160` | 160×120 | 30 | no | Pushes only that corner of the panel. |
| `tdeck-soft-160x2` | 160×120, doubled to 320×240 | 30 | **yes** | Cheap playable mode; reverb on. |
| `tdeck-soft-nosky` | 320×240 | 30 | no | No sky, no fog, draw distance 6000. |
| `tdeck-soft-160x2-nosky` | 160×120, doubled | 30 | **yes** | **Default benchmark build** (with BOB boot flag); 160×2 plus no sky/fog, reverb off, draw distance 6000. |
| `tdeck-soft-160x2-nosky-demo` | 160×120, doubled | free-run | **yes** | Same as `tdeck-soft-160x2-nosky` but with `-DSM64_FREE_RUN -DSM64_DEMO_TAS`: plays the embedded input feed in `src/platform/esp_demo_tas.c` through `controller_recorded_tas.c`. |
| `tdeck-soft-dump` | 320×240 | 30 | no | Dumps the whole RGB565 framebuffer at the end (image gate, ~30 s of UART; not a timing build). |
| `tdeck` | — | — | — | Board profile only; not a runnable game build. |

Two inherited flags matter when choosing a build:

- `-DSM64_FRAMES=120` (from `tdeck-soft`) makes the logging builds stop and print
  a summary after 120 frames. This is the default for every `tdeck-soft*` env.
- `-DSM64_FAKE_SAVE_FILE` pre-seeds save A, so the game boots to the title
  screen instead of the intro/file select.

Only `tdeck-soft-160x2*` defines `-DESP_AUDIO`. All other envs are silent.

### Free-running builds

`tdeck-soft-run` is the only env with `-DSM64_FREE_RUN`, which undefines the
inherited frame limit (`SM64_FRAMES=0`). There is no free-running 160×2 env, so
combine the env with an extra flag when you want that configuration:

```sh
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN" \
    pio run -e tdeck-soft-160x2-nosky -t upload --upload-port /dev/ttyACM0
```

Always add `-DSM64_FREE_RUN` when the point is to play, explore, or catch
delayed crashes (title screen, Goddard renderer, anything after frame 30).
Without it a build looks "done" after 30 frames — that is the frame limit, not
a crash or a finished port.

### Boot straight into a level

`-DSM64_BOOT_LEVEL=LEVEL_<NAME>` (from `sm64/include/level_table.h`, e.g.
`LEVEL_BOB`) skips the intro, title screen and file select. Useful for long
gameplay runs and for measurements that must be scene-stable:

```sh
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN -DSM64_BOOT_LEVEL=LEVEL_BOB" \
    pio run -e tdeck-soft-160x2-nosky -t upload --upload-port /dev/ttyACM0
```

For benchmarks, use `-DSM64_BOOT_LEVEL=LEVEL_BOB` without `-DSM64_FREE_RUN` so
the run stops after 120 frames in BOB.

### One-off flags instead of new envs

Do not add an env for a single A/B. `PLATFORMIO_BUILD_FLAGS` is appended after
the env's own flags, so it can add or undo switches:

```sh
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN -DSM64_BOOT_LEVEL=LEVEL_BOB" \
    pio run -e tdeck-soft-160x2-nosky -t upload --upload-port /dev/ttyACM0

# silent A/B of the audio build
PLATFORMIO_BUILD_FLAGS="-UESP_AUDIO" pio run -e tdeck-soft-160x2
```

Changing `PLATFORMIO_BUILD_FLAGS` forces a full rebuild (~2 minutes); an
incremental build is ~7 seconds.

### Timing and image gates

- Board numbers only. `esp-emu` is for correctness and crash repro, never for
  performance — its cycle costs are wrong by large factors.
- The 30-frame logging envs are the timing builds. `tdeck-soft-run` is not: its
  progress line perturbs the frame and it prints no summary.
- For bit-exact image comparisons use `tdeck-soft-dump` + `tools/compare_frames.py`
  (see `08-testing-and-debug.md` §5.x).
- Audio A/B switches (`-DESP_AUDIO_SAMPLE_RATE`, `-DESP_AUDIO_VOLUME_SHIFT`,
  `-DESP_AUDIO_NO_REVERB`, `-DESP_AUDIO_MAX_NOTES`, ...) are documented in
  `08-testing-and-debug.md` §5.ag.

### Build / flash commands

```sh
# build only
pio run -e tdeck-soft-160x2-nosky

# build and flash (adjust the port if needed; it is /dev/ttyACM0 here)
pio run -e tdeck-soft-160x2-nosky -t upload --upload-port /dev/ttyACM0

# serial monitor
pio device monitor -p /dev/ttyACM0 -b 115200
```

Upload speed is 1.5 Mbaud and the monitor is 115200. The display envs need the
panel connected; the board reboots itself after a successful upload.
