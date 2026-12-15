"""PlatformIO pre-script: add the sm64 sources to the build.

PlatformIO's normal build walks ``src/``. The ~280 game translation units live
in ``sm64/`` and ``gen/`` instead, so they are attached here with
``BuildSources``. The file list comes from ``tools/sm64_sources.py``, which
mirrors the upstream Makefile's directory globs - one place to keep correct.

Sources are grouped per directory because ``BuildSources`` takes a filter, not
a list; each group gets its own variant directory so objects with the same
relative name (``sm64/src/game/memory.c`` vs ``sm64/lib/src/memory.c``) do not
collide.
"""

import os
import subprocess
import sys
from collections import defaultdict

Import("env")

project_dir = env.subst("$PROJECT_DIR")
sys.path.insert(0, os.path.join(project_dir, "tools"))

import sm64_sources  # noqa: E402

SM64_DIR = os.path.join(project_dir, "sm64")
GEN_DIR = os.path.join(project_dir, "gen")

if not os.path.isfile(os.path.join(GEN_DIR, "assets", "mario_anim_data.c")):
    baserom = os.path.join(SM64_DIR, "baserom.us.z64")
    if not os.path.isfile(baserom):
        sys.stderr.write(
            "\n*** gen/ is missing and sm64/baserom.us.z64 was not found. "
            "Put the US game ROM at sm64/baserom.us.z64 so the build can "
            "extract assets (tools/gen_assets.sh). ***\n\n"
        )
        env.Exit(1)
    print("gen/ is missing; generating assets from sm64/baserom.us.z64...")
    subprocess.check_call(
        ["sh", os.path.join(project_dir, "tools", "gen_assets.sh")],
        cwd=project_dir,
    )

src_files, gen_files = sm64_sources.collect(
    SM64_DIR, GEN_DIR, softrast=env.GetProjectOption("custom_softrast", "0") == "1"
)

inc = sm64_sources.include_dirs(SM64_DIR, GEN_DIR)
env.Append(CPPPATH=[os.path.relpath(p, project_dir) for p in inc])
# The port's sources include each other as "game/memory.h" etc., which only
# resolves if the two trees are on the include path themselves.
env.Append(CPPPATH=[SM64_DIR, GEN_DIR])

# Nothing here is C++.
env.Replace(CCFLAGS=[f for f in env["CCFLAGS"] if "-std=gnu++" not in f])
env.Append(CCFLAGS=["-fno-common"])


def add(root, rel_files, variant_root):
    groups = defaultdict(list)
    for rel in rel_files:
        groups[os.path.dirname(rel)].append(os.path.basename(rel))
    for reldir, names in sorted(groups.items()):
        # Exclude everything first, then re-include just the files the upstream
        # Makefile would have picked from this directory.
        only = "-<*> " + " ".join("+<%s>" % n for n in names)
        env.BuildSources(
            os.path.join("$BUILD_DIR", variant_root, reldir) if reldir else os.path.join("$BUILD_DIR", variant_root),
            os.path.join(root, reldir) if reldir else root,
            src_filter=[only],
        )


add(SM64_DIR, src_files, "sm64")
add(GEN_DIR, gen_files, "gen")

# The sound headers embed pointers (ALSeqData), so the host's word size leaks
# into the generated data. The device is 32-bit; 64-bit data crashes the audio
# loader in patch_audio_bank() with a garbage offset. Catch it here rather than
# after a flash cycle.
_endian_file = os.path.join(GEN_DIR, "endian-and-bitwidth")
if os.path.isfile(_endian_file):
    with open(_endian_file) as _f:
        _endian = _f.read()
    if "--bitwidth 64" in _endian:
        sys.stderr.write(
            "\n*** gen/sound was generated for a 64-bit host. The device is "
            "32-bit; regenerate the sound blobs with --bitwidth 32 "
            "(08-testing-and-debug.md 5.ag). ***\n\n"
        )
        env.Exit(1)

# esp_sound_rom.c pulls the generated sound binaries in with .incbin, which
# SCons's dependency scanner cannot see. Delete a stale object here so the
# normal build recompiles it. (This bit us once: the flash copy stayed at the
# old 64-bit layout while the C arrays were 32-bit. env.Depends() on the object
# path did not attach, verified by touching a bin and watching it not rebuild.)
_build_dir = env.subst("$BUILD_DIR")
if not os.path.isabs(_build_dir):
    _build_dir = os.path.join(project_dir, _build_dir)
_sound_rom_obj = os.path.join(_build_dir, "src", "platform", "esp_sound_rom.c.o")
_sound_bins = [os.path.join(GEN_DIR, "sound", name)
               for name in ("sound_data.ctl", "sound_data.tbl", "sequences.bin", "bank_sets")]
if os.path.isfile(_sound_rom_obj) and any(
        os.path.getmtime(b) > os.path.getmtime(_sound_rom_obj) for b in _sound_bins):
    os.remove(_sound_rom_obj)

print("sm64: %d engine sources + %d generated sources" % (len(src_files), len(gen_files)))
