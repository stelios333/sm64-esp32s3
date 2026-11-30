"""PlatformIO post-script: memory placement for the ESP32-S3 port.

Two jobs, both about 342 KB of internal DRAM versus the N64's 4 MB of RDRAM.

1. Attach sm64_psram.ld, which places `.psram_bss` in the 8 MB of octal PSRAM.
   It must come *after* the framework's memory.ld/sections.ld on the command
   line, because it uses the `extern_ram_seg` region those define.

2. Move a set of read-only tables that upstream declares non-const out of
   `.data` and into flash, by renaming their sections in the object files just
   before the link.

Why (2) needs a script rather than a linker script: IDF's sections.ld matches
`*(.data .data.*)` into `.dram0.data` *before* any fragment we append could get
a look in, so a later SECTIONS block never sees those input sections - verified
by experiment, not assumed. Renaming them at the object level sidesteps the
ordering question entirely: they become orphans with a `.flash.rodata.` prefix,
which the linker then places in the flash rodata segment (the same mechanism
that already puts src/platform/esp_sound_data.c there).

Nothing is edited in the decomp tree, so rebasing on upstream stays clean. The
list is explicit and must be reviewed if upstream adds data to these files.
"""

import os
import re
import subprocess

Import("env")

project_dir = env.subst("$PROJECT_DIR")
build_dir = env.subst("$BUILD_DIR")

# --- 1. PSRAM .bss fragment -------------------------------------------------

fragment = os.path.join(project_dir, "sm64_psram.ld")
if not os.path.isfile(fragment):
    env.Exit("sm64_psram.ld is missing")
env.Append(LINKFLAGS=["-T", fragment])

# --- 2. Read-only tables -> flash ------------------------------------------

_pkgs = (env.subst("$PIOPACKAGES_DIR") or env.subst("$PROJECT_PACKAGES_DIR")
         or os.path.expanduser("~/.platformio/packages"))
_BIN = os.path.join(_pkgs, "toolchain-xtensa-esp-elf", "bin")
# PlatformIO's toolchain ships both the generic and the -s3-prefixed names.
def _tool(name):
    for prefix in ("xtensa-esp32s3-elf-", "xtensa-esp32-elf-"):
        path = os.path.join(_BIN, prefix + name)
        if os.path.isfile(path):
            return path
    return os.path.join(_BIN, "xtensa-esp32-elf-" + name)

OBJCOPY = _tool("objcopy")
READELF = _tool("readelf")

# Object files (basenames) whose .data is entirely initialised, never-written
# read-only data. Verified: no assignment to any element of these arrays
# anywhere in the tree, and no non-const pointer to them is written through.
#
# Sizes (bytes of .data) at the time of writing, to show why each is listed:
READONLY_OBJECTS = {
    "anim_group_1.o": 61488,       # Carlo-face animation frames
    "anim_group_2.o": 70320,       # Carlo-face animation frames
    "dynlist_mario_master.o": 24624,  # face command lists
    "dynlist_mario_face.o": 10736,    # face command lists
    "renderer.o": 49788,           # Goddard's built-in textures / display lists
    "math_util.o": 22530,          # gSineTable + gArctanTable
    "demo_data.o": 6912,           # recorded demo inputs, read to replay demos
}

FLASH_PREFIX = ".rodata.sm64_data"

# `renderer.o` is mostly immutable tables but also holds three plain flags, and
# `-fdata-sections` puts every variable in its own section, so the object can be
# moved wholesale as long as these three are left in DRAM. They are the only
# writable initialised data in the seven objects above; moving them to flash
# makes the first store fault.
#
# This is not hypothetical: it shipped. `sMtxParamType` is written by the Goddard
# matrix helpers, so the first frame that draws the Mario head in the intro
# raised
#
#     Guru Meditation Error: Core 1 panic'ed (Cache error).
#     Dbus write to cache rejected, error address: 0x3c799970
#
# which is `sMtxParamType` itself, in the flash-rodata mapping. Goddard only runs
# in the intro/title screen, so the port boots, runs the attract-mode level and
# then reboot-loops right as the title screen appears. If a future upstream bump
# moves more mutable data into these files, the symptom will look the same:
# boot, a few seconds of gameplay, then a cache write fault in the log.
WRITABLE_EXCEPTIONS = {
    "sMtxParamType",      # renderer.c: set by the gd matrix helpers
    "sTimeScaleFactor",   # renderer.c: set by the debug/gadget parameter path
    "sGdPerspTimer",      # renderer.c: incremented every Goddard perspective frame
}


def _sections(path):
    out = subprocess.run([READELF, "-SW", path], capture_output=True, text=True)
    if out.returncode != 0:
        return []
    names = []
    for line in out.stdout.splitlines():
        m = re.match(r"\s*\[\s*\d+\]\s+(\.\S+)\s+", line)
        if m:
            names.append(m.group(1))
    return names


def move_readonly_data(target, source, **kwargs):
    """Rename .data/.data.* in the listed objects to a flash-rodata orphan."""
    wanted = set(READONLY_OBJECTS)
    count = 0
    kept = 0
    for root, _dirs, files in os.walk(build_dir):
        for name in sorted(files):
            if name not in wanted:
                continue
            path = os.path.join(root, name)
            for sec in _sections(path):
                # Only initialised data; leave .bss (uninitialised) alone.
                if sec == ".data":
                    sym = ""                       # whole-object .data
                elif sec.startswith(".data."):
                    sym = sec[len(".data."):]
                elif sec.startswith(".rodata.sm64_data."):
                    sym = sec[len(".rodata.sm64_data."):]
                elif sec.startswith(".flash.rodata.sm64_data."):
                    # Left over from an older version of this script.
                    sym = sec[len(".flash.rodata.sm64_data."):]
                else:
                    continue

                # `-fdata-sections` names each section after its variable, so
                # the writable handful can be recognised one by one.
                if sym in WRITABLE_EXCEPTIONS:
                    if sec != ".data." + sym:
                        # A previous run moved it into flash (objcopy rewrites
                        # objects in place, so they are not rebuilt and the old
                        # name sticks). Put it back in DRAM.
                        subprocess.run(
                            [OBJCOPY, "--rename-section",
                             "%s=.data.%s" % (sec, sym), path],
                            check=True,
                        )
                    kept += 1
                    continue

                subprocess.run(
                    [OBJCOPY, "--rename-section",
                     "%s=%s%s" % (sec, FLASH_PREFIX, ("." + sym) if sym else ""), path],
                    check=True,
                )
                count += 1
    if count or kept:
        print("sm64: moved %d read-only data sections to flash, kept %d writable in DRAM"
              % (count, kept))


# The pre-action on the ELF runs after every object is built and before the
# link, which is exactly the window objcopy needs.
env.AddPreAction("$BUILD_DIR/${PROGNAME}.elf", move_readonly_data)
