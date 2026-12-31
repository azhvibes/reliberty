# Building

Everything builds inside podman containers (`tools/build/Containerfile`: Ubuntu 24.04, host tools
for the machine's architecture plus arm64 target libraries; `Containerfile.x64` adds the amd64
libraries). The host only needs podman (or docker: `CONTAINER_ENGINE=docker`, the default when
podman is missing); the images are built on first use (a few GB, ~15 minutes). They are tagged
with a hash of their Containerfiles (`localhost/reliberty-cross:<hash>`), so changing a Containerfile
builds a new image and other branches keep theirs; remove old tags with `podman rmi`. With
`RELIBERTY_IMAGE_REGISTRY` set (CI: `ghcr.io/azhvibes`), a missing image is first pulled from
`<registry>/reliberty-cross:<hash>-<amd64|arm64>` (`reliberty-x64` likewise; the images differ per
machine architecture), and `RELIBERTY_IMAGE_PUSH=1` pushes one built locally.
`RELIBERTY_PRUNE_IMAGES=1` (CI) removes the images' other tags (~5 GB each).

Every preset is compiled with one LLVM: [llvm-mingw](https://github.com/mstorsjo/llvm-mingw)'s
Linux-hosted release (LLVM 23.1.5, in `/opt/llvm-mingw`, first in `PATH`). It targets Linux x64,
Linux arm64 and Windows x64, may be redistributed, and is the compiler reliberty-builder ships
([builder.md](builder.md)). A build directory configured with another compiler is configured
again from scratch.

```
tools/build/build.sh [preset] [--game <id>]... [--shell]
```

## Supported games

A game version is `<game>-<region>`: `gta4-us` and `eflc-us` ([episodes.md](episodes.md)). It names
the executable (`reliberty-gta4-us`), the game files (`gamefiles-gta4-us`), the generated code
(`build/generated/gta4-us/`) and the configuration, `recomp/config/gta4-us/`:

| File | |
|---|---|
| `game.toml` | what the version is: title, `default.xex`'s SHA-1, media ID and image size, extra shader folder. The list of supported games is these files; CMake, `build.sh` and the engine bundle read them |
| `recomp.toml`, `switch_tables.toml` | XenonRecomp's configuration |
| `ppc_config.h` | the `ppc_config.h` it generates, which the engine is compiled against |
| `addresses.txt` | the guest addresses `src/` uses, GTA IV US -> this version (not for `gta4-us`) |

The build takes the game files from `$RELIBERTY_GAMEFILES` or `gamefiles-<id>/`, or from
`gamefiles/` for the game that is in it. Without `--game` it builds the game in
`$RELIBERTY_GAMEFILES`, or every supported game it finds. `--game` can be repeated. All games of a
preset share one build directory and one `dist/`, so building one leaves the other's executable
there.

## Presets

| Preset | Build type | Debug tools | Output |
|---|---|---|---|
| `linux-x64-dev` (default) | RelWithDebInfo | on | `build/linux-x64-dev/dist/reliberty-<id>` |
| `linux-x64-prod` | Release + LTO | off | `build/linux-x64-prod/dist/reliberty-<id>` |
| `linux-arm64-dev` | RelWithDebInfo | on | `build/linux-arm64-dev/dist/reliberty-<id>` |
| `linux-arm64-prod` | Release + LTO | off | `build/linux-arm64-prod/dist/reliberty-<id>` |
| `windows-x64-dev` | RelWithDebInfo | on | `build/windows-x64-dev/dist/reliberty-<id>.exe` |
| `windows-x64-prod` | Release + LTO | off | `build/windows-x64-prod/dist/reliberty-<id>.exe` |

`dev` keeps debug tools. `prod` is the build for playing: Release, LTO, debug tools compiled out.
Linux is the primary target. Windows x64 is cross-compiled with llvm-mingw's
mingw-w64 (UCRT) and libc++ in the cross image. Everything is linked statically: the exe needs only system DLLs and
`vulkan-1.dll`. Unlike the MSVC CRT and the Windows SDK, the toolchain may be redistributed, which
reliberty-builder (issue #72) depends on. There is no macOS preset and no Windows ARM preset.

`JOBS=<n>` sets the parallel jobs (default: all CPUs minus one, so the machine stays usable). `--shell` opens a shell in the container.
The arm64 binaries need glibc 2.39 (Fedora 40+, Ubuntu 24.04+).

The Windows exe links with an 8 MB stack. A prod exe is a window program (no console window, which
started from Explorer or reliberty-builder took the focus from the fullscreen game); `ShowConsole =
true` under `[System]` in `config.toml` opens one. Dev exes keep their console. Of the three Xbox 360 views of physical memory
(`src/kernel/memory.cpp`), a real Windows install maps the two that start at physical 0
(`0xA0000000` and `0xC0000000`) as views of one pagefile-backed section. The third
(`0xE0000000` = physical `0x1000`) cannot be a section view, because view addresses and offsets are
64 KB aligned, and AWE cannot map a page twice; GTA IV never touches it (issue #82), so it stays
unmapped and an access is logged. No privileges are needed. Under Wine all three views are mapped
with the Linux `memfd` path. A log line at startup reports which views alias. Graphics are Vulkan.
`wine reliberty-gta4-us.exe` on the Linux host uses the host GPU through winevulkan. Wine's syscall
dispatch rejects a raw `syscall` from the exe, so the physical views under Wine are mapped by
`tools/wine/alias.c`:

```
gcc -shared -fPIC -O2 -o libreliberty_alias.so tools/wine/alias.c
LD_PRELOAD=./libreliberty_alias.so wine reliberty-gta4-us.exe
```

Headless tests of a Windows build go through `test/desktop/run-headless.sh` with
`BIN=build/windows-x64-dev/dist/reliberty-gta4-us.exe`: it does the above in its private session and Wine
prefix. Never start Wine's display drivers or a test KWin on the desktop's session.

The RPF cipher is tiny-AES (AES-256-ECB, 16 passes; `src/kernel/aes_ecb.cpp`) on every platform:
no OpenSSL to link or ship.

`tools/patches/apply.sh` applies (or refreshes) the submodule patches and their pinned commits
on its own, for build paths that do not go through `tools/build/build.sh`.

## What happens

1. Our patches (`tools/patches/`) are applied to XenonRecomp, XenosRecomp, plume and imgui at
   the commits pinned by the submodules. A clean submodule checkout on another commit is
   restored to the pin first. A checkout carrying an older committed version of the patch is
   reset and patched again; any other local changes there stop the build.
2. Host tools are built (`tools/hosttools`): XenonRecomp, XenosRecomp, file_to_c,
   `reliberty-builder` ([builder.md](builder.md)) and `xex_tool`, which reads the RPF archive key
   and the embedded shaders from `default.xex` and extracts the shaders from `common.rpf`.
3. From each game's files, into `build/generated/<id>/` (never committed):
   - `rpf.key`: the archive key, found in `default.xex` by its SHA-1;
   - `ppc/`: the game's code recompiled to C++ (XenonRecomp, config `recomp/config/<id>/recomp.toml`);
   - `shaders/`: the shader containers from `common.rpf` (`xex_tool rpf-shaders`) and
     `default.xex` (`xex_tool shaders`), and of loose effect files (`xex_tool dir-shaders`, EFLC);
   - `shader_cache.cpp`: those shaders recompiled to SPIR-V (XenosRecomp).
   Each step is skipped when its inputs have not changed.
4. CMake builds the engine (`src/`) and the games' recompiled code (`recomp/`,
   `reliberty_recomp_<id>`) for the preset, and links `reliberty-<id>` for each game,
   and the launcher, `reliberty`.

## The engine's libraries

| Library | Sources | Compiled |
|---|---|---|
| `libreliberty.a` (`reliberty_shared`) | everything in `src/` but the two folders below | once |
| `libreliberty_game.a` (`reliberty_game_<id>`) | `src/hooks/`, `src/patches/` | once per game |

The launcher, `reliberty` (`src/launcher/`, target `reliberty-launcher`), is a program of its own linked with
`libreliberty.a` only ([launcher.md](launcher.md)).

`src/hooks/` holds the hooks on guest functions that the kernel, file, GPU and thread code need and
`g_game` (`src/game_info.h`): the constants the shared code needs from its game, such as the range
of the guest code, the save folder and a few guest addresses. `src/patches/` changes the game itself
and knows its structures.

Shared code cannot depend on the game by accident: the headers it is compiled against have no
`sub_XXXXXXXX`, no `GuestAddress()` and none of `ppc_config.h`'s image constants, so such code does
not compile there. Put it into a hook, or the value into `GameInfo`.

Both are static and linked as whole archives: the generated code defines every guest function as a
weak symbol, which would not pull the engine's strong overrides (hooks) out of a normal archive.
Each game stays one file, and a prod build optimises across all of it.

The engine never includes the generated headers. Its `<ppc/...>` headers are made by
`tools/build/engine_ppc_headers.cmake`: the committed `recomp/config/<id>/ppc_config.h`, XenonRecomp's
`ppc_context.h` template, and declarations of the guest functions `src/` names (`sub_XXXXXXXX`,
translated with `addresses.txt` for other games than `gta4-us`).
That is what lets the engine be built without game files ([builder.md](builder.md)). The build
checks that the `ppc_config.h` XenonRecomp generates is the committed one; when
`recomp.toml` changes the config flags, copy `build/generated/<id>/ppc/ppc_config.h` over it.

## Layout

```
src/        engine: kernel (XAM/XBOXKRNL), gpu (command processor, Xenos bridge), apu (XMA),
            hid, debugging, user (config, paths); per game: hooks, patches
recomp/     each game's configuration and the CMake for the generated code
tools/      build scripts, host tools, patches, XenonRecomp/XenosRecomp submodules
thirdparty/ submodules
test/       replays and test runners
gamefiles/  your game (gitignored), also gamefiles-<id>/
build/      everything generated (gitignored)
```

## aarch64 machines and CI

The images also build on an aarch64 machine (the CI runner, a Raspberry Pi 5), which builds only
the `linux-x64` and `windows-x64` bundles (`--bundle`). There the cross image has the aarch64
llvm-mingw in `/opt/llvm-mingw` and the x86_64 one in `/opt/llvm-mingw-linux-x64`, which the x64
bundle ships (`make_bundle.py --ship-toolchain`). The bundle's tools are cross-compiled for x64
(`build/host-tools-linux-x64`); only `file_to_c` and `svg_to_ico` are built natively. dxc has no
Linux arm64 build, so the engine's shaders are compiled by the x86_64 `dxc-linux` under
`qemu-x86_64-static`. vcpkg (no packages in `vcpkg.json`, and no Linux arm64 vcpkg-tool) is skipped:
the preset's toolchain file is used directly. The game itself (stages 1a and 1b, which run
XenosRecomp with dxc) and the arm64 bundle are not built there yet.

`.github/workflows/bundles.yml` builds the `linux-x64-prod` and `windows-x64-prod` bundles on the
runner (label `k3s`, Docker in Docker) for every push to `main`, every `v*` tag, and on demand
(Actions, "Builder bundles", Run workflow; "clean" deletes `build/` first). `BUNDLE_ARCHIVE=1`
packs each one for download (`build/<preset>-bundle/reliberty-builder-<os>-<arch>-<commit>.tar.gz`,
`.zip` for Windows) and as the release file (the AppImage or the self-extracting exe;
[builder.md](builder.md#releases)). The run keeps both as artifacts; a `v*` tag also makes a draft
release of the release files. The runner keeps `build/` between runs, so an unchanged engine is not
compiled again. The build images come from the registry: the first run after a Containerfile change
builds and pushes them (~7 min on the runner), later ones, also on a new runner pod, pull them. The
workflow must never run for pull requests: the runner is self-hosted and the repository public.

Memory: the largest compile of a bundle build peaks at ~500 MB (measured on the x64 bundle; nothing
is linked with LTO there, the engine stays bitcode archives). The workflow runs `JOBS=2`, so the
build containers need ~1 GB plus ~0.5 GB for docker, ninja and the image's tools: the runner's
Docker daemon (whose containers share its memory limit) needs a limit of at least 2 GB; `JOBS=3`
needs ~2.5 GB.
