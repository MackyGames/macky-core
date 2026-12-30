# Contributing to macky-core

Thanks for helping. You do not need to be an expert; reviewing and testing on your Mac is as useful as writing code. Write issues, commits and pull requests in English (it does not have to be perfect).

## Pick something to do

1. Browse the [open issues](https://github.com/MackyGames/macky-core/issues) or the [Project board](https://github.com/orgs/MackyGames/projects/2). Each task is a sub-issue of an epic.
2. Comment on the issue to say you are taking it, or open a new one describing what you found or want to try.
3. Before reporting a failure, search [docs/sintomas.md](docs/sintomas.md): it may already be known.

Useful starting points: [README.md](README.md), [AGENTS.md](AGENTS.md) (code layout and rules), [tools/README.md](tools/README.md).

## Set up

```bash
tools/prepare.sh        # lists what is missing; changes nothing
cmake -B build
cmake --build build
```

You need a Mac with Apple Silicon, macOS 26+, Apple's Command Line Tools and `brew install cmake ninja sdl2 pkg-config`.

## Branches and commits

- Never work on `main`. Make a branch named `type/short-description`, for example `fix/window-focus` or `feat/dsound-3d`. One thing per branch.
- Commits follow [Conventional Commits](https://www.conventionalcommits.org/): `feat:`, `fix:`, `perf:`, `docs:`, `test:`, `refactor:`, `chore:`, `ci:`, `build:`. Add a scope when it helps: `fix(gpu): ...`. A commit without a type is lost from the release notes.
- Use `!` or a `BREAKING CHANGE:` footer only when a game must change its code or translate its executable again (public headers, `ModuleAbiVersion`, launcher contract).
- Do not edit the version or `CHANGELOG.md`: release-please does it.

## Test before you open a PR

```bash
tools/macky test                                   # or: ctest --test-dir build --output-on-failure
```

If you touched GPU code, also run:

```bash
MTL_DEBUG_LAYER=1 ctest --test-dir build --output-on-failure   # zero validation errors
MACKY_GPU_LEGACY=1 ctest --test-dir build --output-on-failure  # Metal 3 path, for comparison
```

Other rules:

- Every new test executable in `CMakeLists.txt` compiles with `-UNDEBUG`, so `assert()` works in Release.
- A change to the MSL that `d3d9_shader_translator.cpp` emits bumps `kTranslatorVersion`; a change to `macky::ir` bumps `kIrVersion`.
- A new user-facing text is a `macky::L("macky.<area>.<name>")` key added to **all** `locale/*.strings`; run `ctest -R locale`.
- If you optimize, measure before and after (see [docs/medicion.md](docs/medicion.md)).
- Say clearly what you tested: `ctest` or headless GPU is not the same as running the game in its `.app`.

## Pull request checklist

- [ ] Branch is `type/short-description` and does one thing.
- [ ] Commits use Conventional Commits.
- [ ] `tools/macky test` is green (and the GPU runs above, if you touched GPU).
- [ ] The PR says what you tested and on which Mac and macOS version.
- [ ] Reusable symptoms you found have a row in `docs/sintomas.md`.
- [ ] Docs updated if behavior or a command changed.
- [ ] Nothing from the list below is included.

PRs reach `main` only when a maintainer merges them.

## Never commit

- Game files, cracks, serial numbers, or anything taken from a game.
- Translated modules or built binaries (`.dylib`, `.app`, `.dmg`). Only metadata (hashes, offsets, edges) may enter the repo.
- Secrets: keys, tokens, R2 or Cloudflare credentials, `.env` files.
- Logs with personal data (paths, IPs, MAC addresses, usernames).

## License

By contributing you agree your code is released under the [MIT license](LICENSE).
