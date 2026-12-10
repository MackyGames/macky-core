"""macky nuevo: creates <game>-mac with the base files of "Juego nuevo" (../AGENTS.md). Does not run git init."""
import datetime
import os
import re

from . import comun

AYUDA = "Creates <game>-mac with PLAN.md (with its first tasks), README.md, LICENSE (MIT), .gitignore, AGENTS.md, CLAUDE.md, docs/analisis.md, guiones/ and the repo kit in .github/ (no git init)."


def configurar(p):
    p.add_argument("juego", help="game name (e.g. 'tarzan' or 'tarzan-mac'); only letters, digits and hyphens")
    p.add_argument("--destino", metavar="CARPETA", help="folder where <game>-mac is created (defaults to the org's MackyGames/ folder)")
    p.add_argument("--titulo", help="readable name for the texts (defaults to the name)")


def carpeta_org():
    """First ancestor of this repo that has AGENTS.md and macky-core/ next to it (the MackyGames/ folder)."""
    d = comun.raiz_repo()
    while True:
        padre = os.path.dirname(d)
        if padre == d:
            return None
        d = padre
        if os.path.isfile(os.path.join(d, "AGENTS.md")) and os.path.isdir(os.path.join(d, "macky-core")):
            return d


def plantilla(nombre, **valores):
    """Reads tools/plantillas/<nombre> and replaces each {key} with its value (other braces stay as they are)."""
    with open(os.path.join(comun.raiz_repo(), "tools", "plantillas", nombre), encoding="utf-8") as f:
        txt = f.read()
    for k, v in valores.items():
        txt = txt.replace("{%s}" % k, v)
    return txt


PLAN = """# {repo} — Plan

Native macOS port for Apple Silicon of *{titulo}*, from the user's legal copy.

## Goal

Ship a `{titulo}.app` that plays exactly like the original. To be filled in after Phase 0.

## Phases

0. **Analysis of the original** (`docs/analisis.md`, from `../macky-core/docs/plantilla-analisis.md`). No code or stack before it is done.
1. **Every dependency has an owner.** Each dependency found in the analysis ends up in the `PLAN.md` of `macky-core`, `steam-bridge` or `xbox-bridge`, or stays as an open decision in `AGENTS.md`.
2. To be defined from what the analysis finds.

## Ecosystem dependencies

To be filled in during Phase 0.

## First tasks

The board is GitHub Projects (org `AGENTS.md`, *El tablero es GitHub Projects*). Create the private repo `MackyGames/{repo}` and its Project with the same name, a "Phase 0" epic and these tasks as its sub-issues; then delete them from here.

- [ ] Phase 0: fill `docs/analisis.md` with evidence (`../macky-core/tools/macky analizar <exe> --salida docs/analisis.md` gives the first draft).
- [ ] Step 4 of *Juego nuevo*: give every dependency an owner (`../macky-core/tools/macky brechas <exe>`).
- [ ] Read `../macky-core/docs/sintomas.md` before writing code.
- [ ] Add the game to the org `README.md`.
- [ ] Hook up the test script once the game draws: hooks and steps in `../macky-core/docs/guion.md` ("Plantilla para otro juego" section); measure the coordinates and complete `guiones/arranque.txt`.
"""


AGENTS = """# {repo}

Read the org rules in `../AGENTS.md` and the symptom index in `../macky-core/docs/sintomas.md` first.

@../AGENTS.md

## Status

Phase 0 pending ([docs/analisis.md](docs/analisis.md)). Plan in [PLAN.md](PLAN.md), pending work in the GitHub Project `{repo}` (MackyGames org).

- **Game:** *{titulo}*. Edition, store and version to be confirmed.
- **Behavior reference:** the original executable ([main rule](../AGENTS.md#regla-principal-fidelidad-al-original)).

## How to run it

Pending.

## Findings

Facts that only matter for this game. Anything another port can use goes to `../macky-core/docs/sintomas.md`.

## Open

Open decisions and dependencies without an owner (step 4 of *Juego nuevo*).
"""


GUIONES_README = """# {titulo} test scripts

A script is a text file the game runs by itself, step by step (wait, click, key, capture, quit), leaving one `MACKY_GUION paso N ok|fallo` line per step in the log. Format, hooks and how to wire it up: `../macky-core/docs/guion.md` ("Plantilla para otro juego" section). Full example: `../sims2-mac/guiones/`.

```bash
../macky-core/tools/macky correr build/<App>.app --env MACKY_GUION=$PWD/guiones/arranque.txt --hasta "MACKY_GUION fin" --fallo "MACKY_GUION .* fallo" --max 300
```

- Captures go to `/tmp/macky_guion/` (`--env MACKY_GUION_SALIDA=<folder>` to change it); never into the repo.
- `clic` coordinates are the game's (back buffer), not the Mac window's: note at the top of each script the size they were measured for.
- Prefer `esperar_log`, `esperar_estado` or `esperar_draws` over `esperar Ns`: blind timing breaks when load times change.

| Script | What it tests |
|---|---|
| `arranque.txt` | Starts, waits for the first frame that draws, captures it and quits |
"""

GUION_ARRANQUE = """# Starts {titulo}, waits for the first frame that draws, captures it and quits. See guiones/README.md.
# Coordinates measured for a window of: (to be measured)

tope 120s
esperar 1 cuadros            # first Present that drew something
esperar 60 cuadros           # let it settle
captura {nombre}_arranque.png
# clic <x> <y>               # next key screen of the game
# esperar_draws 500 120s     # a heavy scene already on screen
# captura {nombre}_escena.png
salir
"""


def ejecutar(args):
    nombre = args.juego.strip().lower()
    if nombre.endswith("-mac"):
        nombre = nombre[:-4]
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", nombre):
        print("invalid name '%s': use lowercase letters, digits and hyphens (no spaces or paths)" % args.juego)
        return 2
    repo = nombre + "-mac"
    destino = comun.expandir(args.destino) if args.destino else carpeta_org()
    if not destino:
        print("could not find the MackyGames/ folder (AGENTS.md + macky-core/); pass --destino")
        return 2
    if not os.path.isdir(destino):
        print("destination folder does not exist: %s" % destino)
        return 2
    ruta = os.path.join(destino, repo)
    if os.path.lexists(ruta):
        print("%s already exists; left untouched" % ruta)
        return 1
    ruta_analisis = os.path.join(comun.raiz_repo(), "docs", "plantilla-analisis.md")
    if not os.path.isfile(ruta_analisis):
        print("missing %s" % ruta_analisis)
        return 2
    titulo = args.titulo or nombre
    with open(ruta_analisis, encoding="utf-8") as f:
        analisis = f.read()
    archivos = {
        "PLAN.md": PLAN.format(repo=repo, titulo=titulo),
        ".gitignore": plantilla("gitignore-juego"),
        "README.md": plantilla("README-juego.md", titulo=titulo),
        "LICENSE": plantilla("LICENSE", anio=str(datetime.date.today().year)),
        "AGENTS.md": AGENTS.format(repo=repo, titulo=titulo),
        "CLAUDE.md": "@AGENTS.md\n",
        os.path.join("docs", "analisis.md"): analisis,
        os.path.join("guiones", "README.md"): GUIONES_README.format(titulo=titulo),
        os.path.join("guiones", "arranque.txt"): GUION_ARRANQUE.format(titulo=titulo, nombre=nombre.replace("-", "_")),
    }
    # Repo kit (.github/: issue forms, PR template, CI callers): the same files `macky repos sync` writes.
    from . import repos
    try:
        core_ref = repos.default_core_ref()
    except SystemExit:
        core_ref = "main"
    for rel, txt in repos.render_kit(repo, [], core_ref, "main").items():
        archivos[os.path.join(".github", rel)] = txt
    for rel in archivos:
        os.makedirs(os.path.dirname(os.path.join(ruta, rel)), exist_ok=True)
    for rel, txt in archivos.items():
        with open(os.path.join(ruta, rel), "x", encoding="utf-8") as f:
            f.write(txt)
    print("created %s" % ruta)
    for rel in archivos:
        print("  " + rel)
    print("Add %s to REPOS in tools/macky_cli/repos.py and run `macky repos sync --repo %s --apply` for its labels." % (repo, repo))
    print("No git init. Steps 3 to 7 of 'Juego nuevo' are still open (analysis, owners, symptoms, org README, test script).")
    return 0
