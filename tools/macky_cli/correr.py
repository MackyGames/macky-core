"""macky correr: lanza un juego, espera en una sola llamada y devuelve un resumen corto.

Reemplaza el ciclo "lanzar en segundo plano, pgrep, sleep, tail del log" que cuesta una ida y vuelta del
agente por cada vistazo. Termina cuando pasa lo primero de: el proceso sale (o se cae), el log muestra
--hasta (éxito) o --fallo, el log se queda quieto --quieto segundos (cuelgue) o se cumple --max.
"""
import glob
import json
import os
import re
import signal
import subprocess
import sys
import time

from . import comun
from . import log as mlog
from .probar import tomar_turno

AYUDA = "Corre un juego (.app o ejecutable) hasta un patrón del log, una caída, un cuelgue o un tope; resume log y caída."

REPORTES = os.path.expanduser("~/Library/Logs/DiagnosticReports")
SENALES = {getattr(signal, n): n for n in dir(signal) if n.startswith("SIG") and not n.startswith("SIG_")}


def configurar(p):
    p.add_argument("objetivo", help="la .app o el ejecutable")
    p.add_argument("argumentos", nargs="*", help="argumentos del juego (después de --)")
    p.add_argument("--env", action="append", default=[], metavar="CLAVE=VALOR", help="variable de entorno (repetible)")
    p.add_argument("--log", metavar="RUTA", help="dónde guardar stdout+stderr (por defecto /tmp/macky_correr/<nombre>.log)")
    p.add_argument("--hasta", metavar="REGEX", help="termina con éxito cuando una línea del log casa")
    p.add_argument("--fallo", metavar="REGEX", help="termina como fallo cuando una línea del log casa")
    p.add_argument("--max", type=float, default=120, metavar="SEG", help="tope de tiempo (120)")
    p.add_argument("--quieto", type=float, default=0, metavar="SEG", help="cuelgue si el log no crece en SEG segundos (0 = no mirar)")
    p.add_argument("--dejar-corriendo", action="store_true", help="con --hasta: no cierra el juego al casar (imprime el pid)")
    p.add_argument("--sin-candado", action="store_true", help="no toma el turno compartido (/tmp/macky_bench.lock)")
    p.add_argument("--espera", type=float, default=600, help="segundos para esperar el turno de otra sesión (600)")
    p.add_argument("--cola", type=int, default=6, help="últimas líneas del log a mostrar (6)")
    comun.agregar_flags_salida(p)


def resolver(objetivo):
    """.app -> Contents/MacOS/<CFBundleExecutable>; si no, el ejecutable tal cual."""
    ruta = comun.expandir(objetivo)
    if ruta.endswith(".app") or os.path.isdir(ruta):
        info = os.path.join(ruta, "Contents", "Info.plist")
        nombre = None
        try:
            import plistlib
            with open(info, "rb") as f:
                nombre = plistlib.load(f).get("CFBundleExecutable")
        except (OSError, ValueError):
            pass
        if not nombre:
            exes = sorted(glob.glob(os.path.join(ruta, "Contents", "MacOS", "*")))
            nombre = os.path.basename(exes[0]) if exes else None
        return os.path.join(ruta, "Contents", "MacOS", nombre) if nombre else None
    return ruta


def reporte_caida(nombre, desde):
    """El .ips más nuevo de este proceso creado después de `desde`: (ruta, [líneas cortas]) o (None, [])."""
    cand = [p for p in glob.glob(os.path.join(REPORTES, nombre + "*.ips")) if os.path.getmtime(p) >= desde - 1]
    if not cand:
        return None, []
    ruta = max(cand, key=os.path.getmtime)
    try:
        with open(ruta, encoding="utf-8", errors="replace") as f:
            f.readline()  # cabecera JSON de una línea
            cuerpo = json.loads(f.read())
    except (OSError, ValueError):
        return ruta, ["(no se pudo leer el reporte)"]
    exc = cuerpo.get("exception", {})
    L = ["excepción: %s %s" % (exc.get("type", "?"), exc.get("signal", "")) + (" — %s" % exc["subtype"] if exc.get("subtype") else "")]
    imagenes = [i.get("name") or os.path.basename(i.get("path", "?")) for i in cuerpo.get("usedImages", [])]
    hilos = cuerpo.get("threads", [])
    fi = cuerpo.get("faultingThread", 0)
    if 0 <= fi < len(hilos):
        for fr in hilos[fi].get("frames", [])[:6]:
            img = imagenes[fr["imageIndex"]] if 0 <= fr.get("imageIndex", -1) < len(imagenes) else "?"
            L.append("  %s  %s+%s" % (img, fr.get("symbol", "?"), fr.get("symbolLocation", fr.get("imageOffset", "?"))))
    return ruta, L


def cerrar(proc, gracia=5):
    """SIGTERM al grupo (el juego guarda y sale), luego SIGKILL si no sale."""
    for sen, espera in ((signal.SIGTERM, gracia), (signal.SIGKILL, 3)):
        if proc.poll() is not None:
            return
        try:
            os.killpg(proc.pid, sen)
        except (ProcessLookupError, PermissionError):  # ya salió (macOS da EPERM con el líder zombi)
            return
        try:
            proc.wait(espera)
        except subprocess.TimeoutExpired:
            pass


def vigilar(proc, ruta_log, hasta, fallo, maximo, quieto):
    """Lee el log en streaming mientras el proceso corre. -> (motivo, línea que casó o None)."""
    t0 = ultimo = time.monotonic()
    pos, resto = 0, b""
    while True:
        try:
            with open(ruta_log, "rb") as f:
                f.seek(pos)
                nuevo = f.read()
        except OSError:
            nuevo = b""
        if nuevo:
            pos += len(nuevo)
            ultimo = time.monotonic()
            trozos = (resto + nuevo).split(b"\n")
            resto = trozos.pop()
            for raw in trozos:
                txt = raw.decode("utf-8", errors="replace")
                if fallo and fallo.search(txt):
                    return "fallo", txt
                if hasta and hasta.search(txt):
                    return "hasta", txt
        if proc.poll() is not None:
            if resto:
                txt = resto.decode("utf-8", errors="replace")
                if fallo and fallo.search(txt):
                    return "fallo", txt
                if hasta and hasta.search(txt):
                    return "hasta", txt
            return "salió", None
        ahora = time.monotonic()
        if quieto and ahora - ultimo >= quieto:
            return "quieto", None
        if ahora - t0 >= maximo:
            return "tope", None
        time.sleep(0.2)


def cola(ruta, n):
    try:
        with open(ruta, "rb") as f:
            f.seek(0, 2)
            f.seek(max(0, f.tell() - 64 * 1024))
            lineas = f.read().decode("utf-8", errors="replace").splitlines()
        return [l[:200] for l in lineas[-n:]] if n > 0 else []
    except OSError:
        return []


def pasos_guion(ruta):
    """Líneas MACKY_GUION del log (macky/guion.hpp, docs/guion.md): inicio, ok/fallo de cada paso y fin. De las
    líneas "va" solo queda la última si el guion no llegó a "fin" (dice dónde se quedó)."""
    try:
        with open(ruta, encoding="utf-8", errors="replace") as f:
            todas = [l.rstrip("\n") for l in f if l.startswith("MACKY_GUION")]
    except OSError:
        return []
    L = [l for l in todas if not re.match(r"MACKY_GUION paso \d+ va ", l)]
    if todas and not any(l.startswith("MACKY_GUION fin") for l in todas):
        va = [l for l in todas if re.match(r"MACKY_GUION paso \d+ va ", l)]
        if va:
            L.append(va[-1] + "   <- aquí se quedó")
    return [l[:220] for l in L]


def ejecutar(args):
    exe = resolver(args.objetivo)
    if not exe or not os.path.isfile(exe) or not os.access(exe, os.X_OK):
        print("no es un ejecutable ni una .app con ejecutable: %s" % args.objetivo)
        return 2
    env = dict(os.environ)
    for kv in args.env:
        if "=" not in kv:
            print("--env espera CLAVE=VALOR: %s" % kv)
            return 2
        k, v = kv.split("=", 1)
        env[k] = v
    try:
        hasta = re.compile(args.hasta) if args.hasta else None
        fallo = re.compile(args.fallo) if args.fallo else None
    except re.error as e:
        print("regex inválida: %s" % e)
        return 2
    nombre = os.path.basename(exe)
    ruta_log = comun.expandir(args.log) if args.log else os.path.join("/tmp/macky_correr", nombre + ".log")
    os.makedirs(os.path.dirname(ruta_log), exist_ok=True)

    candado = None if args.sin_candado else os.environ.get("MACKY_BENCH_LOCK", "/tmp/macky_bench.lock")
    if candado and not tomar_turno(candado, args.espera):
        print("Otra sesión está compilando o midiendo (%s). No se corrió nada; prueba más tarde, usa --espera o --sin-candado." % candado)
        return 3
    try:
        return _correr(args, exe, nombre, env, ruta_log, hasta, fallo)
    finally:
        if candado:
            os.rmdir(candado)


def _correr(args, exe, nombre, env, ruta_log, hasta, fallo):
    inicio = time.time()
    with open(ruta_log, "wb") as salida:
        proc = subprocess.Popen([exe] + list(args.argumentos), stdout=salida, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                env=env, cwd=os.path.dirname(exe), start_new_session=True)
    t0 = time.monotonic()
    motivo, linea = vigilar(proc, ruta_log, hasta, fallo, args.max, args.quieto)
    dur = time.monotonic() - t0
    sigue = False
    if motivo == "hasta" and args.dejar_corriendo:
        sigue = True
    elif proc.poll() is None:
        cerrar(proc)
    codigo = proc.returncode

    caida_ruta, caida = (None, [])
    if motivo == "salió" and codigo is not None and codigo != 0:
        time.sleep(1.5)  # ReportCrash escribe el .ips un poco después de que el proceso muere
        caida_ruta, caida = reporte_caida(nombre, inicio)

    if motivo == "salió":
        if codigo is not None and codigo < 0:
            estado, malo = "SE CAYÓ con %s" % SENALES.get(-codigo, "señal %d" % -codigo), True
        elif codigo:
            estado, malo = "salió con código %d" % codigo, True
        else:
            estado, malo = "salió normal (código 0)", bool(hasta)  # esperaba ver --hasta y no apareció
            if hasta:
                estado += ", sin ver --hasta"
    elif motivo == "hasta":
        estado, malo = "OK: el log mostró --hasta" + ("; sigue corriendo (pid %d)" % proc.pid if sigue else "; cerrado"), False
    elif motivo == "fallo":
        estado, malo = "FALLO: el log mostró --fallo; cerrado", True
    elif motivo == "quieto":
        estado, malo = "COLGADO: el log no creció en %gs; cerrado" % args.quieto, True
    else:
        estado, malo = "TOPE de %gs sin terminar; cerrado" % args.max, bool(hasta)

    grupos, total, _ = mlog.agrupar(mlog.leer(ruta_log))
    errores = sorted([g for g in grupos if g["error"]], key=lambda g: (-g["cuenta"], g["primera"]))
    filas = mlog.cargar_sintomas(os.path.join(comun.raiz_repo(), "docs", "sintomas.md")) or []
    coin = mlog.coincidencias(errores, filas) if filas else []

    guion = pasos_guion(ruta_log)

    def armar(completo):
        L = ["%s — %s en %.1fs" % (nombre, estado, dur)]
        if linea:
            L.append("  línea: %s" % linea.strip()[:200])
        L.append("log: %s (%d líneas, %d patrones de error)" % (ruta_log, total, len(errores)))
        for g in (errores if completo else errores[:5]):
            L.append(mlog._fmt(g, 400 if completo else 140))
        if not completo and len(errores) > 5:
            L.append("  ... %d patrones de error más (tools/macky log %s)" % (len(errores) - 5, ruta_log))
        for c in coin[: (None if completo else 3)]:
            L.append("  sintomas.md:%d  %s" % (c["sintomas_linea"], c["sintoma"][:100]))
        if caida_ruta:
            L.append("caída: %s" % caida_ruta)
            L += ["  " + x for x in caida]
        if guion:
            L.append("guion:")
            L += ["  " + x for x in (guion if completo else guion[-40:])]
        t = cola(ruta_log, args.cola)
        if t:
            L.append("últimas líneas:")
            L += ["  " + x for x in t]
        return L

    datos = {"ejecutable": exe, "motivo": motivo, "estado": estado, "segundos": round(dur, 2), "codigo": codigo,
             "pid": proc.pid if sigue else None, "linea": linea, "log": ruta_log, "lineas_log": total,
             "errores": errores[:50], "sintomas": coin, "guion": guion, "caida": {"reporte": caida_ruta, "resumen": caida}}
    comun.emitir(args, armar(False), armar(True), datos)
    return 1 if malo else 0
