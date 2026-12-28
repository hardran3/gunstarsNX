#!/usr/bin/env bash
# Build GunstarsNX for Nintendo Switch with the existing devkitPro podman image.
#
#   tools/build_switch.sh
#
# Output: build/switch/gunstars.nro and build/gunstarsNX-switch.zip.
# Set SWITCH_IMAGE to use another devkitPro image.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/build/switch"
ZIP="$ROOT/build/gunstarsNX-switch.zip"

if [ "${1:-}" != "--inside" ]; then
    IMAGE=${SWITCH_IMAGE:-docker.io/devkitpro/devkita64:latest}
    command -v podman >/dev/null || { echo "podman is required" >&2; exit 1; }
    podman image exists "$IMAGE" || { echo "missing image: $IMAGE" >&2; exit 1; }
    # The repo .git sits above $ROOT, so podman cannot see it. Read the build id here.
    BUILD_ID=$(git -C "$ROOT" rev-parse HEAD 2>/dev/null | cut -c1-12 || true)
    if [ -n "$BUILD_ID" ] && ! git -C "$ROOT" diff --quiet HEAD 2>/dev/null; then BUILD_ID="$BUILD_ID-dirty"; fi
    echo "== building with $IMAGE =="
    podman run --rm --userns=keep-id \
        -e HOME=/tmp \
        -e GUNSTAR_BUILD_ID="${BUILD_ID:-unknown}" \
        -v "$ROOT:/work/gunstars:Z" -w /work/gunstars \
        "$IMAGE" bash /work/gunstars/tools/build_switch.sh --inside
    if command -v zip >/dev/null 2>&1; then
        rm -f "$ZIP"
        ( cd "$OUT/pkg" && zip -qr "$ZIP" switch )
        echo "zip: $ZIP"
    else
        echo "zip not found; copy $OUT/pkg/switch/gunstarsNX to the SD card"
    fi
    exit 0
fi

source /opt/devkitpro/devkita64.sh
source /opt/devkitpro/switchvars.sh
cd "$ROOT"

PACKAGE="$OUT/pkg/switch/gunstarsNX"
OBJ="$OUT/obj"
rm -rf "$OBJ" "$OUT/pkg" "$OUT/gunstars.elf" "$OUT/gunstars.stripped.elf" "$OUT/gunstars.nro" "$OUT/gunstars.nacp"
mkdir -p "$OBJ/core" "$OBJ/game" "$OBJ/native" "$OBJ/sdl2" "$PACKAGE"

echo "== generated files =="
python3 tools/gen_ports.py
c=${GUNSTAR_BUILD_ID:-}
if [ -z "$c" ]; then
    c=$(git rev-parse HEAD 2>/dev/null | cut -c1-12 || true)
    if [ -n "$c" ] && ! git diff --quiet HEAD 2>/dev/null; then c="$c-dirty"; fi
fi
printf '#define GUNSTAR_BUILD "%s"\n' "${c:-unknown}" > build/build_id.h
echo "build id: ${c:-unknown}"

CCX="aarch64-none-elf-gcc -D__SWITCH__ $ARCH -ftls-model=local-exec -fsigned-char"
CXX="aarch64-none-elf-g++ -D__SWITCH__ $ARCH -ftls-model=local-exec -fsigned-char"
CINC="-Iext/pulseman/include -Iext/pulseman/src -isystem $DEVKITPRO/libnx/include"
CWARN="-Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Werror"

echo "== pulseman core =="
mapfile -t SRCS < <(find ext/pulseman/src/vdp ext/pulseman/src/psg ext/pulseman/src/fm ext/pulseman/src/mix \
    ext/pulseman/src/pad ext/pulseman/src/sram ext/pulseman/src/mdrt ext/pulseman/src/platform ext/pulseman/src/net \
    -name '*.c' ! -path '*/sdl2/*' | sort)
SRCS+=(ext/pulseman/third_party/nuked-opn2/ym3438.c)
for f in "${SRCS[@]}"; do
    o="$OBJ/core/$(echo "$f" | tr '/' '_').o"
    opt=-O2
    [ "$f" = ext/pulseman/src/platform/upscale.c ] && opt="-O3 -ffp-contract=off"
    $CCX -std=c11 $opt -DNDEBUG -DMDRT_HAVE_NUKED -DMDRT_HAVE_YMFM $CWARN $CINC -c "$f" -o "$o"
done
CXXSRCS=(ext/pulseman/src/fm/ymfm.cpp ext/pulseman/third_party/ymfm/src/ymfm_opn.cpp \
    ext/pulseman/third_party/ymfm/src/ymfm_adpcm.cpp ext/pulseman/third_party/ymfm/src/ymfm_ssg.cpp native/switch_saltynx.cpp)
for f in "${CXXSRCS[@]}"; do
    o="$OBJ/core/$(echo "$f" | tr '/' '_').o"
    $CXX -std=c++14 -O2 -DNDEBUG -DMDRT_HAVE_NUKED -DMDRT_HAVE_YMFM -Wall -Wextra -Wno-unused-parameter \
        -Iext/pulseman/include -Iext/pulseman/third_party/ymfm/src -isystem "$DEVKITPRO/libnx/include" -c "$f" -o "$o"
done

echo "== SDL2 platform =="
$CCX -std=c11 -O2 -DNDEBUG $CWARN $CINC -Inative \
    -I"$PORTLIBS_PREFIX/include" -I"$PORTLIBS_PREFIX/include/SDL2" \
    -c ext/pulseman/src/platform/sdl2/sdl2.c -o "$OBJ/sdl2/sdl2.o"

echo "== gunstars game =="
for f in src/*.c; do
    o="$OBJ/game/$(basename "$f").o"
    $CCX -std=c11 -O2 -DNDEBUG $CWARN -Isrc -Ibuild -Inative -Iext/pulseman/include -c "$f" -o "$o"
done

echo "== native =="
for f in native/*.c; do
    o="$OBJ/native/$(basename "$f").o"
    $CCX -std=c11 -O2 -DNDEBUG $CWARN -Isrc -Ibuild -Inative -Iext/pulseman/include \
        -I"$PORTLIBS_PREFIX/include" -I"$PORTLIBS_PREFIX/include/SDL2" -isystem "$DEVKITPRO/libnx/include" -c "$f" -o "$o"
done

echo "== link and package =="
aarch64-none-elf-ar rcs "$OUT/libmdrt.a" "$OBJ/core"/*.o
aarch64-none-elf-ar rcs "$OUT/libmdrt_sdl2.a" "$OBJ/sdl2/sdl2.o"
aarch64-none-elf-gcc -specs="$DEVKITPRO/libnx/switch.specs" $ARCH -ftls-model=local-exec \
    -L"$PORTLIBS_PREFIX/lib" -L"$DEVKITPRO/libnx/lib" \
    -Wl,--wrap=svcSetThreadCoreMask \
    -o "$OUT/gunstars.elf" "$OBJ/game"/*.o "$OBJ/native"/*.o "$OUT/libmdrt_sdl2.a" "$OUT/libmdrt.a" \
    -lSDL2 -lEGL -lGLESv2 -lglapi -ldrm_nouveau -lstdc++ -lm -lnx -lpthread
aarch64-none-elf-strip -s -o "$OUT/gunstars.stripped.elf" "$OUT/gunstars.elf"
nacptool --create "GunstarsNX" "GunstarsNX" "0.2.2" "$OUT/gunstars.nacp"
elf2nro "$OUT/gunstars.stripped.elf" "$OUT/gunstars.nro" \
    --nacp="$OUT/gunstars.nacp" --icon="$ROOT/icon.jpg"

cp "$OUT/gunstars.nro" "$PACKAGE/gunstars.nro"
cp tools/switch_README.txt "$PACKAGE/README.txt"
cp LICENSE "$PACKAGE/LICENSE.gunstars"
cp ext/pulseman/LICENSE "$PACKAGE/LICENSE.pulseman"
cp ext/pulseman/third_party/ymfm/LICENSE "$PACKAGE/LICENSE.ymfm"
cp ext/pulseman/third_party/nuked-opn2/LICENSE "$PACKAGE/LICENSE.nuked-opn2"

echo "== output =="
ls -lh "$OUT/gunstars.elf" "$OUT/gunstars.nro" "$PACKAGE/gunstars.nro"
