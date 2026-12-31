# reliberty-builder

Releases cannot contain the games: the binaries include code recompiled from the player's
`default.xex`. A release is instead an **engine bundle** with `reliberty-builder`, which builds the
games on the player's machine from their own game files (issue #72). One bundle builds every
supported game ([building.md](building.md#supported-games)), any number of them into one folder. This page describes the
pieces; the plan and its phases are in issue #72.

## Engine bundle

```
tools/build/build.sh linux-x64-prod --bundle
```

builds without game files into `build/linux-x64-prod-bundle/bundle/` (the Linux x64 and Windows
x64 presets; see "Windows" below for what differs there):

```
reliberty-builder        the builder's window (issue #92)
reliberty-builder-cli    the same builder on the command line
launcher/                reliberty, the launcher (launcher.md), ready to run
manifest.toml            the supported games, compile and link command templates, file paths
lib/                     libreliberty.a and every other archive the games share
lib/<id>/                libreliberty_game.a, the engine's part for that game
include/                 what the generated code includes: simde, shader_cache.h
recomp/                  XenonRecomp's ppc_context.h template, XenosRecomp's shader_common.h
recomp/<id>/             the game's recomp.toml, switch_tables.toml and ppc_config.h
tools/                   XenonRecomp, XenosRecomp, xex_tool; lib/ dxcompiler for XenosRecomp
toolchain/               clang and lld (llvm-mingw's Linux-hosted LLVM 23), their resource headers
sysroot/                 the system headers and libraries compiling and linking read (Ubuntu 24.04)
```

The player needs nothing installed: on Linux, glibc 2.38 or newer (the game needs it anyway), and
zlib, zstd and libstdc++, which every desktop distribution has (the bundled clang and dxcompiler
use them). A prod bundle is 279 MB (71 MB as a zstd tar), a dev bundle 366 MB.

How it is made (`container-build.sh --bundle`, `tools/build/make_bundle.py`):

- CMake with `RELIBERTY_ENGINE_BUNDLE=ON`: `reliberty_recomp` is a placeholder
  (`recomp/bundle_probe.cpp`) compiled with the flags the generated code gets, and the
  `reliberty-<id>` executables are configured but never built.
- `make_bundle.py` takes the placeholder's compile command (`compile_commands.json`) and the
  executable's link command (`ninja -t commands`) and replaces build-tree paths with
  placeholders (`{bundle}`, `{game}`, `{gen}`, `{source}`, `{object}`, `{objects}`, `{output}`).
  There is one link template: a game that would link differently in anything but its own
  library stops the script. Archives
  are copied into `lib/`; system libraries found by path become `-l<name>`. A path it does not
  know stops it, so a build change that the bundle would miss is noticed there.
- The generated code is compiled without LTO; the engine keeps its (Thin)LTO, which the final
  link applies.
- The bundle ships the clang every preset is built with (llvm-mingw 20261104, LLVM 23.1.5; see
  building.md), so the engine and the code compiled on the player's machine come from the same
  compiler. The bundle's host tools link libstdc++ and libgcc statically.
- The sysroot is what was used, not a distribution: the headers clang reports (`-M`) for the
  generated code's includes, the files lld opens (`--verbose`) when linking the engine, and GCC's
  `crt*.o` (clang finds GCC's installation, and with it the C++ headers, by them). Both command
  templates run `{bundle}/toolchain/bin/clang++ --sysroot={bundle}/sysroot`.
- The engine is compiled against `recomp/config/<id>/ppc_config.h` (see building.md); the builder
  refuses generated code whose `ppc_config.h` differs.

## Windows

`tools/build/build.sh windows-x64-prod --bundle` makes the same bundle for Windows x64 (issue #90),
cross-compiled on Linux like the game:

- The engine is the `windows-x64` build (llvm-mingw, static).
- XenonRecomp, XenosRecomp, xex_tool and both builders are cross-compiled for Windows too
  (`build/host-tools-windows`), with a manifest that makes their code page UTF-8
  (`tools/hosttools/windows-utf8.rc`), so player paths with any characters reach them intact.
  XenosRecomp's `dxcompiler.dll` and `dxil.dll` are next to it in `tools/`.
- `toolchain/` is llvm-mingw's Windows-hosted release of the same version (in the image at
  `/opt/llvm-mingw-win`): `clang-23.exe` with its DLLs and the `x86_64-w64-mingw32-clang++.exe`
  wrapper the templates call, `ld.lld.exe`, the target's `.cfg` files, the clang resource headers,
  the x86_64 mingw-w64 libraries, and of the mingw-w64 and libc++ headers those the generated
  code includes (`-M`). llvm-mingw is self-contained, so there is no `sysroot/`.
- The builder starts tools with `CreateProcessW`. A command line past Windows' 32767-character
  limit (the link) goes to clang as a response file next to its log. `gamefiles-<id>` in the output
  is a symbolic link where Windows allows one (developer mode, or the builder run as
  administrator), else a directory junction. Windows does not let an elevated process follow a
  junction a normal user made ("untrusted mount point"), so a game started as administrator does
  not find its files through it; started normally, it does.
  Game files on another drive than the output work too: XenonRecomp's config needs relative
  paths, so `default.xex` is copied into the work folder then.

A prod bundle is 295 MB (94 MB as a zip). The builder takes about 2 minutes on Windows (16
threads, RX 9060 XT HTPC) and about 3 minutes under Wine on an 8-core laptop.

The player needs Windows 10 1903 or newer (the UTF-8 code page; the game needs 1803 for its
memory views) and a Vulkan driver.

## The window

`reliberty-builder` (`tools/builder/gui/`) is what players start: SDL3 and Dear ImGui drawn with
SDL_Renderer, so it needs no particular GPU support (Direct3D, OpenGL or software, whatever SDL
finds). One screen holds the list of games (title, region, size, folder, Remove) with a drop area
under it, the install folder, Copy or Link for the game files, the compile threads (auto, or 1 to the
processor threads) and Build. Game folders are dropped onto the window (the area lights up while one is
dragged over it; several at once work, and a `default.xex` stands for its folder) or picked with the
area's button. Without a folder dialog (Linux without a portal and zenity) a line says so; the folder
can still be dropped or given with `--game-files`. An added folder is checked at once: a game that is not
supported, or one that is in the list already, is not added, and a line says why. Under the form one
box lists the checks, each one line with the details on hover: free space against 3 GB per game plus
the game files that will be copied, the executables that will be replaced, an older version's
`reliberty`, and the processor, threads, memory and best Vulkan 1.2 GPU (no GPU is only a warning).
The window opens as tall as that form, so it fits 1280x720 handhelds. Building
shows which game is being built, its steps, an overall bar, the compiled files (when there is room) and Cancel, which stops
the running tools (a process group on Linux, a job object on Windows). The work folder stays
after a cancel or a failure, so the next build continues where it stopped. The last screen lists the games built, with Play
(starts the launcher detached and closes the builder), Open folder and the warning not to share the folder.

- The form's values are kept in SDL's preference folder (`reliberty/builder/settings.ini` under
  `~/.local/share` or `%APPDATA%`); the install folder starts as `Games/reliberty` in the home
  folder. The file has one `game_files=` line per game. `--game-files` (repeatable), `--output`, `--copy-game-files` and `--bundle` fill the form in.
- The logo and icon are `docs/logo` rasterized at run time with nanosvg (`gui/nanosvg`, zlib
  license) at the display's scale; `svg_to_ico` makes the Windows exe's icon at build time. The
  font is imgui's Roboto Medium. Both are compiled in with `#embed`.
- The window is built only for bundles (`RELIBERTY_BUILDER_GUI`), so the game's host tools do not
  build SDL.
- Tests: `--start` builds at once; `--screenshots <folder>` draws offscreen with the software
  renderer (no window, no display needed, also over SSH on Windows), saves a PNG on each screen and
  every 5 s while building, and quits when the build ends. It neither reads nor saves the
  form, unless `--settings <file>` names one to use.

Compiles at a time: processors - 1, and no more than (memory - 1 GB) / 512 MB. A compile of the
generated code peaks at ~320 MB (measured on every file of the x64 build), so the processors are
the limit almost everywhere (a Raspberry Pi 5 with 8 GB: 3).

## Building the games

```
reliberty-builder-cli --game-files <disc contents> [--game-files <another game>] --output <folder>
```

The output folder:

```
reliberty            the launcher
reliberty-gta4-us    gamefiles-gta4-us/
reliberty-eflc-us    gamefiles-eflc-us/
```

A game that is already there and not given is left as it is, so games can be added one by one.

Steps (`tools/builder/builder.cpp`). Step 1 is done for all games before anything is built, the
others for one game after another; each works in `.reliberty-build/<id>/`, with every tool's output
in its `logs/`:

1. Check `default.xex` and `common.rpf`, find the game by the SHA-1 of `default.xex` in the
   manifest (`--any-game-version` takes the most similar one instead), and refuse the same game
   twice.
2. Shaders: `xex_tool rpf-shaders`, `xex_tool shaders` and, for EFLC, `xex_tool dir-shaders`.
3. Code: XenonRecomp with the game's `recomp.toml` (paths rewritten), then the ABI check.
4. Shaders: XenosRecomp to `shader_cache.cpp`.
5. Compile the generated files in parallel (`--jobs`; default above), largest first.
6. Link with the bundle's archives into `<output>/reliberty-<id>` (`.exe` on Windows).
7. `<output>/gamefiles-<id>`: a link to the game files (default), a copy (`--copy-game-files`), or
   nothing (`--no-game-files`). A real folder with the game there is kept, whatever was asked for:
   it may be the player's only copy.
8. Once, after the last game: the launcher, `<output>/reliberty`.

Steps whose inputs have not changed are skipped when `.reliberty-build` is still there: kept with
`--keep-work`, or left by a build that failed or was cancelled. The work folders of all games go
when the last one is done.

## Updating an older install

Up to v0.10.0 there was one game, `reliberty` with `gamefiles`. Building into such a folder:

- `reliberty` (`reliberty.exe`) becomes the launcher, so shortcuts keep working: with GTA IV alone it
  starts the game at once. If GTA IV is not among the games built, the old executable is renamed to
  `reliberty-gta4-us` first and the launcher starts it. (The builder tells the two apart by a marker in
  the launcher.)
- `gamefiles`, when it is a real folder with the game being built, is renamed to `gamefiles-<id>`,
  and `gamefiles` becomes a link to it, so links to the folder still work.
  Nothing is copied. Where links cannot be made it is left alone, and the new version reads it under
  its old name.
- `gamefiles` that is a link already, or holds another game, is left alone.

The game files are touched after that game has been linked, `reliberty` when all games are done: a build that fails or is cancelled earlier changes
nothing. Saves and settings are used as they are.

## Releases

A release is one file per system, packed from the bundle by `container-build.sh --bundle` with
`BUNDLE_ARCHIVE=1`:

- `reliberty-builder-<version>-linux-x86_64.AppImage` (`tools/build/make_appimage.sh`): the bundle
  as the AppDir, a squashfs behind the AppImage type-2 runtime. Mounted, it is the read-only
  bundle folder the builder already expects. `AppRun` starts the window; `--cli` as the first
  argument starts `reliberty-builder-cli` with the rest. It needs FUSE, as every AppImage;
  `--appimage-extract-and-run` works without it.
- `reliberty-builder-<version>-windows-x64.exe`: the window (`reliberty-builder-packed`) with the
  bundle as a resource (`bundle.tar.zst`: ustar, zstd). The first start unpacks it into
  `%LOCALAPPDATA%\reliberty\builder\<id>`, `<id>` being the start of the archive's SHA-1
  (`gui/payload.cpp`; the window shows "Unpacking" meanwhile), and later starts use it. A new
  release unpacks next to it and removes the old folders. `reliberty-builder-cli.exe` is in that
  folder. `--bundle` still points the exe at another bundle.

Neither file is signed: Windows SmartScreen asks before the first start.

`.github/workflows/bundles.yml` builds both for every push to `main` (artifacts named after the
commit). A `v*` tag names them after the tag (`RELIBERTY_VERSION`, also the manifest's `commit`)
and a job on a GitHub-hosted runner creates a **draft** release with both files and `SHA256SUMS`
(a tag with a `-`, such as `v0.2.0-rc.1`, as a pre-release): check it, then publish it by hand.
The folder archives (`.tar.gz`, `.zip`) stay CI artifacts.

## Not yet (issue #72)

- Linux arm64 bundles and AppImage (the image already has the aarch64 runtime).
- Signing the Windows exe; an update check.
