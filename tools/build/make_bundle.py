#!/usr/bin/env python3
"""Packs the engine bundle for reliberty-builder (issue #75; run by container-build.sh --bundle).

The bundle is everything the player's machine needs besides a compiler and the game files: the
engine and its libraries, the code-generation tools, the recomp configuration of every supported
game, the headers the generated code includes, and manifest.toml with the games and the command
templates to compile the generated code and link a game. Both templates come from the build's own commands (compile_commands.json
for the placeholder recomp/bundle_probe.cpp, `ninja -t commands` for the never-built executables),
with build-tree paths replaced by placeholders:

  {bundle}   this bundle            {gen}      the code generated from the player's default.xex
  {source}   one generated file     {object}   its object file
  {objects}  all object files       {output}   the executable
  {game}     the game's id: lib/<id>/libreliberty_game.a and recomp/<id>/ are per game, everything
             else is shared (docs/building.md "The engine's libraries")

Paths the rewriting does not know stop the script, so a change to the build is noticed here.

With --toolchain (issue #78) the bundle also ships the compiler the engine was built with, and a
sysroot from the build image holding exactly what compiling the generated code and linking the
game read from the system: the headers clang reports for the generated code's includes (-M) and
the files lld opens for the engine's link (--verbose; --trace leaves out linker scripts such as
libc.so). Both commands then use the bundled clang
with --sysroot, and the player needs no compiler or development packages.

A Windows bundle (issue #90) ships llvm-mingw's Windows-hosted release of the same version
(--windows-toolchain) instead: it is self-contained (mingw-w64 headers and libraries, libc++), so
there is no sysroot. Of its headers only those the generated code includes (-M) are kept; the
x86_64 libraries are kept whole.

A Linux x64 bundle built on an aarch64 machine (the CI runner) ships the x86_64-hosted release of
the build's LLVM (--ship-toolchain); the probes run the build's own clang with the same target.
"""
import argparse
import json
import os
import shlex
import shutil
import subprocess
import sys
import tarfile
import tomllib
import zipfile

parser = argparse.ArgumentParser()
parser.add_argument("--build", required=True, help="the RELIBERTY_ENGINE_BUNDLE build directory")
parser.add_argument("--out", required=True)
parser.add_argument("--preset", required=True)
parser.add_argument("--host-bin", required=True, help="XenonRecomp, XenosRecomp, xex_tool, reliberty-builder(-cli)")
parser.add_argument("--dxc", required=True, help="XenosRecomp's dxc-bin directory")
parser.add_argument("--src", required=True, help="the repository")
parser.add_argument("--game", action="append", required=True, help="a game id (a folder of recomp/config); repeatable")
parser.add_argument("--toolchain", help="the LLVM to ship (llvm-mingw's Linux-hosted one); the build used it")
parser.add_argument("--strip", default="llvm-strip", help="llvm-strip for the target's executables")
parser.add_argument("--ship-toolchain", help="the same LLVM release hosted on the bundle's machine, if the build's is not")
parser.add_argument("--archive", action="store_true",
                    help="also pack the bundle for download next to --out: reliberty-builder-<os>-<arch>-<commit>.zip (Windows) or .tar.gz")
parser.add_argument("--windows-toolchain", help="llvm-mingw's Windows-hosted release of the same version (Windows presets)")
args = parser.parse_args()

build = os.path.abspath(args.build)
out = os.path.abspath(args.out)
src = os.path.abspath(args.src)
windows = args.preset.startswith("windows-")


def fail(message):
    sys.exit(f"make_bundle.py: {message}")


def copy(source, target):
    target = os.path.join(out, target)
    os.makedirs(os.path.dirname(target), exist_ok=True)
    shutil.copy2(source, target)


def copy_headers(source_dir, target_dir):
    for root, _, files in os.walk(source_dir):
        for name in files:
            if name.endswith(".h"):
                path = os.path.join(root, name)
                copy(path, os.path.join(target_dir, os.path.relpath(path, source_dir)))


shutil.rmtree(out, ignore_errors=True)
os.makedirs(out)

# --- Compile template: the placeholder's command, with the generated directory and the headers
# it includes mapped into the bundle.
probe = [e for e in json.load(open(os.path.join(build, "compile_commands.json"))) if e["file"].endswith("recomp/bundle_probe.cpp")]
if len(probe) != 1:
    fail("no compile command for recomp/bundle_probe.cpp")
includes = {
    os.path.join(build, "recomp/bundle-generated"): "{gen}",
    os.path.join(src, "recomp"): "{bundle}/include/recomp",
    os.path.join(src, "recomp/shader"): "{bundle}/include/recomp/shader",
    os.path.join(src, "tools/XenonRecomp/thirdparty/simde"): "{bundle}/include/simde",
    os.path.join(src, "toolchains/mingw-compat"): "{bundle}/include/mingw-compat",
}
compile_args = shlex.split(probe[0]["command"])
toolchain = os.path.abspath(args.toolchain) if args.toolchain else None


def compiler(path):
    """The compiler in a command template: the bundled one, or the name to look up in PATH."""
    if not toolchain:
        return [os.path.basename(path)]
    if not path.startswith(toolchain + "/bin/"):
        fail(f"{path} is not the toolchain's compiler ({toolchain})")
    if windows:
        # llvm-mingw's x86_64-w64-mingw32-clang++ wrapper; its toolchain is its own sysroot.
        return ["{bundle}/toolchain/bin/" + os.path.basename(path) + ".exe"]
    return ["{bundle}/toolchain/bin/" + os.path.basename(path), "--sysroot={bundle}/sysroot"]


compile_command = compiler(compile_args[0])
i = 1
while i < len(compile_args):
    arg = compile_args[i]
    if arg in ("-o", "-c", "-MF", "-MT", "-MQ"):
        i += 2
        continue
    if arg in ("-MD", "-MMD"):
        i += 1
        continue
    if arg.startswith("-I") or (arg == "-isystem" and i + 1 < len(compile_args)):
        flag = "-I" if arg.startswith("-I") else "-isystem"
        path = os.path.normpath(arg[2:] if flag == "-I" else compile_args[i + 1])
        if path not in includes:
            fail(f"unknown include directory in the compile command: {path}")
        if flag == "-isystem":
            compile_command.append(flag)
            i += 1
        arg = (flag if flag == "-I" else "") + includes[path]
    elif src in arg or build in arg:
        fail(f"build-tree path in the compile command: {arg}")
    compile_command.append(arg)
    i += 1
compile_command += ["-c", "{source}", "-o", "{object}"]
copy(os.path.join(src, "recomp/shader/shader_cache.h"), "include/recomp/shader/shader_cache.h")
copy_headers(os.path.join(src, "tools/XenonRecomp/thirdparty/simde"), "include/simde")
if windows:
    copy_headers(os.path.join(src, "toolchains/mingw-compat"), "include/mingw-compat")

# --- Link template: the executable's command; archives from the build tree go into lib/.
libraries = {}


def link_arguments(game):
    """The command that would link reliberty-<game>, as the build has it."""
    commands = subprocess.run(["ninja", "-C", build, "-t", "commands", f"src/reliberty-{game}" + (".exe" if windows else "")],
                              check=True, capture_output=True, text=True).stdout.splitlines()
    arguments = shlex.split(commands[-1])
    if arguments[:2] == [":", "&&"]:
        arguments = arguments[2:]
    if arguments[-2:] == ["&&", ":"]:
        arguments = arguments[:-2]
    return arguments


def link_template(game, link_args):
    game_dir = os.path.join(build, "src/games", game)
    link_command = compiler(link_args[0])
    i = 1
    while i < len(link_args):
        arg = link_args[i]
        nxt = link_args[i + 1] if i + 1 < len(link_args) else ""
        if arg == "-Xlinker" and nxt.startswith("--dependency-file="):
            i += 2
            continue
        if arg.startswith("-Wl,--out-implib,"):
            # CMake's import library for a Windows executable: nothing links against the game.
            i += 1
            continue
        if arg == "-isystem":
            # A compile flag (CMAKE_CXX_FLAGS reaches the link too); nothing for the linker.
            i += 2
            continue
        if arg == "-o":
            link_command += ["-o", "{output}"]
            i += 2
            continue
        if arg.endswith("reliberty.cpp.o") or arg.endswith("reliberty.cpp.obj"):
            i += 1
            continue
        if os.path.basename(arg) in ("libreliberty_recomp.a", "reliberty_recomp.lib"):
            link_command.append("{objects}")
            i += 1
            continue
        if arg.endswith(".a") or arg.endswith(".lib"):
            path = os.path.normpath(arg if os.path.isabs(arg) else os.path.join(build, arg))
            if not path.startswith(build):
                fail(f"archive outside the build tree in the link command: {arg}")
            per_game = os.path.dirname(path) == game_dir
            name = os.path.join("lib", game if per_game else "", os.path.basename(path))
            if libraries.setdefault(name, path) != path:
                fail(f"two archives named {name}")
            link_command.append("{bundle}/lib/" + ("{game}/" if per_game else "") + os.path.basename(path))
            i += 1
            continue
        if os.path.isabs(arg) and ".so" in os.path.basename(arg):
            # A system library by path (CMake's find_package): by name, so the player's own copy is used.
            name = os.path.basename(arg)
            link_command.append("-l" + name[3:name.index(".so")])
            i += 1
            continue
        if src in arg or build in arg:
            fail(f"build-tree path in the link command: {arg}")
        link_command.append(arg)
        i += 1
    if "{objects}" not in link_command:
        fail("reliberty_recomp is not in the link command")
    if not any("{game}" in arg for arg in link_command):
        fail(f"{game}'s own library is not in the link command")
    return link_command


link_args = link_arguments(args.game[0])
link_command = link_template(args.game[0], link_args)
for game in args.game[1:]:
    if link_template(game, link_arguments(game)) != link_command:
        fail(f"{game} does not link like {args.game[0]}: the manifest has one link command for all games")
for name, path in libraries.items():
    copy(path, name)

# --- Toolchain and sysroot.
if toolchain and windows:
    windows_toolchain = os.path.abspath(args.windows_toolchain or fail("a Windows bundle needs --windows-toolchain"))
    shipped = set()
    # clang (the wrapper sets the target and calls clang-23), lld, the DLLs they load, and the
    # target's configuration (-rtlib, -stdlib, -fuse-ld).
    for name in ("clang-23.exe", "x86_64-w64-mingw32-clang++.exe", "x86_64-w64-mingw32-clang.exe", "ld.lld.exe",
                 "libLLVM-23.dll", "libclang-cpp.dll", "libc++.dll", "libunwind.dll",
                 "mingw32-common.cfg", "x86_64-w64-windows-gnu.cfg", "x86_64-pc-windows-gnu.cfg"):
        shipped.add("bin/" + name)

    def ship_tree(relative):
        for root, _, files in os.walk(os.path.join(windows_toolchain, relative)):
            for name in files:
                shipped.add(os.path.relpath(os.path.join(root, name), windows_toolchain))

    ship_tree("lib/clang/23/include")
    ship_tree("x86_64-w64-mingw32/lib")
    shipped.add("lib/clang/23/lib/windows/libclang_rt.builtins-x86_64.a")
    shipped.add("LICENSE.TXT")

    # Headers: what the generated code's includes pull in (the Linux-hosted toolchain's headers
    # are the same files at the same places).
    work = os.path.join(build, "bundle-sysroot")
    os.makedirs(work, exist_ok=True)
    probe_source = os.path.join(work, "includes.cpp")
    open(probe_source, "w").write('#include <ppc/ppc_context.h>\n#include <shader/shader_cache.h>\n#include <cmath>\n')
    flags = [a for a in compile_command[1:] if a not in ("-c", "{source}", "-o", "{object}")]
    flags = [a.replace("{gen}", os.path.join(build, "src/games", args.game[0])).replace("{bundle}", out) for a in flags]
    deps = subprocess.run(compile_args[:1] + flags + ["-M", probe_source], check=True, capture_output=True, text=True).stdout
    headers = 0
    for token in deps.replace("\\\n", " ").split():
        path = os.path.normpath(token)
        if path.startswith(toolchain + "/") and not path.startswith(toolchain + "/lib/clang/"):
            relative = os.path.relpath(path, toolchain)
            # The Linux-hosted release reaches the shared headers through
            # x86_64-w64-mingw32/include -> generic-w64-mingw32/include; the Windows one has
            # them in include/.
            for prefix in ("x86_64-w64-mingw32/include/", "generic-w64-mingw32/include/"):
                if relative.startswith(prefix):
                    relative = "include/" + relative[len(prefix):]
            shipped.add(relative)
            headers += 1
    if headers == 0:
        fail("the generated code's includes listed no toolchain headers:\n" + deps[-2000:])

    for relative in sorted(shipped):
        source = os.path.join(windows_toolchain, relative)
        if not os.path.isfile(source):
            fail(f"not in the Windows-hosted toolchain: {relative}")
        copy(source, os.path.join("toolchain", relative))
    print(f"make_bundle.py: Windows toolchain: {len(shipped)} files ({headers} headers)")
elif toolchain:
    shipped_toolchain = os.path.abspath(args.ship_toolchain) if args.ship_toolchain else toolchain
    for name in ("clang-23", "lld", "llvm-ar"):
        copy(os.path.join(shipped_toolchain, "bin", name), os.path.join("toolchain/bin", name))
    for link, target in (("clang", "clang-23"), ("clang++", "clang-23"), ("ld.lld", "lld")):
        os.symlink(target, os.path.join(out, "toolchain/bin", link))
    for name in ("libLLVM.so.23.1", "libclang-cpp.so.23.1"):
        copy(os.path.join(shipped_toolchain, "lib", name), os.path.join("toolchain/lib", name))
    resource = os.path.join(toolchain, "lib/clang/23/include")
    for root, _, files in os.walk(resource):
        for name in files:
            path = os.path.join(root, name)
            copy(path, os.path.join("toolchain/lib/clang/23/include", os.path.relpath(path, resource)))

    system = set()
    work = os.path.join(build, "bundle-sysroot")
    os.makedirs(work, exist_ok=True)

    # Headers: what the generated code's includes pull in, with the generated code's flags.
    probe_source = os.path.join(work, "includes.cpp")
    open(probe_source, "w").write('#include <ppc/ppc_context.h>\n#include <shader/shader_cache.h>\n#include <cmath>\n')
    flags = [a for a in compile_command[2:] if a not in ("-c", "{source}", "-o", "{object}")]
    # The engine's <ppc/...> headers stand in for the generated ones (the same includes).
    flags = [a.replace("{gen}", os.path.join(build, "src/games", args.game[0])).replace("{bundle}", out) for a in flags if not a.startswith("--sysroot")]
    deps = subprocess.run(compile_args[:1] + flags + ["-M", probe_source], check=True, capture_output=True, text=True).stdout
    for token in deps.replace("\\\n", " ").split():
        if token.startswith(("/usr/", "/lib")):
            system.add(token)

    # Libraries, linker scripts and startup files: what lld opens for the engine's link (--verbose
    # prints each; unresolved guest functions are ignored: the generated code is not there).
    trace_command = [a for a in link_args]
    trace_command[trace_command.index("-o") + 1] = os.path.join(work, "trace-probe")
    trace_command = [a for a in trace_command
                     if os.path.basename(a) not in ("libreliberty_recomp.a", "reliberty.cpp.o")]
    trace_command += ["-Wl,--verbose", "-Wl,--unresolved-symbols=ignore-all", "-Wl,--noinhibit-exec"]
    trace = subprocess.run(trace_command, cwd=build, capture_output=True, text=True)
    for line in (trace.stdout + trace.stderr).splitlines():
        path = line.split("ld.lld: ", 1)[-1].strip() if line.startswith("ld.lld: ") else ""
        if path.startswith(("/usr/", "/lib")) and os.path.isfile(path):
            system.add(os.path.normpath(path))
    if not any(os.path.basename(p) == "libc.so" for p in system):
        fail("the link trace did not list libc.so:\n" + trace.stdout[-2000:] + trace.stderr[-2000:])

    # clang looks for GCC's installation (C++ headers, startup files) by its crtbegin*.o.
    target = [a for a in compile_args if a.startswith("--target=")]
    gcc = subprocess.run(compile_args[:1] + target + ["-print-libgcc-file-name"], check=True, capture_output=True, text=True).stdout.strip()
    gcc_dir = os.path.dirname(gcc)
    for name in os.listdir(gcc_dir):
        if name.startswith("crt") and name.endswith(".o"):
            system.add(os.path.join(gcc_dir, name))

    for path in sorted(system):
        copy(os.path.realpath(path), os.path.join("sysroot", path.lstrip("/")))
    print(f"make_bundle.py: sysroot: {len(system)} files")

# --- Tools and each game's recomp configuration, with the ppc_config.h its library was compiled
# against (the ABI check).
host_bin = os.path.abspath(args.host_bin)
exe = ".exe" if windows else ""
for tool in ("XenonRecomp", "XenosRecomp", "xex_tool"):
    copy(os.path.join(host_bin, tool + exe), os.path.join("tools", tool + exe))
# reliberty-builder is the window, reliberty-builder-cli the command line (issue #92).
for tool in ("reliberty-builder", "reliberty-builder-cli"):
    copy(os.path.join(host_bin, tool + exe), tool + exe)
dxc = os.path.abspath(args.dxc)
if windows:
    # Next to XenosRecomp.exe, where Windows looks for the DLLs it imports.
    for name in ("dxcompiler.dll", "dxil.dll"):
        copy(os.path.join(dxc, "bin/x64", name), os.path.join("tools", name))
else:
    for name in ("libdxcompiler.so", "libdxil.so"):
        copy(os.path.join(dxc, "lib/x64", name), os.path.join("tools/lib", name))
# The launcher, ready to run: no game code in it.
copy(os.path.join(build, "src/reliberty" + exe), os.path.join("launcher", "reliberty" + exe))
subprocess.run([args.strip, "--strip-debug", os.path.join(out, "launcher", "reliberty" + exe)], check=True)
games = []
for game in args.game:
    config = os.path.join(src, "recomp/config", game)
    with open(os.path.join(config, "game.toml"), "rb") as file:
        games.append({"id": game, **tomllib.load(file)})
    for name in ("recomp.toml", "switch_tables.toml", "ppc_config.h"):
        copy(os.path.join(config, name), os.path.join("recomp", game, name))
copy(os.path.join(src, "tools/XenonRecomp/XenonUtils/ppc_context.h"), "recomp/ppc_context.h")
copy(os.path.join(src, "tools/XenosRecomp/XenosRecomp/shader_common.h"), "recomp/shader_common.h")

# The release's tag in CI (RELIBERTY_VERSION, e.g. v0.1.0), otherwise the commit.
commit = os.environ.get("RELIBERTY_VERSION", "")
if not commit:
    commit = subprocess.run(["git", "-C", src, "describe", "--always"], capture_output=True, text=True).stdout.strip()
    # The build's own patches leave the submodules modified (tools/patches/apply.sh): not "dirty".
    if subprocess.run(["git", "-C", src, "diff", "--quiet", "--ignore-submodules", "HEAD"]).returncode == 1:
        commit += "-dirty"


def toml_array(items):
    return "[\n" + "".join(f"    {json.dumps(item)},\n" for item in items) + "]"


def game_entry(game):
    lines = ["[[game]]"] + [f"{key} = {json.dumps(value)}" for key, value in game.items()]
    return "\n".join(lines)


game_entries = "\n\n".join(game_entry(game) for game in games)
manifest = f"""# reliberty engine bundle (tools/build/make_bundle.py). Paths are relative to this folder.
[bundle]
preset = {json.dumps(args.preset)}
commit = {json.dumps(commit)}

{game_entries}

[compile]
command = {toml_array(compile_command)}

[link]
output = {json.dumps("reliberty-{game}" + exe)}
command = {toml_array(link_command)}

[files]
xenon_recomp = "tools/XenonRecomp{exe}"
xenos_recomp = "tools/XenosRecomp{exe}"
xex_tool = "tools/xex_tool{exe}"
tool_libraries = "{'tools' if windows else 'tools/lib'}"
recomp_config = "recomp/{{game}}/recomp.toml"
switch_tables = "recomp/{{game}}/switch_tables.toml"
context_template = "recomp/ppc_context.h"
shader_common = "recomp/shader_common.h"
ppc_config = "recomp/{{game}}/ppc_config.h"
launcher = "launcher/reliberty{exe}"
"""
open(os.path.join(out, "manifest.toml"), "w").write(manifest)

size = sum(os.path.getsize(os.path.join(root, name)) for root, _, files in os.walk(out) for name in files)
print(f"make_bundle.py: {out} ({size / 1e6:.0f} MB, {len(libraries)} archives)")

if args.archive:
    # One folder inside, named like the archive without the commit; tar keeps the toolchain's links
    # and the tools' executable bits, which zip does not (Windows needs neither).
    name = "reliberty-builder-" + args.preset.rsplit("-", 1)[0]
    base = os.path.join(os.path.dirname(out), f"{name}-{commit}")
    for old in os.listdir(os.path.dirname(out)):
        if old.startswith("reliberty-builder-") and old.endswith((".zip", ".tar.gz")):
            os.remove(os.path.join(os.path.dirname(out), old))
    if windows:
        with zipfile.ZipFile(base + ".zip", "w", zipfile.ZIP_DEFLATED) as archive:
            for root, _, files in os.walk(out):
                for file in files:
                    path = os.path.join(root, file)
                    archive.write(path, os.path.join(name, os.path.relpath(path, out)))
        base += ".zip"
    else:
        with tarfile.open(base + ".tar.gz", "w:gz") as archive:
            archive.add(out, name)
        base += ".tar.gz"
    print(f"make_bundle.py: {base} ({os.path.getsize(base) / 1e6:.0f} MB)")
