#!/usr/bin/env bash
# Runs inside the build container (started by tools/build/build.sh).
# The repository is mounted at /src, the player's game files (read-only) at /gamefiles/<id>, <id>
# being the games to build in $RELIBERTY_GAMES (folders of recomp/config, e.g. "gta4-us eflc-us").
#
#   container-build.sh <preset> [--bundle]
#     linux-x64-dev | linux-x64-prod | linux-arm64-dev | linux-arm64-prod
#     windows-x64-dev | windows-x64-prod
#     --bundle: the engine bundle for reliberty-builder, without game files (stages 1a and 1b
#               are skipped; tools/build/make_bundle.py packs build/<preset>-bundle/bundle)
#
# Everything derived from a game goes to build/generated/<id>/ and is never committed:
#   rpf.key        RPF archive key, read from default.xex
#   ppc/           C++ recompiled from default.xex (XenonRecomp)
#   shaders/       shader containers from common.rpf and default.xex
#   shader_cache.cpp  those shaders recompiled to SPIR-V (XenosRecomp)
set -euo pipefail

PRESET="${1:?usage: container-build.sh <preset> [--bundle]}"
BUNDLE=0
[ "${2:-}" = --bundle ] && BUNDLE=1
SRC=/src
BUILD="$SRC/build"
read -ra GAMES <<< "${RELIBERTY_GAMES:?the games to build}"
GENERATED="$BUILD/generated"
HOST_BUILD="$BUILD/host-tools"
HOST_BIN="$BUILD/host-bin"
JOBS="${JOBS:-8}"
DXC_DIR="$SRC/tools/XenosRecomp/thirdparty/dxc-bin"
# The machine the container runs on: x86_64, or aarch64 (the CI runner), which builds the x64 and
# Windows bundles only (dxc, which the game's shaders need, is x86_64-only; see docs/building.md).
HOST_ARCH="$(uname -m)"

OS="${PRESET%%-*}"
REST="${PRESET#*-}"
ARCH="${REST%%-*}"
VARIANT="${REST#*-}"
case "$VARIANT" in
    dev)  BUILD_TYPE=RelWithDebInfo; LTO=OFF; DEBUG_TOOLS=ON ;;
    prod) BUILD_TYPE=Release;        LTO=ON;  DEBUG_TOOLS=OFF ;;
    *) echo "Unknown preset $PRESET" >&2; exit 1 ;;
esac
case "$OS-$ARCH" in
    linux-x64)
        TARGET_ARCH_FLAGS="" # CMakeLists.txt adds -march=sandybridge
        TARGET_TRIPLET=x64-linux
        VCPKG_ARCH=x64
        TOOLCHAIN_FILE="$SRC/toolchains/linux-clang.cmake"
        TARGET_PKG_CONFIG=/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/share/pkgconfig ;;
    linux-arm64)
        TARGET_ARCH_FLAGS="-march=armv8.2-a+crc+fp16+dotprod"
        TARGET_TRIPLET=arm64-linux-clang
        VCPKG_ARCH=arm64
        TOOLCHAIN_FILE="$SRC/toolchains/linux-clang.cmake"
        TARGET_PKG_CONFIG="${PKG_CONFIG_LIBDIR:-}" ;;
    windows-x64)
        TARGET_ARCH_FLAGS=""
        TARGET_TRIPLET=x64-mingw-static
        VCPKG_ARCH=x64
        TOOLCHAIN_FILE="$SRC/toolchains/windows-mingw.cmake"
        TARGET_PKG_CONFIG="" ;;
    *) echo "Unknown preset $PRESET" >&2; exit 1 ;;
esac
TARGET_BUILD="$BUILD/$PRESET"
HOST_LINK_FLAGS=""
if [ "$BUNDLE" = 1 ]; then
    # The bundle ships the image's clang (llvm-mingw, /opt/llvm-mingw). Its host tools run on the
    # player's machine: libstdc++ and libgcc are linked in, in build directories of their own.
    TARGET_BUILD="$BUILD/$PRESET-bundle"
    HOST_BUILD="$BUILD/host-tools-bundle"
    HOST_BIN="$BUILD/host-bin-bundle"
    HOST_LINK_FLAGS="-static-libstdc++ -static-libgcc"
fi

# CMake keeps the compiler it found in the build directory: one configured with another compiler
# (clang 18 before #80) is configured again from scratch.
reset_if_other_compiler() {
    local found
    found="$(grep -ho 'CMAKE_CXX_COMPILER_VERSION "[^"]*"' "$1"/CMakeFiles/*/CMakeCXXCompiler.cmake 2>/dev/null | head -1 || true)"
    if [ -n "$found" ] && [ "$found" != "CMAKE_CXX_COMPILER_VERSION \"$(clang++ -dumpversion)\"" ]; then
        echo "$1: configured with another compiler ($found), configuring again"
        rm -rf "$1/CMakeCache.txt" "$1/CMakeFiles"
    fi
}

log() { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
newer() { [ ! -e "$1" ] || [ -n "$(find "${@:2}" -newer "$1" -print -quit 2>/dev/null)" ]; }

git config --global --add safe.directory '*'

if [ "$HOST_ARCH" != x86_64 ] && { [ "$BUNDLE" = 0 ] || [ "$OS-$ARCH" = linux-arm64 ]; }; then
    echo "ERROR: on a $HOST_ARCH machine only the linux-x64 and windows-x64 bundles build (--bundle)." >&2
    exit 1
fi

if [ "$BUNDLE" = 0 ]; then
    for id in "${GAMES[@]}"; do
        if [ ! -f "/gamefiles/$id/default.xex" ] || [ ! -f "/gamefiles/$id/common.rpf" ]; then
            echo "ERROR: default.xex and common.rpf are needed in the game files of $id (see gamefiles/README.md)." >&2
            exit 1
        fi
    done
fi

# ---------------------------------------------------------------------------
# Our changes to submodules, kept as patches (applied once; see tools/patches/apply.sh).
# ---------------------------------------------------------------------------
"$SRC/tools/patches/apply.sh" "$SRC"

# ---------------------------------------------------------------------------
# Stage 1: native code-generation tools.
# ---------------------------------------------------------------------------
log "Stage 1: host tools (XenonRecomp, XenosRecomp, xex_tool, file_to_c)"
# A bundle also gets the builder's window (SDL3; issue #92): built here for a Linux bundle, and
# svg_to_ico makes the icon of the Windows one.
# The bundle's tools run on the player's machine: cross-compiled below for Windows, and for Linux
# x64 on an aarch64 machine, which then builds natively only what the build itself runs (XenosRecomp
# links dxc, x86_64-only).
SHIP=""
if [ "$BUNDLE" = 1 ] && [ "$OS" = windows ]; then
    SHIP=windows
elif [ "$BUNDLE" = 1 ] && [ "$HOST_ARCH" != x86_64 ]; then
    SHIP=linux-x64
fi
HOST_TARGETS=(XenonRecomp XenosRecomp xex_tool file_to_c reliberty-builder-cli)
[ "$HOST_ARCH" != x86_64 ] && HOST_TARGETS=(file_to_c)
HOST_GUI=OFF
if [ "$BUNDLE" = 1 ]; then
    HOST_TARGETS+=(svg_to_ico)
    [ "$OS" = linux ] && [ -z "$SHIP" ] && HOST_GUI=ON && HOST_TARGETS+=(reliberty-builder)
fi
reset_if_other_compiler "$HOST_BUILD"
env -u PKG_CONFIG_LIBDIR cmake -S "$SRC/tools/hosttools" -B "$HOST_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_EXE_LINKER_FLAGS="$HOST_LINK_FLAGS" -DRELIBERTY_BUILDER_GUI="$HOST_GUI" > /dev/null
env -u PKG_CONFIG_LIBDIR cmake --build "$HOST_BUILD" --target "${HOST_TARGETS[@]}" -j "$JOBS"
mkdir -p "$HOST_BIN" "$GENERATED"
# -u: a tool that has not changed keeps its time, or all game code would be generated and compiled again.
cp -u "$HOST_BUILD/file_to_c/file_to_c" "$HOST_BIN/"
if [ "$HOST_ARCH" = x86_64 ]; then
    cp -u "$HOST_BUILD/XenonRecomp/XenonRecomp/XenonRecomp" "$HOST_BUILD/XenosRecomp/XenosRecomp/XenosRecomp" \
        "$HOST_BUILD/xex_tool" "$HOST_BUILD/builder/reliberty-builder-cli" "$HOST_BIN/"
fi
if [ "$BUNDLE" = 1 ]; then
    cp -u "$HOST_BUILD/builder/svg_to_ico" "$HOST_BIN/"
    [ "$HOST_GUI" = ON ] && cp -u "$HOST_BUILD/builder/reliberty-builder" "$HOST_BIN/"
fi

BUNDLE_BIN="$HOST_BIN"
if [ -n "$SHIP" ]; then
    log "Stage 1: $SHIP tools for the bundle"
    SHIP_BUILD="$BUILD/host-tools-$SHIP"
    BUNDLE_BIN="$BUILD/host-bin-$SHIP"
    reset_if_other_compiler "$SHIP_BUILD"
    mkdir -p "$SHIP_BUILD" "$BUNDLE_BIN"
    if [ "$SHIP" = windows ]; then
        # Issue #90.
        ship_cmake() { env -u PKG_CONFIG_LIBDIR cmake "$@"; }
        "$HOST_BIN/svg_to_ico" "$SRC/docs/logo/reliberty-icon.svg" "$SHIP_BUILD/reliberty-builder.ico"
        ship_cmake -S "$SRC/tools/hosttools" -B "$SHIP_BUILD" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$SRC/toolchains/windows-mingw.cmake" \
            -DXENOS_RECOMP_DXIL=OFF -DRELIBERTY_BUILDER_GUI=ON \
            -DRELIBERTY_BUILDER_ICON="$SHIP_BUILD/reliberty-builder.ico" > /dev/null
        SHIP_EXE=.exe
    else
        # The x64 tools on an aarch64 machine: the amd64 libraries of the x64 image, libstdc++ and
        # libgcc linked in as in the native case.
        ship_cmake() { PKG_CONFIG_LIBDIR=/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/share/pkgconfig cmake "$@"; }
        ship_cmake -S "$SRC/tools/hosttools" -B "$SHIP_BUILD" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$SRC/toolchains/linux-clang.cmake" \
            -DVCPKG_TARGET_ARCHITECTURE=x64 -DCMAKE_EXE_LINKER_FLAGS="$HOST_LINK_FLAGS" \
            -DRELIBERTY_BUILDER_GUI=ON > /dev/null
        SHIP_EXE=""
    fi
    ship_cmake --build "$SHIP_BUILD" \
        --target XenonRecomp XenosRecomp xex_tool reliberty-builder-cli reliberty-builder -j "$JOBS"
    cp -u "$SHIP_BUILD/XenonRecomp/XenonRecomp/XenonRecomp$SHIP_EXE" "$SHIP_BUILD/XenosRecomp/XenosRecomp/XenosRecomp$SHIP_EXE" \
        "$SHIP_BUILD/xex_tool$SHIP_EXE" "$SHIP_BUILD/builder/reliberty-builder-cli$SHIP_EXE" \
        "$SHIP_BUILD/builder/reliberty-builder$SHIP_EXE" "$BUNDLE_BIN/"
fi

# Stages 1a and 1b read the game files; the engine bundle is built without them.
if [ "$BUNDLE" = 0 ]; then
for id in "${GAMES[@]}"; do
GAMEFILES="/gamefiles/$id"
GEN="$GENERATED/$id"
CFG="$SRC/recomp/config/$id"
mkdir -p "$GEN"

# ---------------------------------------------------------------------------
# Stage 1a: RPF key and C++ from default.xex.
# ---------------------------------------------------------------------------
if newer "$GEN/rpf.key" "$GAMEFILES/default.xex"; then
    "$HOST_BIN/xex_tool" aes-key "$GAMEFILES/default.xex" "$GEN/rpf.key"
fi

STAMP="$GEN/ppc.stamp"
if newer "$STAMP" "$GAMEFILES/default.xex" "$CFG/recomp.toml" "$CFG/switch_tables.toml" "$HOST_BIN/XenonRecomp" "$SRC/tools/XenonRecomp/XenonUtils/ppc_context.h"; then
    log "Stage 1a: recompiling the default.xex of $id to C++ (XenonRecomp)"
    rm -f "$STAMP"
    rm -rf "$GEN/ppc" && mkdir -p "$GEN/ppc"
    # The checked-in config, reading the game files and writing to build/. XenonRecomp appends
    # these paths to the config's directory as strings, so they must be relative to it.
    rel() { realpath --relative-to="$GEN" "$1"; }
    sed -e "s|^file_path = .*|file_path = \"$(rel "$GAMEFILES/default.xex")\"|" \
        -e "s|^out_directory_path = .*|out_directory_path = \"ppc\"|" \
        -e "s|^switch_table_file_path = .*|switch_table_file_path = \"$(rel "$CFG/switch_tables.toml")\"|" \
        "$CFG/recomp.toml" > "$GEN/recomp.toml"
    "$HOST_BIN/XenonRecomp" "$GEN/recomp.toml" "$SRC/tools/XenonRecomp/XenonUtils/ppc_context.h" \
        | { grep -v '^Recompiling functions' || true; }
    touch "$STAMP"
else
    log "Stage 1a: recompiled C++ of $id is up to date"
fi
echo "$(ls "$GEN/ppc"/ppc_recomp.*.cpp | wc -l) ppc_recomp chunk(s)"

# ---------------------------------------------------------------------------
# Stage 1b: the game's shaders -> shader_cache.cpp (XenosRecomp, HLSL -> SPIR-V via dxc).
# ---------------------------------------------------------------------------
SHADERS="$GEN/shaders"
if newer "$SHADERS/.stamp" "$GAMEFILES/common.rpf" "$GAMEFILES/default.xex" "$HOST_BIN/xex_tool"; then
    rm -rf "$SHADERS"
    "$HOST_BIN/xex_tool" rpf-shaders "$GAMEFILES/default.xex" "$GAMEFILES/common.rpf" "$SHADERS"
    "$HOST_BIN/xex_tool" shaders "$GAMEFILES/default.xex" "$SHADERS/xex"
    # Effects that are loose files (EFLC).
    LOOSE="$(sed -n 's/^loose_shaders = "\(.*\)"$/\1/p' "$CFG/game.toml")"
    [ -z "$LOOSE" ] || "$HOST_BIN/xex_tool" dir-shaders "$GAMEFILES/$LOOSE" "$SHADERS/loose"
    touch "$SHADERS/.stamp"
fi
SHADER_STAMP="$GEN/shader_cache.stamp"
if newer "$SHADER_STAMP" "$SHADERS/.stamp" "$HOST_BIN/XenosRecomp" "$SRC/tools/XenosRecomp/XenosRecomp/shader_common.h"; then
    log "Stage 1b: recompiling $(find "$SHADERS" -name '*.xsh' | wc -l) shaders of $id (XenosRecomp)"
    rm -f "$SHADER_STAMP"
    LD_LIBRARY_PATH="$DXC_DIR/lib/x64" "$HOST_BIN/XenosRecomp" "$SHADERS" "$GEN/shader_cache.cpp.tmp" \
        "$SRC/tools/XenosRecomp/XenosRecomp/shader_common.h" | { grep -v '^Recompiling shaders\.\.\.' || true; }
    mv "$GEN/shader_cache.cpp.tmp" "$GEN/shader_cache.cpp"
    touch "$SHADER_STAMP"
else
    log "Stage 1b: shader cache of $id is up to date"
fi

done
fi # BUNDLE = 0

# ---------------------------------------------------------------------------
# Stage 2: the game.
# ---------------------------------------------------------------------------
# Without a bundle: the games being built, and those built here before (the same build directory).
CONFIGURE_GAMES=""
for dir in "$SRC"/recomp/config/*/; do
    id="$(basename "$dir")"
    if [ "$BUNDLE" = 1 ] || [[ " ${GAMES[*]} " = *" $id "* ]] ||
        { [ -e "$GENERATED/$id/ppc.stamp" ] && [ -e "$GENERATED/$id/shader_cache.stamp" ]; }; then
        CONFIGURE_GAMES+="${CONFIGURE_GAMES:+;}$id"
    fi
done
log "Stage 2: configuring $PRESET ($BUILD_TYPE, LTO $LTO, debug tools $DEBUG_TOOLS)"
if [ -n "$TARGET_PKG_CONFIG" ]; then
    export PKG_CONFIG_LIBDIR="$TARGET_PKG_CONFIG"
else
    unset PKG_CONFIG_LIBDIR || true
fi
export VCPKG_ROOT="$SRC/thirdparty/vcpkg"
export VCPKG_DOWNLOADS=/tmp/vcpkg-downloads
export VCPKG_DISABLE_METRICS=1
if [ "$HOST_ARCH" = x86_64 ] && [ ! -x "$VCPKG_ROOT/vcpkg" ]; then
    . "$VCPKG_ROOT/scripts/vcpkg-tool-metadata.txt"
    curl -fL --retry 3 -o /tmp/vcpkg-tool \
        "https://github.com/microsoft/vcpkg-tool/releases/download/$VCPKG_TOOL_RELEASE_TAG/vcpkg-glibc"
    echo "$VCPKG_GLIBC_SHA  /tmp/vcpkg-tool" | sha512sum -c -
    chmod +x /tmp/vcpkg-tool && mv /tmp/vcpkg-tool "$VCPKG_ROOT/vcpkg"
fi

CMAKE_EXTRA=()
if [ -n "$TARGET_ARCH_FLAGS" ]; then
    CMAKE_EXTRA+=(-DCMAKE_C_FLAGS="$TARGET_ARCH_FLAGS" -DCMAKE_CXX_FLAGS="$TARGET_ARCH_FLAGS")
fi
if [ "$OS" = windows ]; then
    if [ ! -x /opt/llvm-mingw/bin/x86_64-w64-mingw32-clang++ ]; then
        echo "ERROR: llvm-mingw is not in this image (/opt/llvm-mingw). Rebuild localhost/reliberty-mingw." >&2
        exit 1
    fi
    # vcpkg's DLL copy after the link runs powershell.exe; the exe is static anyway.
    CMAKE_EXTRA+=(-DVCPKG_APPLOCAL_DEPS=OFF)
    [ "$BUNDLE" = 1 ] && CMAKE_EXTRA+=(-DRELIBERTY_BUILDER_ICON="$SHIP_BUILD/reliberty-builder.ico")
fi

# vcpkg.json lists no packages, and vcpkg-tool has no Linux arm64 build: on an aarch64 machine the
# toolchain file is used directly.
TOOLCHAIN_ARGS=(-DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_FILE")
DXC_TOOL="LD_LIBRARY_PATH=$DXC_DIR/lib/x64;$DXC_DIR/bin/x64/dxc-linux"
if [ "$HOST_ARCH" = x86_64 ]; then
    TOOLCHAIN_ARGS=(
        -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
        -DVCPKG_CHAINLOAD_TOOLCHAIN_FILE="$TOOLCHAIN_FILE"
        -DVCPKG_OVERLAY_TRIPLETS="$SRC/tools/build/triplets"
        -DVCPKG_TARGET_TRIPLET="$TARGET_TRIPLET"
        -DVCPKG_HOST_TRIPLET=x64-linux)
else
    DXC_TOOL="LD_LIBRARY_PATH=$DXC_DIR/lib/x64;qemu-x86_64-static;$DXC_DIR/bin/x64/dxc-linux"
fi

reset_if_other_compiler "$TARGET_BUILD"
cmake -S "$SRC" -B "$TARGET_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_INTERPROCEDURAL_OPTIMIZATION="$LTO" \
    "${TOOLCHAIN_ARGS[@]}" \
    -DVCPKG_TARGET_ARCHITECTURE="$VCPKG_ARCH" \
    -DRELIBERTY_GENERATED_DIR="$GENERATED" \
    "-DRELIBERTY_GAMES=$CONFIGURE_GAMES" \
    -DRELIBERTY_DEBUG_TOOLS="$DEBUG_TOOLS" \
    -DRELIBERTY_HOST_TOOLS_DIR="$HOST_BIN" \
    "-DRELIBERTY_HOST_DXC_TOOL=$DXC_TOOL" \
    -DRELIBERTY_ENGINE_BUNDLE=$([ "$BUNDLE" = 1 ] && echo ON || echo OFF) \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    "${CMAKE_EXTRA[@]}"

if [ "$BUNDLE" = 1 ]; then
    log "Stage 2: building the engine bundle ($PRESET)"
    # reliberty_recomp is the placeholder: building it checks that its compile command works.
    cmake --build "$TARGET_BUILD" --target reliberty_shared "${GAMES[@]/#/reliberty_game_}" reliberty_recomp reliberty-launcher -j "$JOBS"
    # An aarch64 machine builds with its own LLVM and ships the x86_64-hosted one of the same release.
    python3 -I "$SRC/tools/build/make_bundle.py" --build "$TARGET_BUILD" --out "$TARGET_BUILD/bundle" \
        --preset "$PRESET" "${GAMES[@]/#/--game=}" --host-bin "$BUNDLE_BIN" --dxc "$DXC_DIR" --src "$SRC" --toolchain /opt/llvm-mingw \
        --strip "$([ "$OS" = windows ] && echo /opt/llvm-mingw/bin/)llvm-strip" \
        $([ "$OS" = windows ] && echo --windows-toolchain /opt/llvm-mingw-win) \
        $([ "$OS" = linux ] && [ -d /opt/llvm-mingw-linux-x64 ] && echo --ship-toolchain /opt/llvm-mingw-linux-x64) \
        $([ "${BUNDLE_ARCHIVE:-0}" = 1 ] && echo --archive)
    # The release file: one AppImage (Linux) or the self-extracting exe (Windows); docs/builder.md.
    if [ "${BUNDLE_ARCHIVE:-0}" = 1 ]; then
        VERSION="$(sed -n 's/^commit = "\(.*\)"$/\1/p' "$TARGET_BUILD/bundle/manifest.toml")"
        rm -f "$TARGET_BUILD"/reliberty-builder-*.AppImage "$TARGET_BUILD"/reliberty-builder-*.exe
        if [ "$OS" = linux ]; then
            log "Packing the AppImage"
            "$SRC/tools/build/make_appimage.sh" "$TARGET_BUILD/bundle" x86_64 "$HOST_BIN/svg_to_ico" \
                "$TARGET_BUILD/reliberty-builder-$VERSION-linux-x86_64.AppImage"
        else
            # The window with the bundle as a resource (tools/builder/gui/payload.cpp unpacks it):
            # ustar (a path too long for it stops tar) compressed with zstd.
            log "Packing the self-extracting exe"
            (cd "$TARGET_BUILD/bundle" && tar --format=ustar --owner=0 --group=0 -cf - .) |
                zstd -12 -T0 -q -f -o "$TARGET_BUILD/bundle.tar.zst"
            ship_cmake -S "$SRC/tools/hosttools" -B "$SHIP_BUILD" \
                -DRELIBERTY_BUILDER_PAYLOAD="$TARGET_BUILD/bundle.tar.zst" > /dev/null
            ship_cmake --build "$SHIP_BUILD" --target reliberty-builder-packed -j "$JOBS"
            cp "$SHIP_BUILD/builder/reliberty-builder-packed.exe" \
                "$TARGET_BUILD/reliberty-builder-$VERSION-windows-x64.exe"
            echo "Self-extracting exe: $(( $(stat -c %s "$TARGET_BUILD/reliberty-builder-$VERSION-windows-x64.exe") / 1000000 )) MB"
        fi
    fi
    log "Done: build/$PRESET-bundle/bundle"
    exit 0
fi

log "Stage 2: building ${GAMES[*]/#/reliberty-} ($PRESET)"
cmake --build "$TARGET_BUILD" --target "${GAMES[@]/#/reliberty-}" reliberty-launcher -j "$JOBS" ${KEEP_GOING:+-- -k 0}

# ---------------------------------------------------------------------------
# Package: one binary per game (it contains code recompiled from your game: do not distribute it).
# dist/ is laid out like an install; other games' files in it stay.
# ---------------------------------------------------------------------------
DIST="$TARGET_BUILD/dist"
mkdir -p "$DIST"
# The launcher (before the binaries had their games' names, this was GTA IV).
rm -f "$DIST/reliberty" "$DIST/reliberty.exe"
if [ "$OS" = windows ]; then
    cp "$TARGET_BUILD/src/reliberty.exe" "$DIST/"
    /opt/llvm-mingw/bin/llvm-strip --strip-debug "$DIST/reliberty.exe"
else
    cp "$TARGET_BUILD/src/reliberty" "$DIST/"
    llvm-strip --strip-debug "$DIST/reliberty"
fi
[ ! -L "$DIST/gamefiles" ] || rm "$DIST/gamefiles"
for id in "${GAMES[@]}"; do
    if [ "$OS" = windows ]; then
        BINARY="$DIST/reliberty-$id.exe"
        cp "$TARGET_BUILD/src/reliberty-$id.exe" "$DIST/"
        /opt/llvm-mingw/bin/llvm-strip --strip-debug "$BINARY"
        log "Done: build/$PRESET/dist/reliberty-$id.exe"
        file "$BINARY"
        echo "DLLs imported: $(/opt/llvm-mingw/bin/llvm-readobj --coff-imports "$BINARY" | sed -n 's/^ *Name: //p' | sort -u | tr '\n' ' ')"
    else
        BINARY="$DIST/reliberty-$id"
        cp "$TARGET_BUILD/src/reliberty-$id" "$DIST/"
        llvm-strip --strip-debug "$BINARY"
        log "Done: build/$PRESET/dist/reliberty-$id"
        file "$BINARY"
        echo "Highest glibc symbol version required: $(llvm-readelf --version-info "$BINARY" 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)"
    fi
done
