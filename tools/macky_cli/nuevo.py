"""macky nuevo: crea <juego>-mac con los archivos base de "Juego nuevo" (../AGENTS.md). No hace git init."""
import datetime
import os
import re

from . import comun

AYUDA = "Crea <juego>-mac con PLAN.md (con sus primeras tareas), README.md, LICENSE (MIT), .gitignore, AGENTS.md, CLAUDE.md, docs/analisis.md y guiones/ (sin git init)."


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


def plantilla(nombre, **valores):
    """Lee tools/plantillas/<nombre> y reemplaza cada {clave} por su valor (las demás llaves quedan como están)."""
    with open(os.path.join(comun.raiz_repo(), "tools", "plantillas", nombre), encoding="utf-8") as f:
        txt = f.read()
    for k, v in valores.items():
        txt = txt.replace("{%s}" % k, v)
    return txt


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

## Primeras tareas

El tablero es GitHub Projects (`AGENTS.md` raíz, *El tablero es GitHub Projects*). Crea el repo privado `MackyGames/{repo}` y su Project con el mismo nombre, una épica "Fase 0" y estas tareas como sus sub-issues; después bórralas de aquí.

- [ ] Fase 0: llenar `docs/analisis.md` con evidencia (`../macky-core/tools/macky analizar <exe> --salida docs/analisis.md` da el primer borrador).
- [ ] Paso 4 de *Juego nuevo*: dar dueño a cada dependencia (`../macky-core/tools/macky brechas <exe>`).
- [ ] Revisar `../macky-core/docs/sintomas.md` antes de escribir código.
- [ ] Agregar el juego al `README.md` del org.
- [ ] Conectar el guion de pruebas cuando el juego dibuje: ganchos y pasos en `../macky-core/docs/guion.md` (sección "Plantilla para otro juego"); medir las coordenadas y completar `guiones/arranque.txt`.
"""


AGENTS = """# {repo}

Primero lee las reglas del org en `../AGENTS.md` y el índice de síntomas en `../macky-core/docs/sintomas.md`.

@../AGENTS.md

## Estado

Fase 0 pendiente ([docs/analisis.md](docs/analisis.md)). Plan en [PLAN.md](PLAN.md), pendientes en el Project `{repo}` de GitHub (org MackyGames).

- **Juego:** *{titulo}*. Por confirmar edición, tienda y versión.
- **Referencia de comportamiento:** el ejecutable original ([regla principal](../AGENTS.md#regla-principal-fidelidad-al-original)).

## Cómo correrlo

Pendiente.

## Hallazgos

Datos que solo sirven para este juego. Lo que le sirva a otro port va en `../macky-core/docs/sintomas.md`.

## Abierto

Decisiones abiertas y dependencias sin dueño (paso 4 de *Juego nuevo*).
"""


GUIONES_README = """# Guiones de prueba de {titulo}

Un guion es un archivo de texto que el juego ejecuta solo, paso a paso (esperar, clic, tecla, captura, salir), y deja una línea `MACKY_GUION paso N ok|fallo` por paso en el log. Formato, ganchos y pasos para conectarlo: `../macky-core/docs/guion.md` (sección "Plantilla para otro juego"). Ejemplo completo: `../sims2-mac/guiones/`.

```bash
../macky-core/tools/macky correr build/<App>.app --env MACKY_GUION=$PWD/guiones/arranque.txt --hasta "MACKY_GUION fin" --fallo "MACKY_GUION .* fallo" --max 300
```

- Las capturas quedan en `/tmp/macky_guion/` (`--env MACKY_GUION_SALIDA=<carpeta>` para cambiarlo); nunca en el repo.
- Las coordenadas de `clic` son las del juego (back buffer), no las de la ventana del Mac: anota arriba de cada guion el tamaño para el que se midieron.
- Prefiere `esperar_log`, `esperar_estado` o `esperar_draws` a `esperar Ns`: el tiempo a ciegas se rompe cuando cambian las cargas.

| Guion | Qué prueba |
|---|---|
| `arranque.txt` | Arranca, espera el primer cuadro con dibujo, captura y sale |
"""

GUION_ARRANQUE = """# Arranca {titulo}, espera el primer cuadro con dibujo, lo captura y sale. Ver guiones/README.md.
# Coordenadas medidas para la ventana de: (por medir)

tope 120s
esperar 1 cuadros            # primer Present que dibujó algo
esperar 60 cuadros           # que asiente
captura {nombre}_arranque.png
# clic <x> <y>               # siguiente pantalla clave del juego
# esperar_draws 500 120s     # una escena pesada ya en pantalla
# captura {nombre}_escena.png
salir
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
    ruta_analisis = os.path.join(comun.raiz_repo(), "docs", "plantilla-analisis.md")
    if not os.path.isfile(ruta_analisis):
        print("falta %s" % ruta_analisis)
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
    os.makedirs(os.path.join(ruta, "docs"))
    os.makedirs(os.path.join(ruta, "guiones"))
    for rel, txt in archivos.items():
        with open(os.path.join(ruta, rel), "x", encoding="utf-8") as f:
            f.write(txt)
    print("creado %s" % ruta)
    for rel in archivos:
        print("  " + rel)
    print("Sin git init. Pasos 3 a 7 de 'Juego nuevo' siguen abiertos (análisis, dueños, síntomas, README del org, guion de pruebas).")
    return 0
