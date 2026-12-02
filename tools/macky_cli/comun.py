"""Utilidades compartidas: raíz del repo, salida corta / completa / JSON / a archivo."""
import json
import os
import sys

LIMITE_CORTO = 30


def raiz_repo():
    """Carpeta de macky-core (la que contiene tools/ y src/)."""
    return os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def agregar_flags_salida(parser):
    g = parser.add_argument_group("salida")
    g.add_argument("--completo", action="store_true", help="sin recorte (por defecto ~%d líneas)" % LIMITE_CORTO)
    g.add_argument("--json", action="store_true", help="datos completos en JSON")
    g.add_argument("--salida", metavar="ARCHIVO", help="escribe la salida completa en ARCHIVO y muestra solo el resumen")


def recortar(lineas, limite=LIMITE_CORTO):
    if len(lineas) <= limite:
        return list(lineas)
    resto = len(lineas) - (limite - 1)
    return list(lineas[: limite - 1]) + ["... %d líneas más (--completo, --json o --salida archivo)" % resto]


def escribir_archivo(ruta, texto):
    with open(ruta, "w", encoding="utf-8") as f:
        f.write(texto if texto.endswith("\n") else texto + "\n")


def emitir(args, corto, completo, datos, out=None):
    """corto/completo: listas de líneas. datos: estructura serializable para --json."""
    out = out or sys.stdout
    if args.json:
        texto = json.dumps(datos, ensure_ascii=False, indent=1, default=str)
        if args.salida:
            escribir_archivo(args.salida, texto)
            out.write("JSON escrito en %s (%d bytes)\n" % (args.salida, len(texto)))
        else:
            out.write(texto + "\n")
        return
    if args.salida:
        escribir_archivo(args.salida, "\n".join(completo))
        for l in recortar(corto):
            out.write(l + "\n")
        out.write("Completo en %s\n" % args.salida)
        return
    lineas = completo if args.completo else recortar(corto)
    for l in lineas:
        out.write(l + "\n")


def expandir(ruta):
    return os.path.abspath(os.path.expanduser(ruta))
