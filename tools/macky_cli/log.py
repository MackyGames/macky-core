"""macky log: agrupa un log grande (streaming), prioriza errores y busca coincidencias en docs/sintomas.md."""
import os
import re
import sys

from . import comun

AYUDA = "Resume un log: agrupa líneas repetidas, prioriza errores y cruza con docs/sintomas.md."

RE_ERROR = re.compile(r"error|not found|no encontrad|fail|fatal|crash|exception|assert|abort|panic|not implemented|no implementado|unhandled|sigsegv|"
                      r"segfault|validation|invalid|cannot|can't|unsupported|no soportado|timeout|corrupt", re.I)
RE_NORM = [
    (re.compile(r"\b\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:[.,]\d+)?Z?"), "<t>"),
    (re.compile(r"\b\d{1,2}:\d{2}:\d{2}(?:[.,]\d+)?\b"), "<t>"),
    (re.compile(r"\b0x[0-9a-fA-F]+\b"), "<hex>"),
    (re.compile(r"\b[0-9a-fA-F]{8,16}\b"), "<hex>"),
    (re.compile(r"\b\d+(?:\.\d+)?\b"), "<n>"),
]
RE_LASTERR = re.compile(r"\w*LastError\w*|NO_ERROR")
MAX_GRUPOS = 100000
MAX_LINEA = 400
PALABRAS_VACIAS = {"cuando", "después", "antes", "luego", "desde", "sobre", "aunque", "donde", "porque", "entre", "queda", "salen",
                   "sale", "tiene", "tienen", "juego", "juegos", "mismo", "misma", "otros", "todo", "todos", "siempre", "nunca",
                   "después", "partida", "texto", "datos", "archivo", "archivos"}


def configurar(p):
    p.add_argument("archivo", help="log de texto ('-' para stdin)")
    p.add_argument("--sintomas", metavar="MD", help="índice de síntomas (por defecto docs/sintomas.md del repo)")
    p.add_argument("--errores", type=int, default=8, help="grupos de error a mostrar (8)")
    p.add_argument("--frecuentes", type=int, default=4, help="grupos no-error más repetidos (4)")
    comun.agregar_flags_salida(p)


def normalizar(linea):
    t = linea.strip()[:MAX_LINEA]
    for rx, rep in RE_NORM:
        t = rx.sub(rep, t)
    return re.sub(r"\s+", " ", t)


def leer(archivo):
    """Itera (nº, texto) en streaming; tolera bytes inválidos."""
    f = sys.stdin.buffer if archivo == "-" else open(archivo, "rb")
    try:
        for n, raw in enumerate(f, 1):
            yield n, raw.decode("utf-8", errors="replace").rstrip("\r\n")
    finally:
        if f is not sys.stdin.buffer:
            f.close()


def agrupar(lineas):
    grupos, total, desbordado = {}, 0, 0
    for n, txt in lineas:
        total += 1
        if not txt.strip():
            continue
        k = normalizar(txt)
        g = grupos.get(k)
        if g is None:
            if len(grupos) >= MAX_GRUPOS:
                desbordado += 1
                continue
            g = grupos[k] = {"clave": k, "cuenta": 0, "primera": n, "ultima": n, "ejemplo": txt[:MAX_LINEA], "error": bool(RE_ERROR.search(RE_LASTERR.sub("", txt)))}
        g["cuenta"] += 1
        g["ultima"] = n
    return list(grupos.values()), total, desbordado


def cargar_sintomas(ruta):
    """[{linea, sintoma, fuertes:[código entre backticks], palabras:set}] de las filas de las tablas."""
    filas = []
    try:
        with open(ruta, encoding="utf-8") as f:
            for n, l in enumerate(f, 1):
                if not l.startswith("|") or l.startswith("|---") or l.startswith("| Síntoma"):
                    continue
                celdas = [c.strip() for c in l.strip().strip("|").split("|")]
                if len(celdas) < 3:
                    continue
                sint = celdas[0]
                fuertes = [re.sub(r"=(?:N|<[^>]*>)$", "=", c) for c in re.findall(r"`([^`]+)`", sint) if len(c) >= 5]
                palabras = {w for w in re.findall(r"[A-Za-zÁÉÍÓÚáéíóúñÑ_]{6,}", sint.lower()) if w not in PALABRAS_VACIAS}
                filas.append({"linea": n, "sintoma": re.sub(r"`", "", sint), "fuertes": fuertes, "palabras": palabras, "arreglo": celdas[2]})
    except OSError:
        return None
    return filas


def coincidencias(grupos, filas):
    """Por cada fila de síntomas, el mejor grupo que la sugiere (código entre backticks, o ≥3 palabras largas)."""
    res = []
    for fila in filas:
        mejor = None
        for g in grupos:
            low = g["ejemplo"].lower()
            fuertes = [c for c in fila["fuertes"] if c.lower() in low]
            pal = {w for w in fila["palabras"] if w in low}
            puntos = 10 * len(fuertes) + len(pal) if (fuertes or len(pal) >= 3) else 0
            if puntos and (mejor is None or puntos > mejor[0] or (puntos == mejor[0] and g["cuenta"] > mejor[1]["cuenta"])):
                mejor = (puntos, g, fuertes or sorted(pal)[:3])
        if mejor:
            res.append({"sintomas_linea": fila["linea"], "sintoma": fila["sintoma"], "log_linea": mejor[1]["primera"],
                        "por": mejor[2], "puntos": mejor[0], "arreglo": fila["arreglo"]})
    return sorted(res, key=lambda r: -r["puntos"])


def _fmt(g, ancho=150):
    ej = g["ejemplo"] if len(g["ejemplo"]) <= ancho else g["ejemplo"][:ancho - 1] + "…"
    rep = "x%d (líneas %d-%d)" % (g["cuenta"], g["primera"], g["ultima"]) if g["cuenta"] > 1 else "x1 (línea %d)" % g["primera"]
    return "  %s  %s" % (rep, ej)


def ejecutar(args):
    if args.archivo != "-" and not os.path.isfile(args.archivo):
        print("no existe: %s" % args.archivo)
        return 2
    grupos, total, desb = agrupar(leer(args.archivo))
    errores = sorted([g for g in grupos if g["error"]], key=lambda g: (-g["cuenta"], g["primera"]))
    otros = sorted([g for g in grupos if not g["error"]], key=lambda g: (-g["cuenta"], g["primera"]))
    ruta_s = comun.expandir(args.sintomas) if args.sintomas else os.path.join(comun.raiz_repo(), "docs", "sintomas.md")
    filas = cargar_sintomas(ruta_s)
    coin = coincidencias(errores + otros, filas) if filas else []

    def armar(completo):
        L = ["%d líneas, %d patrones distintos, %d con pinta de error (%d líneas)%s" % (
            total, len(grupos), len(errores), sum(g["cuenta"] for g in errores),
            "; %d líneas nuevas descartadas por tope de memoria" % desb if desb else "")]
        te = errores if completo else errores[:args.errores]
        if te:
            L.append("Errores (por frecuencia):")
            L += [_fmt(g, 400 if completo else 150) for g in te]
            if len(errores) > len(te):
                L.append("  ... %d patrones de error más" % (len(errores) - len(te)))
        else:
            L.append("Sin líneas con pinta de error (búsqueda por palabras: error, fail, fatal, crash, exception, assert, ...).")
        to = otros if completo else otros[:args.frecuentes]
        if to:
            L.append("Más repetidos (no error):")
            L += [_fmt(g, 400 if completo else 110) for g in to]
        if filas is None:
            L.append("sintomas.md no encontrado en %s" % ruta_s)
        elif coin:
            L.append("Coincidencias con docs/sintomas.md (candidatas, léelas antes de investigar):")
            for c in coin[: (None if completo else 4)]:
                L.append("  sintomas.md:%d  %s  <- log línea %d (%s)" % (c["sintomas_linea"], c["sintoma"][: (400 if completo else 90)],
                                                                      c["log_linea"], ", ".join(c["por"])))
        else:
            L.append("Sin coincidencias en docs/sintomas.md (%d filas)." % len(filas))
        return L
    datos = {"lineas": total, "patrones": len(grupos), "grupos_error": errores, "grupos_otros": otros[:200], "sintomas": coin}
    comun.emitir(args, armar(False), armar(True), datos)
    return 0
