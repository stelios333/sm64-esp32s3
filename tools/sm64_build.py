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
import sys
from collections import defaultdict

Import("env")

project_dir = env.subst("$PROJECT_DIR")
sys.path.insert(0, os.path.join(project_dir, "tools"))

import sm64_sources  # noqa: E402

SM64_DIR = os.path.join(project_dir, "sm64")
GEN_DIR = os.path.join(project_dir, "gen")

if not os.path.isdir(GEN_DIR):
    sys.stderr.write(
        "\n*** gen/ is missing. Run tools/gen_assets.sh first (needs "
        "sm64/baserom.us.z64). ***\n\n"
    )
    env.Exit(1)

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

print("sm64: %d engine sources + %d generated sources" % (len(src_files), len(gen_files)))
