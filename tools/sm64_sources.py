"""Work out which sm64 sources to compile, mirroring the upstream Makefile.

The PC port's Makefile builds "a list of directories, globbed" (see its
``SRC_DIRS`` variable).  Rather than hand-maintain a file list that drifts from
upstream, reproduce that logic here and keep it in one place.

Two roots are involved:

  sm64/   the PC port tree (source)
  gen/    generated sources: player animations, demo inputs, skyboxes, and the
          .inc.c texture/level/actor data produced by the asset pipeline

``gen/`` is produced by ``tools/gen_assets.sh`` (a host build of the upstream
Makefile that stops after the generation rules).
"""

import glob
import os

# Directories globbed by the upstream Makefile for a non-N64 build
# (Makefile: SRC_DIRS + GODDARD_SRC_DIRS + LEVEL_C_FILES).
SOURCE_DIRS = [
    "src",
    "src/engine",
    "src/game",
    "src/audio",
    "src/menu",
    "src/buffers",
    "actors",
    "levels",
    "bin",
    "bin/us",
    "data",
    "assets",
    "sound",
    "src/pc",
    "src/pc/gfx",
    "src/pc/audio",
    "src/pc/controller",
    "src/goddard",
    "src/goddard/dynlists",
]

# Of src/pc, only these are platform-independent or wanted on the device.
PC_ALLOWLIST = {
    "src/pc/configfile.c",
    "src/pc/mixer.c",                   # host reimplementation of the RSP audio ucode
    "src/pc/gfx/gfx_pc.c",
    "src/pc/gfx/gfx_cc.c",
    "src/pc/audio/audio_null.c",
    "src/pc/controller/controller_keyboard.c",
    "src/pc/controller/controller_recorded_tas.c",
}

# Files the upstream Makefile drops for a non-N64 build
# (`C_FILES := $(filter-out src/game/main.c,$(C_FILES))`).
ENGINE_DENYLIST = {
    "src/game/main.c",  # N64 thread/OS setup; pc_main.c takes its place
    # Replaced by src/platform/esp_memory.c, which puts the same arrays in
    # PSRAM. The originals are plain globals and land in the 342 KB internal
    # DRAM, which overflows by several MB.
    "src/buffers/buffers.c",
    "src/buffers/zbuffer.c",
    "src/buffers/framebuffers.c",
    "src/buffers/gfx_output_buffer.c",
    # Replaced by src/platform/esp_sound_data.c, which declares the same
    # arrays const so they live in flash instead of DRAM.
    "sound/sound_data.c",
    # Replaced by src/platform/esp_boot_level.c so a compile-time flag can
    # start the game directly in a level instead of the intro and file select.
    # With the flag off the replacement is the upstream script unchanged.
    "levels/entry.c",
}

# Replaced by src/platform/.
PC_DENYLIST = {
    "src/pc/pc_main.c",  # our platform layer provides the equivalents
    # Provides libultra OS shims (cache ops, DMA, mesg queues) *and* the EEPROM
    # calls via fopen(). The EEPROM half is replaced by esp_ultra_shims.c +
    # esp_save.c, so this whole file is superseded.
    "src/pc/ultra_reimplementation.c",
    "src/pc/dlmalloc.c",  # USE_SYSTEM_MALLOC -> the device allocator
    "src/pc/controller/controller_entry_point.c",  # reads sticks from SDL/WUP
}

# libultra pieces reimplemented on the host by the port.
ULTRA_SOURCES = [
    "lib/src/alBnkfNew.c",
    "lib/src/guLookAtRef.c",
    "lib/src/guMtxF2L.c",
    "lib/src/guNormalize.c",
    "lib/src/guOrthoF.c",
    "lib/src/guPerspectiveF.c",
    "lib/src/guRotateF.c",
    "lib/src/guScaleF.c",
    "lib/src/guTranslateF.c",
]

# Generated sources that are compile units rather than #include fragments.
GEN_SOURCES = [
    "assets/mario_anim_data.c",
    "assets/demo_data.c",
]


def _norm(path):
    return path.replace(os.sep, "/")


def collect(root, gen_root, softrast=False):
    """Return (sm64-relative sources, gen-relative sources).

    ``softrast`` swaps the engine's gfx_pc.c for the DOS port's copy in
    src/softrast/, which is the one the software rasteriser was written
    against. That copy is compiled by PlatformIO's normal src/ walk and is
    guarded by ENABLE_SOFTRAST, so both files would define the same symbols.
    """
    src, gen = [], []

    for d in SOURCE_DIRS:
        for path in sorted(glob.glob(os.path.join(root, d, "*.c"))):
            rel = os.path.relpath(path, root)
            if rel.endswith(".inc.c"):
                continue  # #include fragment, not a compile unit
            if rel in ENGINE_DENYLIST:
                continue
            if d.startswith("src/pc"):
                if rel not in PC_ALLOWLIST or rel in PC_DENYLIST:
                    continue
            if softrast and rel == "src/pc/gfx/gfx_pc.c":
                continue
            src.append(_norm(rel))

    # levels/<level>/{leveldata,script,geo}.c
    for pattern in ("leveldata.c", "script.c", "geo.c"):
        for path in sorted(glob.glob(os.path.join(root, "levels", "*", pattern))):
            src.append(_norm(os.path.relpath(path, root)))

    src.extend(ULTRA_SOURCES)
    src = sorted(set(src))

    for rel in GEN_SOURCES:
        gen.append(rel)
    for path in sorted(glob.glob(os.path.join(gen_root, "bin", "*_skybox.c"))):
        gen.append(_norm(os.path.relpath(path, gen_root)))

    return src, sorted(set(gen))


def include_dirs(root, gen_root):
    # Mirrors the upstream Makefile's INCLUDE_DIRS plus the generated headers.
    return [
        os.path.join(root, "include"),
        os.path.join(root, "src"),
        root,
        gen_root,
        os.path.join(gen_root, "include"),
    ]


if __name__ == "__main__":
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    s, g = collect(os.path.join(here, "sm64"), os.path.join(here, "gen"))
    print("%d sm64 sources, %d generated" % (len(s), len(g)))
    for name in s + g:
        print(name)
