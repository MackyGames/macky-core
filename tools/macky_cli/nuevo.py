"""macky nuevo: crea <juego>-mac con los archivos base de "Juego nuevo" (../AGENTS.md). No hace git init."""
import os
import re

from . import comun

AYUDA = "Crea <juego>-mac con PLAN.md, KANBAN.md, .gitignore, AGENTS.md, CLAUDE.md y docs/analisis.md (sin git init)."


def configurar(p):
    p.add_argument("juego", help="nombre del juego (ej. 'tarzan' o 'tarzan-mac'); solo letras, números y guiones")
    p.add_argument("--destino", metavar="CARPETA", help="carpeta donde crear <juego>-mac (por defecto la carpeta MackyGames/ del org)")
    p.add_argument("--titulo", help="nombre legible para los textos (por defecto el nombre)")


def carpeta_org():
    """Primer ancestro de este repo que tenga AGENTS.md y macky-core/ al lado (la carpeta MackyGames/)."""
    d = comun.raiz_repo()
    while True:
        padre = os.path.dirname(d)
        if padre == d:
            return None
        d = padre
        if os.path.isfile(os.path.join(d, "AGENTS.md")) and os.path.isdir(os.path.join(d, "macky-core")):
            return d


GITIGNORE = """# Archivos del juego: vienen de la copia del usuario y nunca van al repo
game/
*.exe
*.dll
*.pdb
*.bin
*.iso
*.mdf

# Salidas de compilación y empaquetado
build/
dist/
*.app/

# macOS
.DS_Store

# Herramientas locales
.claude/
__pycache__/
"""

PLAN = """# {repo} — Plan

Port nativo para macOS en Apple Silicon de *{titulo}*, a partir de la copia legal del usuario.

## Objetivo

Entregar un `{titulo}.app` que se juegue igual que el original. Por llenar tras la Fase 0.

## Fases

0. **Análisis del original** (`docs/analisis.md`, desde `../macky-core/docs/plantilla-analisis.md`). Sin código ni stack antes de terminarlo.
1. **Dependencias con dueño.** Cada dependencia del análisis termina en el `PLAN.md` de `macky-core`, `steam-bridge` o `xbox-bridge`, o queda como decisión abierta en `AGENTS.md`.
2. Por definir con lo que salga del análisis.

## Dependencias del ecosistema

Por llenar en la Fase 0.
"""

KANBAN = """# KANBAN — {repo}

## Backlog
- [ ] Fase 0: llenar `docs/analisis.md` con evidencia (`../macky-core/tools/macky analizar <exe> --salida docs/analisis.md` da el primer borrador).
- [ ] Paso 4 de *Juego nuevo*: dar dueño a cada dependencia (`../macky-core/tools/macky brechas <exe>`).
- [ ] Revisar `../macky-core/docs/sintomas.md` antes de escribir código.
- [ ] Agregar el juego al `README.md` del org.

## In progress

## Done
"""

AGENTS = """# {repo}

Primero lee las reglas del org en `../AGENTS.md` y el índice de síntomas en `../macky-core/docs/sintomas.md`.

@../AGENTS.md

## Estado

Fase 0 pendiente ([docs/analisis.md](docs/analisis.md)). Plan en [PLAN.md](PLAN.md), pendientes en [KANBAN.md](KANBAN.md).

- **Juego:** *{titulo}*. Por confirmar edición, tienda y versión.
- **Referencia de comportamiento:** el ejecutable original ([regla principal](../AGENTS.md#regla-principal-fidelidad-al-original)).

## Cómo correrlo

Pendiente.

## Hallazgos

Datos que solo sirven para este juego. Lo que le sirva a otro port va en `../macky-core/docs/sintomas.md`.

## Abierto

Decisiones abiertas y dependencias sin dueño (paso 4 de *Juego nuevo*).
"""


def ejecutar(args):
    nombre = args.juego.strip().lower()
    if nombre.endswith("-mac"):
        nombre = nombre[:-4]
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", nombre):
        print("nombre inválido '%s': usa letras minúsculas, números y guiones (sin espacios ni rutas)" % args.juego)
        return 2
    repo = nombre + "-mac"
    destino = comun.expandir(args.destino) if args.destino else carpeta_org()
    if not destino:
        print("no encontré la carpeta MackyGames/ (AGENTS.md + macky-core/); pasa --destino")
        return 2
    if not os.path.isdir(destino):
        print("la carpeta destino no existe: %s" % destino)
        return 2
    ruta = os.path.join(destino, repo)
    if os.path.lexists(ruta):
        print("ya existe %s; no se toca" % ruta)
        return 1
    plantilla = os.path.join(comun.raiz_repo(), "docs", "plantilla-analisis.md")
    if not os.path.isfile(plantilla):
        print("falta %s" % plantilla)
        return 2
    titulo = args.titulo or nombre
    with open(plantilla, encoding="utf-8") as f:
        analisis = f.read()
    archivos = {
        "PLAN.md": PLAN.format(repo=repo, titulo=titulo),
        "KANBAN.md": KANBAN.format(repo=repo),
        ".gitignore": GITIGNORE,
        "AGENTS.md": AGENTS.format(repo=repo, titulo=titulo),
        "CLAUDE.md": "@AGENTS.md\n",
        os.path.join("docs", "analisis.md"): analisis,
    }
    os.makedirs(os.path.join(ruta, "docs"))
    for rel, txt in archivos.items():
        with open(os.path.join(ruta, rel), "x", encoding="utf-8") as f:
            f.write(txt)
    print("creado %s" % ruta)
    for rel in archivos:
        print("  " + rel)
    print("Sin git init. Pasos 3 a 6 de 'Juego nuevo' siguen abiertos (análisis, dueños, síntomas, README del org).")
    return 0
