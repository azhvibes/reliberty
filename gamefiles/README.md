# gamefiles/

Put your own copy of **Grand Theft Auto IV for Xbox 360** here: the contents of the game disc,
unmodified. reliberty contains no game code or data; the build recompiles the game from these files
and the game reads its data from them at run time.

```
gamefiles/
  default.xex
  audio.rpf
  common.rpf
  xbox360.rpf
  common/
  xbox360/
```

Get them by extracting the disc image (ISO) of a copy you own, e.g. with `extract-xiso`.
`$SystemUpdate/` from the disc is not needed.

## Several games

Each supported game has a name of its own, used for its folder and its executable:

| Game | Game files | Executable |
|---|---|---|
| Grand Theft Auto IV (US) | `gamefiles-gta4-us/` | `reliberty-gta4-us` |
| Grand Theft Auto: Episodes from Liberty City (US), experimental | `gamefiles-eflc-us/` | `reliberty-eflc-us` |

Put them next to this folder to build both. This folder, without a game in its name, works for
either game, one at a time.

## Where a game looks

The first of these that holds the game's `default.xex`:

1. the folder in `--gamefiles <folder>` or `$RELIBERTY_GAMEFILES`; another game there is an error
2. next to the executable: `gamefiles-<game>/`, then `gamefiles/`
3. in `~/.local/share/reliberty/` (`$XDG_DATA_HOME/reliberty/`; Windows `%LOCALAPPDATA%\reliberty\`):
   `gamefiles-<game>/`, then `gamefiles/`

A `gamefiles/` with another game is skipped; the log says so.

Everything in these folders except this README is ignored by git. Never commit or share game files,
or anything built from them: the `build/` folder and the `reliberty-*` executables contain code
recompiled from your `default.xex`.
