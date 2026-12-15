#!/bin/sh
# Host-side asset generation.
#
# The upstream Makefile generates ~1200 files of C data (.inc.c texture /
# level / actor blobs, sound tables, player animations, skyboxes) from the PNGs
# that extract_assets.py pulls out of baserom.us.z64. That step needs host tools
# (n64graphics, skyconv, assemble_sound.py) and only has to run once; the device
# build must never do it.
#
# Usage:  tools/gen_assets.sh
#
# Output: gen/  (generated from baserom.us.z64; ignored, never commit)
set -e

cd "$(dirname "$0")/.."
ROOT_DIR="$(pwd)"
cd sm64

if [ ! -f baserom.us.z64 ]; then
    echo "error: sm64/baserom.us.z64 is missing; asset extraction needs it" >&2
    exit 1
fi

# Build the host tools the generation rules call.
make -s -C tools n64graphics n64graphics_ci textconv aiff_extract_codebook \
     vadpcm_enc mio0 n64cksum skyconv extract_data_for_mio

# Extract the raw assets (PNGs, AIFFs) from the ROM. Idempotent.
python3 extract_assets.py us

# `make` with a synthetic build dir runs every generation rule and then fails
# to link a host binary we do not want. Tolerate the link failure.
GEN_DIR="$ROOT_DIR/gen"
rm -rf "$GEN_DIR"
# The sound headers embed pointers (ALSeqData), so the target must use 32-bit
# layouts even when generation runs on a 64-bit host. Pre-seed the file that
# the upstream Makefile would otherwise detect from the host compiler.
mkdir -p "$GEN_DIR"
printf '%s\n' '--endian little --bitwidth 32' > "$GEN_DIR/endian-and-bitwidth"

# The upstream Makefile rebuilds every host tool (including armips) before
# running any generation rule. Asset generation does not need armips, and the
# bundled amalgamation may not build with a newer host C++ compiler, so put a
# stub in PATH to skip that one tool.
STUB_DIR="$(mktemp -d)"
trap 'rm -rf "$STUB_DIR"' EXIT
printf '#!/bin/sh\nexit 1\n' > "$STUB_DIR/armips"
chmod +x "$STUB_DIR/armips"

set +e
PATH="$STUB_DIR:$PATH" make -k -j"$(nproc)" NOEXTRACT=1 BUILD_DIR="$GEN_DIR" \
     COMPARE=0 NON_MATCHING=1 TARGET_DOS=0 ENABLE_GFX_DUMMY=1 \
     >/tmp/sm64-gen.log 2>&1
set -e

if [ ! -d "$GEN_DIR/assets" ] || [ ! -f "$GEN_DIR/bin/bbh_skybox.c" ]; then
    echo "error: generation produced no output; see /tmp/sm64-gen.log" >&2
    exit 1
fi
if ! grep -q -- '--bitwidth 32' "$GEN_DIR/endian-and-bitwidth"; then
    echo "error: gen/endian-and-bitwidth is not 32-bit; see /tmp/sm64-gen.log" >&2
    exit 1
fi

# Keep the C sources and the 32-bit marker, drop the host objects.
find "$GEN_DIR" -name '*.o' -delete
find "$GEN_DIR" -name '*.d' -delete
find "$GEN_DIR" -name '*.a' -delete

echo "generated $(find "$GEN_DIR" -name '*.c' | wc -l) C sources in gen/"
