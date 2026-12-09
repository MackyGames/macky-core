"""macky medir: corre variantes de un comando varias veces, alternadas, y compara medianas en una sola llamada.

Reemplaza el "for i in 1 2 3 4 5; do ...; done | grep BENCH" + cálculo a mano de docs/medicion.md. Inspirado en
speed.py de daisy (mismo mecanismo, código propio): corridas alternadas, mediana y salida idéntica obligatoria.

Cada variante es NOMBRE=COMANDO; el comando puede empezar con VAR=valor para el entorno. De la salida se toma
todo campo clave=número (las líneas BENCH de d3d9_bench, por ejemplo) y siempre el tiempo de pared (pared_s).
"""
import os
import re
import shlex
import statistics
import subprocess
import time

from . import comun
from .probar import tomar_turno

AYUDA = "Corre variantes de un comando N veces alternadas y compara medianas por campo (ruido vs cambio)."

CAMPO = re.compile(r"(?<![\w.])([A-Za-z_][\w.]*)=(-?\d+(?:\.\d+)?)(?![\w.])")
ENTORNO = re.compile(r"^[A-Za-z_]\w*=")


def configurar(p):
    p.add_argument("variantes", nargs="+", metavar="NOMBRE=COMANDO",
                   help='p. ej. antes="../viejo/build/d3d9_bench --pv" despues="MACKY_GPU_LEGACY=1 build/d3d9_bench --pv"')
    p.add_argument("--veces", type=int, default=5, help="corridas medidas por variante (5; se reporta la mediana)")
    p.add_argument("--calentar", type=int, default=0, help="corridas por variante que no cuentan (0)")
    p.add_argument("--campo", action="append", default=[], metavar="REGEX",
                   help="solo los campos cuyo nombre casa (repetible); por defecto todos")
    p.add_argument("--lineas", metavar="REGEX", help="solo toma campos de las líneas que casan (p. ej. ^BENCH)")
    p.add_argument("--igual", metavar="REGEX",
                   help="las líneas que casan deben ser idénticas en todas las corridas y variantes (si no, falla)")
    p.add_argument("--umbral", type=float, default=3.0, help="%% de diferencia de mediana que deja de ser ruido (3)")
    p.add_argument("--max", type=float, default=600, metavar="SEG", help="tope por corrida (600)")
    p.add_argument("--sin-candado", action="store_true", help="no toma el turno compartido (/tmp/macky_bench.lock)")
    p.add_argument("--espera", type=float, default=600, help="segundos para esperar el turno de otra sesión (600)")
    comun.agregar_flags_salida(p)


def partir_variante(texto):
    nombre, sep, cmd = texto.partition("=")
    if not sep or not nombre or not re.fullmatch(r"[\w.-]+", nombre) or not cmd.strip():
        raise ValueError("variante sin forma NOMBRE=COMANDO: %r" % texto)
    partes = shlex.split(cmd)
    env = {}
    while partes and ENTORNO.match(partes[0]):
        k, _, v = partes.pop(0).partition("=")
        env[k] = v
    if not partes:
        raise ValueError("variante %s sin comando" % nombre)
    return nombre, partes, env


def campos(salida, lineas_rx, campo_rx):
    out = {}
    for linea in salida.splitlines():
        if lineas_rx and not lineas_rx.search(linea):
            continue
        for k, v in CAMPO.findall(linea):
            if campo_rx and not any(r.search(k) for r in campo_rx):
                continue
            out.setdefault(k, float(v))  # el primer valor de cada campo por corrida
    return out


def una_corrida(partes, env, tope):
    t0 = time.monotonic()
    try:
        r = subprocess.run(partes, capture_output=True, text=True, errors="replace", timeout=tope,
                           env=dict(os.environ, **env))
        codigo, salida = r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired as e:
        codigo, salida = "tope", (e.stdout or "") if isinstance(e.stdout, str) else ""
    except OSError as e:
        codigo, salida = "no arrancó", str(e)
    return codigo, salida, time.monotonic() - t0


def fmt(x):
    return ("%.4g" % x) if abs(x) < 1e6 else ("%.0f" % x)


def ejecutar(args):
    try:
        variantes = [partir_variante(v) for v in args.variantes]
    except ValueError as e:
        print("Error: %s" % e)
        return 64
    if len({n for n, _, _ in variantes}) != len(variantes):
        print("Error: nombres de variante repetidos")
        return 64
    if args.sin_candado:
        return _ejecutar(args, variantes)
    candado = os.environ.get("MACKY_BENCH_LOCK", "/tmp/macky_bench.lock")
    if not tomar_turno(candado, args.espera):
        print("Otra sesión está compilando o midiendo (%s). No se midió nada; prueba más tarde o usa --espera." % candado)
        return 3
    try:
        return _ejecutar(args, variantes)
    finally:
        os.rmdir(candado)


def _ejecutar(args, variantes):
    lineas_rx = re.compile(args.lineas) if args.lineas else None
    campo_rx = [re.compile(c) for c in args.campo]
    igual_rx = re.compile(args.igual, re.M) if args.igual else None
    valores = {n: {} for n, _, _ in variantes}
    fallos, firmas = [], {}
    carga = os.getloadavg()[0]
    for ronda in range(args.calentar + args.veces):
        for nombre, partes, env in variantes:  # alternadas: el calor y la carga no favorecen a una variante
            codigo, salida, pared = una_corrida(partes, env, args.max)
            if codigo != 0:
                cola = [l for l in salida.splitlines() if l.strip()][-3:]
                fallos.append("%s corrida %d: salida %s%s" % (nombre, ronda + 1, codigo, (" | " + " | ".join(cola))[:300] if cola else ""))
                continue
            if igual_rx:
                firmas.setdefault("\n".join(m.group(0) for m in igual_rx.finditer(salida)), []).append("%s#%d" % (nombre, ronda + 1))
            if ronda < args.calentar:
                continue
            f = campos(salida, lineas_rx, campo_rx)
            f["pared_s"] = pared
            for k, v in f.items():
                valores[nombre].setdefault(k, []).append(v)

    base = variantes[0][0]
    tabla, filas = [], []
    claves = sorted({k for d in valores.values() for k in d}, key=lambda k: (k == "pared_s", k))
    for k in claves:
        mb = statistics.median(valores[base][k]) if valores[base].get(k) else None
        for nombre, _, _ in variantes:
            xs = valores[nombre].get(k)
            if not xs:
                continue
            med = statistics.median(xs)
            dif = None if mb in (None, 0) or nombre == base else (med - mb) / abs(mb) * 100
            veredicto = "" if dif is None else ("ruido" if abs(dif) < args.umbral else "CAMBIO")
            filas.append({"campo": k, "variante": nombre, "mediana": med, "min": min(xs), "max": max(xs), "n": len(xs),
                          "dif_pct": dif, "veredicto": veredicto})
            tabla.append("  %-28s %-10s %10s  [%s–%s] n=%d%s" % (
                k[:28], nombre[:10], fmt(med), fmt(min(xs)), fmt(max(xs)), len(xs),
                "" if dif is None else "  %+.1f%% %s" % (dif, veredicto)))

    distinta = len(firmas) > 1
    cambios = [f for f in filas if f["veredicto"] == "CAMBIO" and f["campo"] != "pared_s"]
    cab = ["medir: %d variante(s) × %d corridas (+%d de calentamiento), alternadas; carga al empezar %.2f; base = %s"
           % (len(variantes), args.veces, args.calentar, carga, base)]
    if fallos:
        cab.append("FALLARON %d corrida(s):" % len(fallos))
        cab += ["  " + f for f in fallos[:5]]
    if distinta:
        cab.append("SALIDA DISTINTA entre corridas (--igual): %d versiones" % len(firmas))
        for firma, quienes in list(firmas.items())[:3]:
            cab.append("  %s → %s" % (", ".join(quienes[:4]), (firma.splitlines() or ["(vacía)"])[0][:120]))
    if len(variantes) > 1:
        cab.append("%d campo(s) cambian ≥ %.1f%% (sin contar pared_s): %s" % (
            len(cambios), args.umbral, ", ".join(sorted({"%s(%s %+.1f%%)" % (c["campo"], c["variante"], c["dif_pct"]) for c in cambios}))[:300] or "ninguno"))
    if (args.veces < 5):
        cab.append("Aviso: con menos de 5 corridas la mediana no vale como medida (docs/medicion.md).")
    corto = cab + ["campo / variante / mediana [min–max]:"] + tabla
    comun.emitir(args, corto, corto, {"variantes": [n for n, _, _ in variantes], "carga": carga, "filas": filas,
                                      "fallos": fallos, "salida_distinta": distinta})
    return 1 if fallos or distinta else 0
