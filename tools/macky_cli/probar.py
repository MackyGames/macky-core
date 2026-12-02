"""macky probar: compila build/ y corre ctest en tres modos; solo muestra fallos."""
import os
import re
import subprocess
import sys
import tempfile
import time

from . import comun

AYUDA = "Compila build/ y corre ctest en modo normal, MTL_DEBUG_LAYER=1 y MACKY_GPU_LEGACY=1; muestra solo los fallos."

MODOS = {
    "normal": {},
    "mtl": {"MTL_DEBUG_LAYER": "1"},
    "legacy": {"MACKY_GPU_LEGACY": "1"},
}
RE_CAB = re.compile(r"^\s*\d+/\d+ Test\s+#\d+: (\S+) \.+\s*(.*)$")
RE_RESUMEN = re.compile(r"(\d+)% tests passed(?:, (\d+) tests? failed)? out of (\d+)")


def configurar(p):
    p.add_argument("--build-dir", default="build", help="carpeta de CMake (build)")
    p.add_argument("--modo", action="append", choices=list(MODOS) + ["todos"],
                   help="normal, mtl (MTL_DEBUG_LAYER=1), legacy (MACKY_GPU_LEGACY=1); repetible; por defecto todos")
    p.add_argument("-R", dest="regex", metavar="REGEX", help="solo las pruebas que casan (como ctest -R)")
    p.add_argument("--sin-build", action="store_true", help="no compila, solo corre ctest")
    p.add_argument("--espera", type=float, default=900, help="segundos para esperar el turno de otra sesión (900)")
    p.add_argument("--lineas", type=int, default=6, help="líneas de salida por prueba fallida (6)")
    comun.agregar_flags_salida(p)


def correr(cmd, env=None, cwd=None):
    """Ejecuta y devuelve (código, texto) leyendo en streaming a un archivo temporal (no acumula en memoria)."""
    with tempfile.TemporaryFile("w+b") as t:
        try:
            r = subprocess.run(cmd, stdout=t, stderr=subprocess.STDOUT, env=env, cwd=cwd)
            code = r.returncode
        except FileNotFoundError:
            return 127, "no se encontró el comando: %s" % cmd[0]
        t.seek(0)
        return code, t.read().decode("utf-8", errors="replace")


def parsear_ctest(texto):
    """-> (resumen(pasaron,fallaron,total)|None, fallos[{nombre, estado, salida:[...]}])"""
    fallos, actual, resumen = [], None, None
    for l in texto.splitlines():
        m = RE_CAB.match(l)
        if m:
            nombre, resto = m.group(1), m.group(2)
            actual = None
            if not re.match(r"\s*Passed\b|\*+Skipped|Skipped|\*\*\*Not Run \(Disabled\)", resto):
                actual = {"nombre": nombre, "estado": re.sub(r"\s+[\d.]+ sec$", "", resto.replace("*", "").strip()), "salida": []}
                fallos.append(actual)
            continue
        r = RE_RESUMEN.search(l)
        if r:
            total, fall = int(r.group(3)), int(r.group(2) or 0)
            resumen = (total - fall, fall, total)
            actual = None
            continue
        if l.startswith("The following tests FAILED"):
            actual = None
            continue
        if actual is not None and l.strip():
            actual["salida"].append(l.rstrip())
    return resumen, fallos


def ultimas(salida, n):
    # prefiere las líneas con pinta de causa; si no, las últimas
    clave = [l for l in salida if re.search(r"fail|error|assert|expected|mismatch|invalid|\bFAIL\b|segfault|abort", l, re.I)]
    sel = (clave[-n:] if clave else salida[-n:])
    return [l[:200] for l in sel]


def tomar_turno(ruta, espera):
    """Candado compartido entre sesiones (mkdir es atómico). True si se tomó; nunca borra el ajeno."""
    fin = time.monotonic() + espera
    while True:
        try:
            os.mkdir(ruta)
            return True
        except FileExistsError:
            if time.monotonic() >= fin:
                return False
            time.sleep(min(2, max(0.05, fin - time.monotonic())))


def ejecutar(args):
    candado = os.environ.get("MACKY_BENCH_LOCK", "/tmp/macky_bench.lock")
    if not tomar_turno(candado, args.espera):
        print("Otra sesión está compilando o midiendo (%s). No se corrió nada; prueba más tarde o usa --espera." % candado)
        return 3
    try:
        return _ejecutar(args)
    finally:
        os.rmdir(candado)


def _ejecutar(args):
    modos = args.modo or ["todos"]
    if "todos" in modos:
        modos = list(MODOS)
    raiz = comun.raiz_repo()
    bd = args.build_dir if os.path.isabs(args.build_dir) else os.path.join(raiz, args.build_dir)
    L, datos, malo = [], {"build": None, "modos": {}}, 0
    if not args.sin_build:
        code, out = 0, ""
        if not os.path.exists(os.path.join(bd, "CMakeCache.txt")):  # clon nuevo
            code, out = correr(["cmake", "-S", raiz, "-B", bd, "-G", "Ninja"], cwd=raiz)
        if code == 0:
            code, out = correr(["cmake", "--build", bd, "-j"], cwd=raiz)
        datos["build"] = {"codigo": code}
        if code != 0:
            err = [l for l in out.splitlines() if re.search(r"error|Error|undefined|fatal", l)] or out.splitlines()
            L.append("BUILD FALLÓ (código %d). Últimas líneas con error:" % code)
            L += ["  " + l[:220] for l in err[-12:]]
            datos["build"]["errores"] = err[-50:]
            comun.emitir(args, L, L, datos)
            return 2
        L.append("build OK")
    for modo in modos:
        env = dict(os.environ)
        for otras in MODOS.values():  # un modo no hereda las variables de otro
            for k in otras:
                env.pop(k, None)
        env.update(MODOS[modo])
        cmd = ["ctest", "--test-dir", bd, "--output-on-failure"] + (["-R", args.regex] if args.regex else [])
        code, out = correr(cmd, env=env, cwd=raiz)
        resumen, fallos = parsear_ctest(out)
        datos["modos"][modo] = {"codigo": code, "resumen": resumen, "fallos": fallos}
        if resumen is None:
            L.append("[%s] ctest no dio resumen (código %d): %s" % (modo, code, " | ".join(out.strip().splitlines()[-2:])[:200]))
            malo = max(malo, 2)
            continue
        L.append("[%s] %d/%d pasaron, %d fallaron%s" % (modo, resumen[0], resumen[2], resumen[1],
                                                         " (MTL_DEBUG_LAYER=1)" if modo == "mtl" else " (MACKY_GPU_LEGACY=1)" if modo == "legacy" else ""))
        if code != 0 and not fallos and resumen[1] == 0:
            L.append("  ctest salió con código %d sin pruebas fallidas (¿ninguna prueba coincide?)" % code)
            malo = max(malo, 1)
        for f in fallos:
            malo = max(malo, 1)
            L.append("  FALLÓ %s (%s)" % (f["nombre"], f["estado"] or "?"))
            for l in ultimas(f["salida"], args.lineas):
                L.append("    " + l)
        if code != 0:
            malo = max(malo, 1)
    L.append("RESULTADO: %s" % ("todo en verde" if malo == 0 else "hay fallos"))
    comun.emitir(args, L, L, datos)
    return malo
