"""macky new: creates <game>-mac with the base files of "New game" (../AGENTS.md). Does not run git init."""
import datetime
import os
import re

from . import common

HELP = "Creates <game>-mac with PLAN.md (with its first tasks), README.md, LICENSE (MIT), .gitignore, AGENTS.md, CLAUDE.md, docs/analisis.md, guiones/ and the repo kit in .github/ (no git init)."
ALIASES = ("nuevo",)
FLAG_ALIASES = {"--destino": "--dest", "--titulo": "--title"}


def configure(p):
    p.add_argument("game", help="game name (e.g. 'tarzan' or 'tarzan-mac'); only letters, digits and hyphens")
    p.add_argument("--dest", metavar="FOLDER", help="folder where <game>-mac is created (defaults to the org's MackyGames/ folder)")
    p.add_argument("--title", help="readable name for the texts (defaults to the name)")


def org_folder():
    """First ancestor of this repo that has AGENTS.md and macky-core/ next to it (the MackyGames/ folder)."""
    d = common.repo_root()
    while True:
        parent = os.path.dirname(d)
        if parent == d:
            return None
        d = parent
        if os.path.isfile(os.path.join(d, "AGENTS.md")) and os.path.isdir(os.path.join(d, "macky-core")):
            return d


def template(name, **values):
    """Reads tools/templates/<name> and replaces each {key} with its value (other braces stay as they are)."""
    with open(os.path.join(common.repo_root(), "tools", "templates", name), encoding="utf-8") as f:
        txt = f.read()
    for k, v in values.items():
        txt = txt.replace("{%s}" % k, v)
    return txt


PLAN = """# {repo} — Plan

Native macOS port for Apple Silicon of *{title}*, from the user's legal copy.

## Goal

Ship a `{title}.app` that plays exactly like the original. To be filled in after Phase 0.

## Phases

0. **Analysis of the original** (`docs/analisis.md`, from `../macky-core/docs/plantilla-analisis.md`). No code or stack before it is done.
1. **Every dependency has an owner.** Each dependency found in the analysis ends up in the `PLAN.md` of `macky-core`, `steam-bridge` or `xbox-bridge`, or stays as an open decision in `AGENTS.md`.
2. To be defined from what the analysis finds.

## Ecosystem dependencies

To be filled in during Phase 0.

## First tasks

The board is GitHub Projects (org `AGENTS.md`, *The board is GitHub Projects*). Create the private repo `MackyGames/{repo}` and its Project with the same name, a "Phase 0" epic and these tasks as its sub-issues; then delete them from here.

- [ ] Phase 0: fill `docs/analisis.md` with evidence (`../macky-core/tools/macky analyze <exe> --output docs/analisis.md` gives the first draft).
- [ ] Step 4 of *New game*: give every dependency an owner (`../macky-core/tools/macky gaps <exe>`).
- [ ] Read `../macky-core/docs/sintomas.md` before writing code.
- [ ] Add the game to the org `README.md`.
- [ ] Hook up the test script once the game draws: hooks and steps in `../macky-core/docs/guion.md` ("Template for another game" section); measure the coordinates and complete `guiones/arranque.txt`.
"""


AGENTS = """# {repo}

Read the org rules in `../AGENTS.md` and the symptom index in `../macky-core/docs/sintomas.md` first.

@../AGENTS.md

## Status

Phase 0 pending ([docs/analisis.md](docs/analisis.md)). Plan in [PLAN.md](PLAN.md), pending work in the GitHub Project `{repo}` (MackyGames org).

- **Game:** *{title}*. Edition, store and version to be confirmed.
- **Behavior reference:** the original executable ([main rule](../AGENTS.md#main-rule-fidelity-to-the-original)).

## How to run it

Pending.

## Findings

Facts that only matter for this game. Anything another port can use goes to `../macky-core/docs/sintomas.md`.

## Open

Open decisions and dependencies without an owner (step 4 of *New game*).
"""


SCRIPTS_README = """# {title} test scripts

A script is a text file the game runs by itself, step by step (wait, click, key, capture, quit), leaving one `MACKY_GUION paso N ok|fallo` line per step in the log (`step N ok|fail` once the runtime logs in English). Format, hooks and how to wire it up: `../macky-core/docs/guion.md` ("Template for another game" section). Full example: `../sims2-mac/guiones/`.

```bash
../macky-core/tools/macky run build/<App>.app --env MACKY_GUION=$PWD/guiones/arranque.txt --until "MACKY_GUION (fin|end)" --fail "MACKY_GUION .* (fallo|fail)" --max 300
```

- Captures go to `/tmp/macky_guion/` (`--env MACKY_GUION_SALIDA=<folder>` to change it); never into the repo.
- `clic` coordinates are the game's (back buffer), not the Mac window's: note at the top of each script the size they were measured for.
- Prefer `esperar_log`, `esperar_estado` or `esperar_draws` over `esperar Ns`: blind timing breaks when load times change.

| Script | What it tests |
|---|---|
| `arranque.txt` | Starts, waits for the first frame that draws, captures it and quits |
"""

STARTUP_SCRIPT = """# Starts {title}, waits for the first frame that draws, captures it and quits. See guiones/README.md.
# Coordinates measured for a window of: (to be measured)

tope 120s
esperar 1 cuadros            # first Present that drew something
esperar 60 cuadros           # let it settle
captura {name}_arranque.png
# clic <x> <y>               # next key screen of the game
# esperar_draws 500 120s     # a heavy scene already on screen
# captura {name}_escena.png
salir
"""


def run(args):
    name = args.game.strip().lower()
    if name.endswith("-mac"):
        name = name[:-4]
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", name):
        print("invalid name '%s': use lowercase letters, digits and hyphens (no spaces or paths)" % args.game)
        return 2
    repo = name + "-mac"
    dest = common.expand(args.dest) if args.dest else org_folder()
    if not dest:
        print("could not find the MackyGames/ folder (AGENTS.md + macky-core/); pass --dest")
        return 2
    if not os.path.isdir(dest):
        print("destination folder does not exist: %s" % dest)
        return 2
    path = os.path.join(dest, repo)
    if os.path.lexists(path):
        print("%s already exists; left untouched" % path)
        return 1
    analysis_path = os.path.join(common.repo_root(), "docs", "plantilla-analisis.md")
    if not os.path.isfile(analysis_path):
        print("missing %s" % analysis_path)
        return 2
    title = args.title or name
    with open(analysis_path, encoding="utf-8") as f:
        analysis = f.read()
    files = {
        "PLAN.md": PLAN.format(repo=repo, title=title),
        ".gitignore": template("gitignore-game"),
        "README.md": template("README-game.md", title=title),
        "LICENSE": template("LICENSE", year=str(datetime.date.today().year)),
        "AGENTS.md": AGENTS.format(repo=repo, title=title),
        "CLAUDE.md": "@AGENTS.md\n",
        os.path.join("docs", "analisis.md"): analysis,
        os.path.join("guiones", "README.md"): SCRIPTS_README.format(title=title),
        os.path.join("guiones", "arranque.txt"): STARTUP_SCRIPT.format(title=title, name=name.replace("-", "_")),
    }
    # Repo kit (.github/: issue forms, PR template, CI callers): the same files `macky repos sync` writes.
    from . import repos
    try:
        core_ref = repos.default_core_ref()
    except SystemExit:
        core_ref = "main"
    for rel, txt in repos.render_kit(repo, [], core_ref, "main").items():
        files[os.path.join(".github", rel)] = txt
    for rel in files:
        os.makedirs(os.path.dirname(os.path.join(path, rel)), exist_ok=True)
    for rel, txt in files.items():
        with open(os.path.join(path, rel), "x", encoding="utf-8") as f:
            f.write(txt)
    print("created %s" % path)
    for rel in files:
        print("  " + rel)
    print("Add %s to REPOS in tools/macky_cli/repos.py and run `macky repos sync --repo %s --apply` for its labels." % (repo, repo))
    print("No git init. Steps 3 to 7 of 'New game' are still open (analysis, owners, symptoms, org README, test script).")
    return 0
