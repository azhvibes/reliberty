# The launcher

`reliberty` (`reliberty.exe`) in the install folder starts the games beside it. One tab per game
(LB / RB, or Q / E), with Start, PC settings and Exit, and the game's loading screen painting beside
them. It opens on the game played last.

- **Which games.** Every `reliberty-(gta4|eflc)-(us|eu|jp)` executable in its folder.
  Episodes from Liberty City gives two tabs, The Lost and Damned and The Ballad of Gay Tony, started
  with `--episode tlad` and `--episode tbogt`. The same game in two regions gives two tabs with the
  region behind the name.
- **One game** starts at once, without the launcher's window. PC settings > General > **Show launcher**
  (`[Launcher] ShowLauncher = "Always"`) shows the launcher then too, and so does `--launcher`.
- **Options.** The launcher passes its own command line on to the game
  (`reliberty --skip-intro`).
- **Without the launcher.** Each game's executable starts by itself as before. Episodes from Liberty
  City asks for the episode then.

## PC settings

The launcher and the games have the same menu (`src/ui/settings_menu.cpp`). Settings are shared by all
games until **Only this game** (Y, Tab) is chosen for one: from then on that game has a value of its
own. The shared values are in `config.toml`, a game's own ones in `config-<game>.toml` beside it, where
`<game>` is `gta4-us`, `tlad-us` or `tbogt-us`; the file has only those settings and goes away with the
last one. What belongs to the launcher or the menus themselves is always shared.

## How it is made

| | |
|---|---|
| `src/launcher/main.cpp` | the window (SDL_Renderer), its input and drawing |
| `src/launcher/games.cpp` | finds and starts the games |
| `src/launcher/art.cpp` | reads the paintings from the player's game files |
| `src/ui/menu_kit.cpp` | what both menus are drawn with: fonts, sizes, key hints, input |
| `src/ui/settings_menu.cpp` | PC settings; `SettingsMenu::Host` is what differs in the game (`src/ui/settings_host.cpp`) and the launcher |
| `src/user/played_game.cpp` | names and accent colours |

- It is linked with `libreliberty.a` but none of the games' libraries, so it has no recompiled code and
  releases ship it built. The archive is linked the ordinary way: a reference to something only a
  game has does not link.
- On Linux the game replaces the launcher's process. On Windows the launcher waits for it, hidden, so
  that whatever started it (Steam, a script) sees the game's end and exit code.
- `--crash-report <folder>` shows that a game crashed and where its report is (`debugging.md` "Logs and
  crash reports"). The games' crash handler (Linux) or the waiting launcher (Windows) starts it.
- Both menus use only an ImGui draw list's vertices, no callbacks and no shaders of their own: the game
  draws them with Vulkan, the launcher with whatever SDL finds.
- The menus are designed for 1920x1080, drawn at 90 % of that and scaled to the window; **Menu size**
  (100 % is that size) enlarges them, and
  below 900 design units of height the header line goes and the rows get closer.

## The paintings

They are read when the launcher starts, in a thread, and never stored. The launcher fades in as a whole
once the selected game's one is there (after half a second or so, 2 s at most): `textures/loadingscreens.xtd`
in `xbox360.rpf` (GTA IV), `xbox360/textures/loadingscreens.xtd` in `DLC1/DLC.rpf` and `DLC2/DLC.rpf`
(the episodes). Without them the launcher works the same, with nothing beside the menu.

An entry is an RSC05 resource: 20 bytes (`RSC\x05`, type, flags, `0F F5 12 F1`, big-endian size), then
an XMemCompress stream (LZX, 128 KB window; blocks headed by their big-endian size, or by `FF`,
unpacked size, size). The flags give the sizes of its two parts, structure (`(f & 0x7FF) << (((f >> 11) & 15) + 8)`) and
pixels (`((f >> 15) & 0x7FF) << (((f >> 26) & 15) + 8)`). The structure is a texture dictionary: count at
+0x1C, table at +0x18 of textures with the name at +0x14, the D3D texture at +0x18 (Xenos fetch constant
at +0x1C) and the size at +0x1C / +0x1E. The pictures are 1024x1024, stretched to 16:9: per scene one
opaque painting (DXT1) and one or two people cut out in front (DXT5).

## Testing

```sh
GAME=launcher SIZE=1920x1080 SCREEN=1 PRESHOT="sleep 3; test/desktop/screen.sh build/launcher.png" \
    test/desktop/run-headless.sh 0 build/unused.ppm
```

runs the launcher headless with the games that are built; see `INSTALLED` in the script for other sets.
The live file `launcher` (dev builds, `debugging.md`) presses keys in it.
