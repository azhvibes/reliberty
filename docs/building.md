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
tools/build/build.sh [preset] [--shell]
```

| Preset | Build type | Debug tools | Output |
|---|---|---|---|
| `linux-x64-dev` (default) | RelWithDebInfo | on | `build/linux-x64-dev/dist/reliberty` |
| `linux-x64-prod` | Release + LTO | off | `build/linux-x64-prod/dist/reliberty` |
| `linux-arm64-dev` | RelWithDebInfo | on | `build/linux-arm64-dev/dist/reliberty` |
| `linux-arm64-prod` | Release + LTO | off | `build/linux-arm64-prod/dist/reliberty` |
| `windows-x64-dev` | RelWithDebInfo | on | `build/windows-x64-dev/dist/reliberty.exe` |
| `windows-x64-prod` | Release + LTO | off | `build/windows-x64-prod/dist/reliberty.exe` |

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
`wine reliberty.exe` on the Linux host uses the host GPU through winevulkan. Wine's syscall
dispatch rejects a raw `syscall` from the exe, so the physical views under Wine are mapped by
`tools/wine/alias.c`:

```
gcc -shared -fPIC -O2 -o libreliberty_alias.so tools/wine/alias.c
LD_PRELOAD=./libreliberty_alias.so wine reliberty.exe
```

Headless tests of a Windows build go through `test/desktop/run-headless.sh` with
`BIN=build/windows-x64-dev/dist/reliberty.exe`: it does the above in its private session and Wine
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
3. From your game files, into `build/generated/` (never committed):
   - `rpf.key`: the archive key, found in `default.xex` by its SHA-1;
   - `ppc/`: the game's code recompiled to C++ (XenonRecomp, config `recomp/config/gta4.toml`);
   - `shaders/`: the shader containers from `common.rpf` (`xex_tool rpf-shaders`) and
     `default.xex` (`xex_tool shaders`);
   - `shader_cache.cpp`: those shaders recompiled to SPIR-V (XenosRecomp).
   Each step is skipped when its inputs have not changed.
4. CMake builds the engine (`src/`, the static library `reliberty_engine`) and the recompiled
   code (`recomp/`, `reliberty_recomp`) for the preset, and links them into `reliberty`. The engine
   is linked as a whole archive: the generated code defines every guest function as a weak symbol,
   which would not pull the engine's strong overrides (hooks) out of a normal archive.

The engine never includes the generated headers. Its `<ppc/...>` headers are made by
`tools/build/engine_ppc_headers.cmake`: the committed `recomp/config/ppc_config.h`, XenonRecomp's
`ppc_context.h` template, and declarations of the guest functions `src/` names (`sub_XXXXXXXX`).
That is what lets the engine be built without game files ([builder.md](builder.md)). The build
checks that the `ppc_config.h` XenonRecomp generates is the committed one; when
`recomp/config/gta4.toml` changes the config flags, copy `build/generated/ppc/ppc_config.h` over it.

## Layout

```
src/        engine: kernel (XAM/XBOXKRNL), gpu (command processor, Xenos bridge), apu (XMA),
            hid, patches, debugging, user (config, paths)
recomp/     XenonRecomp config and the CMake for the generated code
tools/      build scripts, host tools, patches, XenonRecomp/XenosRecomp submodules
thirdparty/ submodules
test/       replays and test runners
gamefiles/  your game (gitignored)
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
