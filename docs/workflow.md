# Development workflow

Work happens on branches and reaches `main` through pull requests on GitHub
([azhvibes/reliberty](https://github.com/azhvibes/reliberty)). The maintainer merges; contributors
and agents never push to `main` and never merge.

## Read first

1. This file.
2. [`building.md`](building.md): toolchain, presets, the generated code.
3. [`debugging.md`](debugging.md): debug switches, live triggers, captures, frame dumps.
4. [`../test/README.md`](../test/README.md): headless runs and input replays.
5. The parts of [`engine-notes.md`](engine-notes.md) that touch your issue (search it for the
   subsystem: shadows, EDRAM, resolves, menu, input, ...). It records what was found and why the
   code looks the way it does.

## Starting an issue

Issues carry a suggested order and a complexity label; their bodies list the relevant files and
dependencies on other issues. Read the issue and its discussion on GitHub (or
`gh issue view <n> --comments`), then branch from an up-to-date `main`: in your fork if you are
not a maintainer, in the repository itself if you are.

```sh
git fetch origin
git switch -c fix/<n>-<short-slug> origin/main    # feat/<n>-... for features
```

## While working

- Commit as often as useful on your branch and push it (`git push -u origin <branch>`).
- Open the PR early and keep pushing to it, with `Refs #<n>` in its description. Don't use
  `Closes`, `Fixes` or `Resolves #<n>` in PRs or commits: merging must not close the issue, the
  maintainer closes issues.

  ```sh
  gh pr create --base main --title "<title>" --body "Refs #<n>

  <what and why>"
  ```

- Post findings and test results as comments on the issue or the PR
  (`gh issue comment <n>`, `gh pr comment <n>`).
- Durable findings (causes, game internals, debug recipes) also go into `docs/engine-notes.md`
  or `docs/debugging.md` within the PR.
- Changes to submodules are kept as patches in `tools/patches/`: edit the submodule, then
  `git -C tools/<sub> diff > tools/patches/<sub>.patch`. The superproject pins the commit the
  patch is made against; when bumping a submodule, check out the new commit, regenerate the
  patch and commit the gitlink and the patch together. The build uses the pinned commit (a
  clean checkout on another commit, e.g. after `git submodule update --remote`, is restored to
  it), refreshes a checkout that still carries an older committed version of the patch, and
  stops on any other local changes or a stale patch.
- Never commit game data or binaries; the repository must stay publishable.

## Testing

- Test builds are made from the PR branch; nothing needs to be merged to test.
- Build: `tools/build/build.sh linux-x64-dev` (see `building.md`).
- Run the regression replays that touch your change (`test/replays`, `test/desktop/run-headless.sh`),
  plus a replay that reproduces the issue if you can make one (add it to `test/replays`).
- Report what was tested and with which commit in the PR.
