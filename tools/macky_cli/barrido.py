"""macky barrido: traduce una carpeta de shaders ya vistos por un juego y compara dos barridos.

Corre `macky_formatos shaders d3d9|dxil <carpeta>` (traductor D3D9 de macky-core, o metal-shaderconverter
para DXIL/DXBC/.hlslc) y guarda un TSV por barrido FUERA del repo, por defecto en
~/Library/Application Support/MackyGames/barridos/<juego>/<etiqueta>.tsv. Solo metadatos: hash de la entrada,
estado, motivo, hash de la salida (MSL o metallib) y ms; ningún byte del juego.
"""
import datetime
import os
import re
import subprocess
import sys

from . import comun

AYUDA = "Barrido de shaders: traduce una carpeta (D3D9 o DXIL) y compara dos barridos para ver regresiones."

CABECERA = "# macky-barrido 1"
COLUMNAS = ["hash", "name", "stage", "profile", "status", "reason", "out_hash", "ms"]
LIMITE_LISTA = 10


def configurar(p):
    sub = p.add_subparsers(dest="accion", metavar="<accion>")

    c = sub.add_parser("correr", help="traduce una carpeta de shaders y guarda el barrido")
    c.add_argument("tipo", choices=["d3d9", "dxil"], help="d3d9: bytecode SM1-3 o asm; dxil: DXBC/DXIL o .hlslc")
    c.add_argument("carpeta", help="carpeta con los shaders (solo lectura); p. ej. <caché>/bytecode de un juego D3D9")
    c.add_argument("--juego", default="", help="nombre del juego: carpeta de barridos (por defecto 'sin-juego')")
    c.add_argument("--etiqueta", default="", help="nombre del barrido (por defecto fecha y hora UTC)")
    c.add_argument("--destino", default="", help="carpeta de barridos (por defecto ~/Library/Application Support/MackyGames/barridos/<juego>)")
    c.add_argument("--msl-dir", default="", help="guarda también el MSL / metallib de cada shader (fuera del repo)")
    c.add_argument("--metal", action="store_true", help="d3d9: además compila cada MSL con Metal (más lento)")
    c.add_argument("--msc", default="", help="dxil: ruta de metal-shaderconverter (si no, $MACKY_MSC_BIN, PATH, /usr/local/bin)")
    c.add_argument("--bin", default="", help="macky_formatos (si no, $MACKY_FORMATOS_BIN o build/macky_formatos)")
    comun.agregar_flags_salida(c)

    r = sub.add_parser("resumen", help="cuenta un barrido por estado y motivo")
    r.add_argument("barrido", help="archivo .tsv, o etiqueta dentro de --juego / --destino")
    r.add_argument("--juego", default="")
    r.add_argument("--destino", default="")
    comun.agregar_flags_salida(r)

    k = sub.add_parser("comparar", help="compara dos barridos; sale con 1 si hay regresiones")
    k.add_argument("barridos", nargs="*", help="ANTES DESPUES (archivos o etiquetas); sin argumentos, los dos más recientes de --juego")
    k.add_argument("--juego", default="")
    k.add_argument("--destino", default="")
    comun.agregar_flags_salida(k)


# ---- Rutas ------------------------------------------------------------------------------------

def carpeta_barridos(juego="", destino=""):
    if destino:
        return comun.expandir(destino)
    base = os.path.expanduser("~/Library/Application Support/MackyGames/barridos")
    return os.path.join(base, juego or "sin-juego")


def dentro_del_repo(ruta):
    raiz = os.path.realpath(comun.raiz_repo())
    real = os.path.realpath(ruta)
    return real == raiz or real.startswith(raiz + os.sep)


def resolver_barrido(ref, juego="", destino=""):
    """Archivo .tsv existente, o <carpeta de barridos>/<ref>[.tsv]."""
    cand = [comun.expandir(ref)]
    base = carpeta_barridos(juego, destino)
    cand += [os.path.join(base, ref), os.path.join(base, ref + ".tsv")]
    for c in cand:
        if os.path.isfile(c):
            return c
    raise FileNotFoundError("no encuentro el barrido '%s' (busqué en %s)" % (ref, base))


def buscar_formatos(explicito=""):
    posibles = [explicito, os.environ.get("MACKY_FORMATOS_BIN", ""), os.path.join(comun.raiz_repo(), "build", "macky_formatos")]
    for p in posibles:
        if p and os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return ""


# ---- Lectura y análisis -----------------------------------------------------------------------

def leer_barrido(ruta):
    """(meta, filas): meta = {'kind', 'tool', 'os'}; filas = lista de dicts con COLUMNAS (ms como float)."""
    meta, filas = {}, []
    with open(ruta, encoding="utf-8") as f:
        primera = f.readline().rstrip("\n")
        if primera != CABECERA:
            raise ValueError("%s no es un barrido de macky (falta '%s')" % (ruta, CABECERA))
        for linea in f:
            linea = linea.rstrip("\n")
            if not linea:
                continue
            if linea.startswith("# "):
                k, _, v = linea[2:].partition(" ")
                meta[k] = v
                continue
            celdas = linea.split("\t")
            if celdas == COLUMNAS:
                continue
            if len(celdas) != len(COLUMNAS):
                raise ValueError("%s: fila con %d columnas (se esperaban %d): %.60s" % (ruta, len(celdas), len(COLUMNAS), linea))
            fila = dict(zip(COLUMNAS, celdas))
            try:
                fila["ms"] = float(fila["ms"])
            except ValueError:
                fila["ms"] = 0.0
            filas.append(fila)
    return meta, filas


def normalizar_motivo(motivo):
    m = re.sub(r"0x[0-9a-fA-F]+", "<hex>", motivo)
    m = re.sub(r"\b[0-9a-fA-F]{12,}\b", "<hex>", m)
    m = re.sub(r"\d+", "<n>", m)
    return m


def resumir(meta, filas):
    por_estado, motivos = {}, {}
    for f in filas:
        por_estado[f["status"]] = por_estado.get(f["status"], 0) + 1
        if f["status"] != "ok":
            k = (f["status"], normalizar_motivo(f["reason"]))
            m = motivos.setdefault(k, {"estado": f["status"], "motivo": k[1], "cuenta": 0, "ejemplo": f["name"]})
            m["cuenta"] += 1
    lista = sorted(motivos.values(), key=lambda m: (-m["cuenta"], m["motivo"]))
    return {"meta": meta, "total": len(filas), "por_estado": por_estado, "motivos": lista,
            "ms_total": round(sum(f["ms"] for f in filas), 2)}


def comparar_filas(a, b):
    """Clasifica por hash de entrada (el mismo shader en los dos barridos)."""
    ia = {f["hash"]: f for f in a}
    ib = {f["hash"]: f for f in b}
    r = {k: [] for k in ("regresiones", "arreglados", "fallos_nuevos", "msl_cambiado", "motivo_cambiado",
                         "omitidos_nuevos", "nuevos_ok", "desaparecidos", "iguales")}
    for h, fb in ib.items():
        fa = ia.get(h)
        if fa is None:
            if fb["status"] == "failed":
                r["fallos_nuevos"].append(fb)
            elif fb["status"] == "ok":
                r["nuevos_ok"].append(fb)
            continue
        sa, sb = fa["status"], fb["status"]
        if sa == "ok" and sb == "failed":
            r["regresiones"].append({"antes": fa, "despues": fb})
        elif sa == "failed" and sb == "ok":
            r["arreglados"].append({"antes": fa, "despues": fb})
        elif sa == "ok" and sb == "skipped":
            r["omitidos_nuevos"].append({"antes": fa, "despues": fb})
        elif sa == "ok" and sb == "ok" and fa["out_hash"] != fb["out_hash"]:
            r["msl_cambiado"].append({"antes": fa, "despues": fb})
        elif sa == "failed" and sb == "failed" and fa["reason"] != fb["reason"]:
            r["motivo_cambiado"].append({"antes": fa, "despues": fb})
        else:
            r["iguales"].append(fb)
    for h, fa in ia.items():
        if h not in ib:
            r["desaparecidos"].append(fa)
    for k in r:
        r[k].sort(key=lambda x: (x.get("despues", x)["name"], x.get("despues", x)["hash"]))
    return r


# ---- Acciones ---------------------------------------------------------------------------------

def lineas_resumen(res, titulo):
    L = ["%s: %d shaders, tool %s, os %s" % (titulo, res["total"], res["meta"].get("tool", "?"), res["meta"].get("os", "?"))]
    L.append("  " + ", ".join("%s %d" % (k, res["por_estado"][k]) for k in sorted(res["por_estado"])) + ("  (%.0f ms en total)" % res["ms_total"]))
    for m in res["motivos"]:
        L.append("  %4d %-8s %s   (p. ej. %s)" % (m["cuenta"], m["estado"], m["motivo"], m["ejemplo"]))
    return L


def accion_correr(args):
    carpeta = comun.expandir(args.carpeta)
    if not os.path.isdir(carpeta):
        sys.stderr.write("macky barrido: no es una carpeta: %s\n" % carpeta)
        return 2
    destino = carpeta_barridos(args.juego, args.destino)
    if dentro_del_repo(destino) or (args.msl_dir and dentro_del_repo(comun.expandir(args.msl_dir))):
        sys.stderr.write("macky barrido: los barridos y sus salidas van fuera del repo (usa otra --destino / --msl-dir)\n")
        return 2
    binario = buscar_formatos(args.bin)
    if not binario:
        sys.stderr.write("macky barrido: falta macky_formatos: cmake --build build --target macky_formatos (o --bin / $MACKY_FORMATOS_BIN)\n")
        return 2
    etiqueta = args.etiqueta or datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S")
    if not re.fullmatch(r"[A-Za-z0-9._-]+", etiqueta):
        sys.stderr.write("macky barrido: la etiqueta solo admite letras, números, . _ -\n")
        return 2
    os.makedirs(destino, exist_ok=True)
    ruta = os.path.join(destino, etiqueta + ".tsv")
    cmd = [binario, "shaders", args.tipo, carpeta, "--tsv", ruta]
    if args.msl_dir:
        cmd += ["--msl-dir", comun.expandir(args.msl_dir)]
    if args.metal and args.tipo == "d3d9":
        cmd.append("--metal")
    if args.msc and args.tipo == "dxil":
        cmd += ["--msc", comun.expandir(args.msc)]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if p.returncode != 0:
        sys.stderr.write("macky barrido: macky_formatos falló (%d): %s\n" % (p.returncode, p.stderr.strip()[-400:]))
        return 2
    meta, filas = leer_barrido(ruta)
    res = resumir(meta, filas)
    L = lineas_resumen(res, etiqueta)
    L.append("Barrido guardado en %s" % ruta)
    comun.emitir(args, L, L, dict(res, archivo=ruta))
    return 0


def accion_resumen(args):
    try:
        ruta = resolver_barrido(args.barrido, args.juego, args.destino)
        meta, filas = leer_barrido(ruta)
    except (OSError, ValueError) as e:
        sys.stderr.write("macky barrido: %s\n" % e)
        return 2
    res = resumir(meta, filas)
    L = lineas_resumen(res, os.path.basename(ruta))
    comun.emitir(args, L, L, dict(res, archivo=ruta))
    return 0


def lista(titulo, items, formato, completo):
    if not items:
        return []
    L = ["%s (%d)" % (titulo, len(items))]
    for it in (items if completo else items[:LIMITE_LISTA]):
        L.append("  " + formato(it))
    if not completo and len(items) > LIMITE_LISTA:
        L.append("  ... %d más (--completo)" % (len(items) - LIMITE_LISTA))
    return L


def accion_comparar(args):
    try:
        if len(args.barridos) == 2:
            rutas = [resolver_barrido(x, args.juego, args.destino) for x in args.barridos]
        elif not args.barridos:
            base = carpeta_barridos(args.juego, args.destino)
            todos = sorted(f for f in os.listdir(base) if f.endswith(".tsv")) if os.path.isdir(base) else []
            if len(todos) < 2:
                raise FileNotFoundError("hacen falta dos barridos en %s (hay %d)" % (base, len(todos)))
            rutas = [os.path.join(base, f) for f in sorted(todos, key=lambda f: os.path.getmtime(os.path.join(base, f)))[-2:]]
        else:
            raise ValueError("pasa dos barridos (ANTES DESPUES) o ninguno")
        ma, a = leer_barrido(rutas[0])
        mb, b = leer_barrido(rutas[1])
    except (OSError, ValueError) as e:
        sys.stderr.write("macky barrido: %s\n" % e)
        return 2
    if ma.get("kind") != mb.get("kind"):
        sys.stderr.write("macky barrido: son de tipos distintos (%s y %s)\n" % (ma.get("kind"), mb.get("kind")))
        return 2
    c = comparar_filas(a, b)
    nombre = lambda it: (it.get("despues", it))["name"]
    f_fila = lambda it: "%s  %s" % (nombre(it), (it.get("despues", it))["reason"])
    f_cambio = lambda it: "%s  %s -> %s" % (nombre(it), it["antes"]["out_hash"][:12], it["despues"]["out_hash"][:12])
    f_mot = lambda it: "%s  «%s» -> «%s»" % (nombre(it), it["antes"]["reason"], it["despues"]["reason"])
    f_simple = lambda it: "%s  %s" % (nombre(it), (it.get("despues", it))["status"])
    cmp_ = args.completo
    L = ["ANTES   %s  (tool %s, os %s, %d shaders)" % (os.path.basename(rutas[0]), ma.get("tool", "?"), ma.get("os", "?"), len(a)),
         "DESPUÉS %s  (tool %s, os %s, %d shaders)" % (os.path.basename(rutas[1]), mb.get("tool", "?"), mb.get("os", "?"), len(b))]
    if ma.get("tool") == mb.get("tool"):
        L.append("Mismo traductor / convertidor: un cambio de salida con la misma identidad merece mirarse.")
    L.append("regresiones %d, arreglados %d, fallos nuevos %d, MSL cambiado %d, iguales %d" % (
        len(c["regresiones"]), len(c["arreglados"]), len(c["fallos_nuevos"]), len(c["msl_cambiado"]), len(c["iguales"])))
    L += lista("REGRESIONES (traducía, ahora falla)", c["regresiones"], lambda it: "%s  %s" % (nombre(it), it["despues"]["reason"]), cmp_)
    L += lista("Fallos nuevos (no estaban en ANTES)", c["fallos_nuevos"], f_fila, cmp_)
    L += lista("Arreglados (fallaba, ahora traduce)", c["arreglados"], lambda it: "%s  antes: %s" % (nombre(it), it["antes"]["reason"]), cmp_)
    L += lista("Salida cambiada (traduce en los dos, otro MSL/metallib)", c["msl_cambiado"], f_cambio, cmp_)
    L += lista("Motivo de fallo cambiado", c["motivo_cambiado"], f_mot, cmp_)
    L += lista("Omitidos ahora (antes traducían)", c["omitidos_nuevos"], f_simple, cmp_)
    L += lista("Solo en DESPUÉS y traducen", c["nuevos_ok"], f_simple, cmp_)
    L += lista("Solo en ANTES", c["desaparecidos"], f_simple, cmp_)
    datos = {"antes": rutas[0], "despues": rutas[1], "meta_antes": ma, "meta_despues": mb,
             "cuentas": {k: len(v) for k, v in c.items()}, "detalle": c}
    comun.emitir(args, L, L, datos)
    return 1 if c["regresiones"] else 0


def ejecutar(args):
    acciones = {"correr": accion_correr, "resumen": accion_resumen, "comparar": accion_comparar}
    if args.accion not in acciones:
        sys.stderr.write("macky barrido: elige una acción: correr, resumen o comparar\n")
        return 2
    return acciones[args.accion](args)
