#!/usr/bin/env bash
# Builds reliberty inside a podman container. Nothing is installed on the host.
#
# Usage: tools/build/build.sh [preset] [--shell | --bundle]
#   preset   linux-x64-dev (default) | linux-x64-prod | linux-arm64-dev | linux-arm64-prod
#            | windows-x64-dev | windows-x64-prod
#            dev:  RelWithDebInfo, debug tools compiled in (tracing, captures, live toggles)
#            prod: Release + LTO, debug tools compiled out
#   --shell  open a shell in the build container instead of building
#   --bundle the engine bundle for reliberty-builder instead of the game: no game files needed
#            (output: build/<preset>-bundle/bundle, see docs/builder.md)
#
# The build reads default.xex and common.rpf from your game copy (see gamefiles/README.md),
# searched in this order:
#   $RELIBERTY_GAMEFILES
#   <repository>/gamefiles
#   ${XDG_DATA_HOME:-~/.local/share}/reliberty/gamefiles
#
# Environment: JOBS (parallel jobs, default: number of CPUs - 1); CONTAINER_ENGINE (podman, or
# docker as on the CI runner; default: podman if installed); BUNDLE_ARCHIVE=1 (--bundle: also
# pack it for download: build/<preset>-bundle/reliberty-builder-*.tar.gz or .zip, and the release
# file, an .AppImage or the self-extracting .exe); RELIBERTY_VERSION (the version in those names
# and in the bundle's manifest; default: the commit).
# Output: build/<preset>/dist/reliberty (reliberty.exe for the Windows presets).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PRESET=linux-x64-dev
SHELL_MODE=0
BUNDLE=0
for arg in "$@"; do
    case "$arg" in
        --shell) SHELL_MODE=1 ;;
        --bundle) BUNDLE=1 ;;
        linux-x64-dev|linux-x64-prod|linux-arm64-dev|linux-arm64-prod|windows-x64-dev|windows-x64-prod) PRESET="$arg" ;;
        -h|--help) sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "Unknown argument: $arg (try --help)" >&2; exit 1 ;;
    esac
done

find_gamefiles() {
    local candidate
    for candidate in "${RELIBERTY_GAMEFILES:-}" "$ROOT/gamefiles" "${XDG_DATA_HOME:-$HOME/.local/share}/reliberty/gamefiles"; do
        if [ -n "$candidate" ] && [ -f "$candidate/default.xex" ]; then
            realpath "$candidate"
            return 0
        fi
    done
    return 1
}

if [ "$BUNDLE" = 1 ]; then
    GAMEFILES=""  # the bundle is built without them; that is the point
else
    GAMEFILES="$(find_gamefiles)" || {
        echo "Game files not found: no default.xex in \$RELIBERTY_GAMEFILES, $ROOT/gamefiles or" >&2
        echo "${XDG_DATA_HOME:-$HOME/.local/share}/reliberty/gamefiles. See gamefiles/README.md." >&2
        [ "$SHELL_MODE" = 1 ] || exit 1
        GAMEFILES=""
    }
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
[ -n "$GAMEFILES" ] && MOUNTS+=(-v "$GAMEFILES:/gamefiles:ro,z")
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

echo "reliberty: preset $PRESET, game files from ${GAMEFILES:-<none>}"
"$ENGINE" run --rm "${TTY[@]}" \
    "${USER_ARGS[@]}" \
    -e HOME=/src/build/.home \
    -e JOBS="${JOBS:-$(( $(nproc) > 1 ? $(nproc) - 1 : 1 ))}" \
    -e BUNDLE_ARCHIVE="${BUNDLE_ARCHIVE:-0}" \
    -e RELIBERTY_VERSION="${RELIBERTY_VERSION:-}" \
    "${MOUNTS[@]}" \
    -w /src \
    "$IMAGE" "${CMD[@]}"

# The game finds its files in gamefiles/ next to the binary: link the copy the build used, so
# build/<preset>/dist/reliberty runs as it is (settings and saves stay in ~/.config and ~/.local/share).
if [ "$SHELL_MODE" = 0 ] && [ -n "$GAMEFILES" ] && [ -d "$ROOT/build/$PRESET/dist" ]; then
    ln -sfn "$GAMEFILES" "$ROOT/build/$PRESET/dist/gamefiles"
fi
