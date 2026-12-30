#!/usr/bin/env bash
# Builds reliberty inside a podman container. Nothing is installed on the host.
#
# Usage: tools/build/build.sh [preset] [--game <id>] [--shell | --bundle]
#   preset   linux-x64-dev (default) | linux-x64-prod | linux-arm64-dev | linux-arm64-prod
#            | windows-x64-dev | windows-x64-prod
#            dev:  RelWithDebInfo, debug tools compiled in (tracing, captures, live toggles)
#            prod: Release + LTO, debug tools compiled out
#   --game   gta4-us | eflc-us (the folders in recomp/config); may be repeated. Default: the game
#            in $RELIBERTY_GAMEFILES, else every supported game whose files are found
#   --shell  open a shell in the build container instead of building
#   --bundle the engine bundle for reliberty-builder instead of the games: every supported game, no
#            game files needed (output: build/<preset>-bundle/bundle, see docs/builder.md)
#
# The build reads default.xex and common.rpf from your game copy (see gamefiles/README.md),
# searched in this order:
#   $RELIBERTY_GAMEFILES
#   <repository>/gamefiles-<id>, then <repository>/gamefiles if it holds that game
#   the same two in ${XDG_DATA_HOME:-~/.local/share}/reliberty
#
# Environment: JOBS (parallel jobs, default: number of CPUs - 1); CONTAINER_ENGINE (podman, or
# docker as on the CI runner; default: podman if installed); BUNDLE_ARCHIVE=1 (--bundle: also
# pack it for download: build/<preset>-bundle/reliberty-builder-*.tar.gz or .zip, and the release
# file, an .AppImage or the self-extracting .exe); RELIBERTY_VERSION (the version in those names
# and in the bundle's manifest; default: the commit).
# Output: build/<preset>/dist/reliberty-<id> (.exe for the Windows presets) and gamefiles-<id>, a link.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PRESET=linux-x64-dev
SHELL_MODE=0
BUNDLE=0
GAMES=()
while [ $# -gt 0 ]; do
    arg="$1"; shift
    case "$arg" in
        --game)
            [ -f "$ROOT/recomp/config/${1:-}/game.toml" ] && [ -n "${1:-}" ] || {
                echo "--game: one of $(cd "$ROOT/recomp/config" && echo */ | tr -d /)" >&2; exit 1; }
            GAMES+=("$1"); shift ;;
        --shell) SHELL_MODE=1 ;;
        --bundle) BUNDLE=1 ;;
        linux-x64-dev|linux-x64-prod|linux-arm64-dev|linux-arm64-prod|windows-x64-dev|windows-x64-prod) PRESET="$arg" ;;
        -h|--help) sed -n '2,36p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "Unknown argument: $arg (try --help)" >&2; exit 1 ;;
    esac
done

SUPPORTED=()
for config in "$ROOT"/recomp/config/*/game.toml; do SUPPORTED+=("$(basename "$(dirname "$config")")"); done

# The id of the game in a folder, by the SHA-1 of its default.xex; "unknown" for another version.
identify_game() {
    local sha id
    sha="$(sha1sum "$1/default.xex" | cut -d' ' -f1)"
    for id in "${SUPPORTED[@]}"; do
        if grep -q "^xex_sha1 = \"$sha\"" "$ROOT/recomp/config/$id/game.toml"; then
            echo "$id"
            return
        fi
    done
    echo unknown
}

find_gamefiles() {
    local id="$1" folder
    for folder in "$ROOT" "${XDG_DATA_HOME:-$HOME/.local/share}/reliberty"; do
        if [ -f "$folder/gamefiles-$id/default.xex" ]; then
            realpath "$folder/gamefiles-$id"
            return 0
        fi
        if [ -f "$folder/gamefiles/default.xex" ] && [ "$(identify_game "$folder/gamefiles")" = "$id" ]; then
            realpath "$folder/gamefiles"
            return 0
        fi
    done
    return 1
}

BUILD_GAMES=() # ids, and their game files (the bundle is built without them; that is the point)
GAMEFILES=()
if [ "$BUNDLE" = 1 ]; then
    BUILD_GAMES=("${SUPPORTED[@]}")
elif [ -n "${RELIBERTY_GAMEFILES:-}" ] && [ -f "$RELIBERTY_GAMEFILES/default.xex" ]; then
    id="$(identify_game "$RELIBERTY_GAMEFILES")"
    if [ "$id" = unknown ] && [ "${#GAMES[@]}" = 1 ]; then
        id="${GAMES[0]}"
        echo "warning: $RELIBERTY_GAMEFILES/default.xex is not the version reliberty is made for; building it as $id" >&2
    fi
    if [ "$id" = unknown ] || { [ "${#GAMES[@]}" != 0 ] && [ "${GAMES[*]}" != "$id" ]; }; then
        echo "\$RELIBERTY_GAMEFILES ($RELIBERTY_GAMEFILES) holds ${id/unknown/a version reliberty does not support}${GAMES[*]:+, not ${GAMES[*]}}." >&2
        exit 1
    fi
    BUILD_GAMES=("$id")
    GAMEFILES=("$(realpath "$RELIBERTY_GAMEFILES")")
else
    for id in "${GAMES[@]:-${SUPPORTED[@]}}"; do
        if found="$(find_gamefiles "$id")"; then
            BUILD_GAMES+=("$id")
            GAMEFILES+=("$found")
        elif [ "${#GAMES[@]}" != 0 ]; then
            echo "Game files of $id not found: no gamefiles-$id, and no gamefiles with that game, in $ROOT" >&2
            echo "or ${XDG_DATA_HOME:-$HOME/.local/share}/reliberty. See gamefiles/README.md." >&2
            [ "$SHELL_MODE" = 1 ] || exit 1
        fi
    done
    if [ "${#BUILD_GAMES[@]}" = 0 ] && [ "$SHELL_MODE" = 0 ]; then
        echo "Game files not found: no default.xex of a supported game in \$RELIBERTY_GAMEFILES, nor in" >&2
        echo "gamefiles-<id> or gamefiles in $ROOT or ${XDG_DATA_HOME:-$HOME/.local/share}/reliberty." >&2
        echo "Supported: ${SUPPORTED[*]}. See gamefiles/README.md." >&2
        exit 1
    fi
fi

# Images are tagged with a hash of their Containerfiles (the x64 image's covers the cross image it
# is built on): a changed Containerfile builds a new image rather than using a stale one, and a
# branch with older Containerfiles keeps its own. Old tags stay until removed (`podman rmi`).
image_tag() { cat "$@" | sha256sum | cut -c1-12; }
ENGINE="${CONTAINER_ENGINE:-$(command -v podman >/dev/null && echo podman || echo docker)}"
image_exists() { "$ENGINE" image inspect "$1" > /dev/null 2>&1; }
CROSS_IMAGE=localhost/reliberty-cross:$(image_tag "$ROOT/tools/build/Containerfile")
X64_IMAGE=localhost/reliberty-x64:$(image_tag "$ROOT/tools/build/Containerfile" "$ROOT/tools/build/Containerfile.x64")

# RELIBERTY_IMAGE_REGISTRY (e.g. ghcr.io/azhvibes, as in CI): a missing image is pulled from
# <registry>/reliberty-cross:<hash>-<amd64|arm64> (reliberty-x64 likewise) before it is built;
# RELIBERTY_IMAGE_PUSH=1 pushes an image built here. The images differ per machine architecture.
REGISTRY="${RELIBERTY_IMAGE_REGISTRY:-}"
case "$(uname -m)" in x86_64) HOST_ARCH=amd64 ;; aarch64) HOST_ARCH=arm64 ;; *) HOST_ARCH="$(uname -m)" ;; esac
remote_image() { local name="${1#localhost/}"; echo "$REGISTRY/${name%%:*}:${name#*:}-$HOST_ARCH"; }
pull_image() {
    [ -n "$REGISTRY" ] && "$ENGINE" pull "$(remote_image "$1")" && "$ENGINE" tag "$(remote_image "$1")" "$1"
}
push_image() {
    if [ -n "$REGISTRY" ] && [ "${RELIBERTY_IMAGE_PUSH:-0}" = 1 ]; then
        { "$ENGINE" tag "$1" "$(remote_image "$1")" && "$ENGINE" push "$(remote_image "$1")"; } ||
            echo "warning: could not push $(remote_image "$1"); building on" >&2
    fi
}
ensure_cross_image() {
    image_exists "$CROSS_IMAGE" || pull_image "$CROSS_IMAGE" || {
        "$ENGINE" build -t "$CROSS_IMAGE" -f "$ROOT/tools/build/Containerfile" "$ROOT/tools/build"
        push_image "$CROSS_IMAGE"
    }
}

IMAGE="$CROSS_IMAGE"
case "$PRESET" in
    linux-arm64-*)
        if [ "$BUNDLE" = 1 ]; then
            echo "--bundle: not for linux-arm64 yet (issue #72)" >&2
            exit 1
        fi
        ensure_cross_image ;;
    windows-*) ensure_cross_image ;;
    *)
        # The x64 image is built on the cross image, which is needed only for that.
        image_exists "$X64_IMAGE" || pull_image "$X64_IMAGE" || {
            ensure_cross_image
            "$ENGINE" build --build-arg CROSS_IMAGE="$CROSS_IMAGE" -t "$X64_IMAGE" \
                -f "$ROOT/tools/build/Containerfile.x64" "$ROOT/tools/build"
            push_image "$X64_IMAGE"
        }
        IMAGE="$X64_IMAGE" ;;
esac

# RELIBERTY_PRUNE_IMAGES=1 (CI): remove the other tags of both images, left by older Containerfiles.
if [ "${RELIBERTY_PRUNE_IMAGES:-0}" = 1 ]; then
    for current in "$CROSS_IMAGE" "$X64_IMAGE"; do
        name="${current#localhost/}"; name="${name%%:*}"
        "$ENGINE" images --format '{{.Repository}}:{{.Tag}}' |
            grep -E "(^|/)$name:" | grep -v -F -e "$current" -e "$(remote_image "$current")" |
            xargs -r "$ENGINE" rmi > /dev/null || true
    done
fi

# The host's AppArmor "curl" profile (if any) only lets curl write to places like /tmp, so the
# vcpkg download cache is mounted at /tmp/vcpkg-downloads inside the container.
mkdir -p "$ROOT/build/.home" "$ROOT/build/.vcpkg-downloads"
TTY=(); [ -t 0 ] && TTY=(-it)
MOUNTS=(-v "$ROOT:/src:z" -v "$ROOT/build/.vcpkg-downloads:/tmp/vcpkg-downloads:z")
for i in "${!GAMEFILES[@]}"; do
    MOUNTS+=(-v "${GAMEFILES[$i]}:/gamefiles/${BUILD_GAMES[$i]}:ro,z")
done
# RELIBERTY_THIRDPARTY: build in a scratch clone without initializing the ~1.2 GB thirdparty
# submodules locally; a shared checkout that has been built already has its plume/imgui patches
# applied (container-build.sh's apply_patch is then a no-op) and its vcpkg baseline files in
# place. A symlink inside the clone does not work: the container only mounts the clone.
if [ -n "${RELIBERTY_THIRDPARTY:-}" ] && [ -f "$RELIBERTY_THIRDPARTY/vcpkg/scripts/vcpkg-tool-metadata.txt" ]; then
    MOUNTS+=(-v "$RELIBERTY_THIRDPARTY:/src/thirdparty:z")
fi
CMD=(/src/tools/build/container-build.sh "$PRESET")
[ "$BUNDLE" = 1 ] && CMD+=(--bundle)
[ "$SHELL_MODE" = 1 ] && CMD=(bash)

# Files in build/ belong to the user: podman maps it into the container, docker runs as it.
USER_ARGS=(--userns=keep-id)
[ "$ENGINE" = docker ] && USER_ARGS=(--user "$(id -u):$(id -g)")

echo "reliberty: preset $PRESET, ${BUILD_GAMES[*]:-no game}"
[ "${#GAMEFILES[@]}" = 0 ] || printf '  game files from %s\n' "${GAMEFILES[@]}"
"$ENGINE" run --rm "${TTY[@]}" \
    "${USER_ARGS[@]}" \
    -e HOME=/src/build/.home \
    -e KEEP_GOING="${KEEP_GOING:-}" \
    -e JOBS="${JOBS:-$(( $(nproc) > 1 ? $(nproc) - 1 : 1 ))}" \
    -e RELIBERTY_GAMES="${BUILD_GAMES[*]}" \
    -e BUNDLE_ARCHIVE="${BUNDLE_ARCHIVE:-0}" \
    -e RELIBERTY_VERSION="${RELIBERTY_VERSION:-}" \
    "${MOUNTS[@]}" \
    -w /src \
    "$IMAGE" "${CMD[@]}"

# A game finds its files in gamefiles-<id> next to the binary: link the copy the build used, so
# build/<preset>/dist/reliberty-<id> runs as it is (settings and saves stay in ~/.config and
# ~/.local/share).
if [ "$SHELL_MODE" = 0 ] && [ -d "$ROOT/build/$PRESET/dist" ]; then
    for i in "${!GAMEFILES[@]}"; do
        ln -sfn "${GAMEFILES[$i]}" "$ROOT/build/$PRESET/dist/gamefiles-${BUILD_GAMES[$i]}"
    done
fi
