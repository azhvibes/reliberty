# Episodes from Liberty City

Experimental. The Xbox 360 disc "Grand Theft Auto: Episodes from Liberty City" (The Lost and Damned
and The Ballad of Gay Tony) runs on the same engine code as GTA IV, compiled a second time.

## One executable per game

EFLC's `default.xex` is a later build of the same engine: the same functions at other addresses
(image 0x82000000 + 0x12F8000, code from 0x82140000). The two address ranges overlap and the
recompiled functions are named by address, so one executable cannot hold both games. The supported
version is `eflc-us`:

```sh
RELIBERTY_GAMEFILES=<EFLC disc contents> tools/build/build.sh linux-x64-dev   # dist/reliberty-eflc-us
```

or put the files into `gamefiles-eflc-us/`; reliberty-builder takes them as well. See
[building.md](building.md#supported-games). The disc is marked region-free; `us` is from the
executable's own name, `default_us.exe`.

## What is specific to EFLC

| What | Where |
|---|---|
| Recompiler settings: function boundaries, mid-function hooks, switch tables | `recomp/config/eflc-us/`: `recomp.toml`, `switch_tables.toml`, `ppc_config.h` |
| Addresses the engine uses, GTA IV -> EFLC | `recomp/config/eflc-us/addresses.txt` |
| Struct layouts that changed | `src/patches/gta4_lod_pool.h`, `PlayerDriving` in `src/patches/gta4_controls.cpp` |
| Kernel functions only EFLC imports (SHA-1, Marketplace UI, ...) | `src/kernel/crypt.cpp`, `src/kernel/imports.cpp` |
| Saves in `save-eflc/`, in-game options in `profile_settings-eflc.bin` | `src/hooks/game_info.cpp` |
| Pause menu and texts of each episode (`DLC1/DLC.rpf`, `DLC2/DLC.rpf`) | `src/kernel/io/rpf_overlay.cpp` |

Everything else in `src/` is shared: most of it is compiled once for both games, `src/hooks/` and
`src/patches/` once for each ([building.md](building.md#the-engines-libraries)). Those two name GTA
IV's addresses only. For EFLC
`tools/build/engine_ppc_headers.cmake` translates them:

- `sub_XXXXXXXX` (hooks and calls) through generated `#define`s;
- data addresses and return addresses through `GuestAddress(0x...)`, a `consteval` lookup that does
  not compile when the table lacks the address. For GTA IV it returns its argument.

**New code that uses a guest address must write it as `GuestAddress(0x...)`** and needs a line in
`addresses.txt`; a bare literal compiles for EFLC and reads the wrong place.
A `sub_` that the table does not have becomes `unmapped_sub_...`: those are hooks of functions that
do not exist in GTA IV's recompiled code either, and some would replace an unrelated EFLC function.

## Finding addresses

The table was made by matching the two executables function by function. The last column of
`addresses.txt` says how sure a match is:

- `strict`: identical instructions, except for branch targets and addresses in the image;
- `loose`: the same opcodes and registers, but struct offsets and constants were not compared, so
  the layout may have changed;
- `near<x>`: next to a matched function and similar to that degree (0-1);
- `call<x>/<n>`: called from the same place in `n` matched functions, similar to that degree.

For data and return addresses, `refs <n>/<m>` means `n` of `m` references in matched functions agree,
`exact` a return address inside a function of the same instructions, and `after <address>` one found
as the instruction after the matching call.

Compare functions below `strict` side by side before trusting their struct offsets.

## Layout changes found

| Struct | GTA IV | EFLC |
|---|---|---|
| LOD node pool, free indices | stack at +116 | ring at +116, head +120, tail +124 |
| LOD manager, entries used / capacity / slots | +130 / +128 / +132 | +138 / +136 / +140 |
| Player info: ped | +1384 | +1400 |
| Ped: flags / vehicle | +568 / +2656 | +572 / +2688 |

The mouse is captured while the game shows its world, which does not depend on a loaded save: a new game
has none.

The pause menu's screen numbers are the same as in GTA IV (name table at `0x820B83A4`; the exit screen
is 27). They are not the order of the screens in the episodes' `frontend_menus.xml`, which list more
of them: "Exit to Linux" compared with that order at first, and only left a black screen.

Unchanged: `CControl` (action values, pad index), the follow, aim and first-person cameras' heading
and pitch, vehicle +3904 (driver), entity +46 (model index).

The pool change hung The Lost and Damned on its first loading screen: the guard against a repeated
release (issue #21 in `engine-notes.md`) read the ring as a stack, took valid releases for repeats
and dropped them.

## Disc layout

`common.rpf`, `xbox360.rpf` and `audio.rpf` as in GTA IV, plus `DLC1/` (The Lost and Damned) and
`DLC2/` (The Ballad of Gay Tony), each with a `DLC.rpf` (`setup2.xml`, `content.dat`, its menus and
texts) and loose files in `DLC/`. `update/` holds files that replace those in the archives; the
game asks for `update:\...` first and falls back to `game:\update\...`. The archive key is GTA IV's.
Shaders are in `common.rpf` and in `update/shaders/fxl_final`; the build takes both.

The disc has GTA IV's title ID (545407F2); the media ID in `default.xex`'s header tells them apart.

## Starting an episode

`--episode tlad` or `--episode tbogt` (also `1`, `2`) starts an episode without the selection screen; the
launcher uses it for its two entries. The selection is a state of the start-up state machine
`sub_82142260` (state in r29, its loop at `0x821422D0`): state 3 shows the screen and stores the choice,
state 4 loads the newest save of that episode (`sub_82A93154`), or starts a new game when it has none. A
hook at `0x82142390` stores the choice itself and goes on with state 4, once: after "New game" or a
failed load the screen comes up as on the console (`src/patches/eflc_episode.cpp`).

`sub_82141F50(episode)` runs when an episode starts, new or from a save. From there PC settings takes the
episode's own settings (`config-tlad-us.toml`, `config-tbogt-us.toml`) and colours.

Saves of both are together in `save-eflc/`; their names begin with `TLAD` or `TBoGT`.

## Testing without a save

A new game starts from the episode selection. With the debug switches of `debugging.md`:

```sh
RELIBERTY_NEW_GAME=1 RELIBERTY_AUTOPAD="8,8.2,A;11,11.2,A;14,14.2,A"                      # The Lost and Damned
RELIBERTY_NEW_GAME=1 RELIBERTY_AUTOPAD="8,8.2,RIGHT;9.5,9.7,A;12.5,12.7,A;15.5,15.7,A"    # The Ballad of Gay Tony
```

More `A` presses skip the opening cutscenes; both are playable about 30 s after the start.
