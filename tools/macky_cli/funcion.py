"""macky funcion: ficha de una función del ejecutable (decompilado, llamadas, strings, imports).

Lee <re>/*-decomp-full.c y <re>/xrefs.sqlite sin modificarlos. Lo que falte se decompila al vuelo con
tools/ghidra/ejecutar.sh, que trabaja sobre un clon del proyecto.
"""
import glob
import json
import mmap
import os
import re
import sqlite3
import subprocess
import sys
import tempfile
import urllib.parse

AYUDA = "muestra una función del ejecutable: código, quién la llama, a quién llama, strings e imports"

EJECUTAR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ghidra", "ejecutar.sh")
MAX_LINEAS = 40
CABECERA = re.compile(rb"^// ==== ([0-9a-f]{8,16}) ([^\r\n]*)", re.M)


class Error(Exception):
    pass


def configurar(parser):
    parser.add_argument("direccion", help="0x… (puede caer en medio de una función) o FUN_…")
    parser.add_argument("--re", dest="re_dir", default="re", help="carpeta re/ del juego (por defecto ./re)")
    parser.add_argument("--completo", action="store_true", help="sin recortar")
    parser.add_argument("--json", action="store_true", help="salida JSON con todo")
    grupo = parser.add_mutually_exclusive_group()
    grupo.add_argument("--ghidra", action="store_true", help="ignora los exports y decompila con Ghidra")
    grupo.add_argument("--sin-ghidra", action="store_true", help="nunca abre Ghidra")


def parsear_direccion(texto):
    m = re.fullmatch(r"(?:FUN_|thunk_FUN_|LAB_|0[xX])?([0-9a-fA-F]{1,16})", texto.strip())
    if not m:
        raise Error("dirección no válida: %s" % texto)
    return int(m.group(1), 16)


def hexa(n):
    return "%08x" % n


# ---------- export .c ----------

def buscar_export(re_dir):
    """Ruta del export más reciente, o None."""
    rutas = glob.glob(os.path.join(glob.escape(re_dir), "*-decomp-full.c"))
    return max(rutas, key=os.path.getmtime) if rutas else None


def leer_del_export(ruta, entrada):
    """Código C de la función que empieza en `entrada`, o None. Bisección con mmap: no carga el archivo."""
    if os.path.getsize(ruta) == 0:
        return None
    with open(ruta, "rb") as fh, mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ) as mm:
        lo, hi = 0, len(mm)
        while lo < hi:
            medio = (lo + hi) // 2
            m = CABECERA.search(mm, medio)
            if m is None or m.start() >= hi:
                hi = medio
            elif int(m.group(1), 16) < entrada:
                lo = m.end()
            else:
                hi = medio
        m = CABECERA.search(mm, lo)
        if m is None or int(m.group(1), 16) != entrada:
            # Export sin orden numérico: búsqueda lineal.
            marca = b"// ==== %s " % hexa(entrada).encode()
            i = 0 if mm[:len(marca)] == marca else mm.find(b"\n" + marca) + 1
            if i == 0 and mm[:len(marca)] != marca:
                return None
            m = CABECERA.search(mm, i)
        sig = mm.find(b"\n// ==== ", m.end())
        cuerpo = mm[m.end():sig if sig >= 0 else len(mm)]
    return cuerpo.decode("utf-8", "replace").strip("\r\n")


# ---------- xrefs.sqlite ----------

def abrir_sqlite(re_dir):
    ruta = os.path.join(os.path.abspath(re_dir), "xrefs.sqlite")
    if not os.path.isfile(ruta):
        return None
    try:
        db = sqlite3.connect("file:%s?mode=ro" % urllib.parse.quote(ruta), uri=True)
        db.execute("SELECT addr FROM functions LIMIT 1")
        return db
    except sqlite3.DatabaseError as e:
        print("aviso: no pude leer %s: %s" % (ruta, e), file=sys.stderr)
        return None


def resolver(db, dirn):
    """(entrada, seguro). Con la tabla ranges es exacto; sin ella, se usan sitios conocidos y el tamaño."""
    h = hexa(dirn)
    if db.execute("SELECT 1 FROM functions WHERE addr=?", (h,)).fetchone():
        return dirn, True
    if db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ranges'").fetchone():
        f = db.execute("SELECT func, fin FROM ranges WHERE length(ini)=? AND ini<=? ORDER BY ini DESC LIMIT 1",
                       (len(h), h)).fetchone()
        if f and int(f[1], 16) >= dirn:
            return int(f[0], 16), True
        return None, True
    for tabla, col in (("calls", "caller"), ("string_refs", "func"), ("import_refs", "func")):
        f = db.execute("SELECT %s FROM %s WHERE site=? AND %s<>'' LIMIT 1" % (col, tabla, col), (h,)).fetchone()
        if f:
            return int(f[0], 16), True
    f = db.execute("SELECT addr, size FROM functions WHERE length(addr)=? AND addr<=? ORDER BY addr DESC LIMIT 1",
                   (len(h), h)).fetchone()
    if not f:
        return None, False
    # size suma bytes: si el cuerpo tiene huecos, el rango puede mentir. Por eso nunca es seguro.
    return (int(f[0], 16), False) if dirn < int(f[0], 16) + int(f[1]) else (None, False)


def datos_sqlite(db, entrada):
    h = hexa(entrada)
    f = db.execute("SELECT name, namespace, size, thunk FROM functions WHERE addr=?", (h,)).fetchone()
    if f is None:
        return None

    def vecinos(col, otra):
        q = ("SELECT c.%s, COALESCE(f.name,''), COUNT(*), MIN(c.site) FROM calls c LEFT JOIN functions f ON f.addr=c.%s "
             "WHERE c.%s=? GROUP BY c.%s ORDER BY COUNT(*) DESC, c.%s" % (otra, otra, col, otra, otra))
        return [{"dir": a, "nombre": n, "veces": v, "sitio": s} for a, n, v, s in db.execute(q, (h,))]

    return {
        "dir": h, "nombre": f[0], "espacio": f[1], "bytes": int(f[2] or 0), "thunk": bool(int(f[3] or 0)),
        "llamadores": vecinos("callee", "caller"), "llama_a": vecinos("caller", "callee"),
        "strings": [{"dir": a, "texto": t or "", "sitio": s} for a, t, s in db.execute(
            "SELECT r.str_addr, s.str, MIN(r.site) FROM string_refs r LEFT JOIN strings s ON s.addr=r.str_addr "
            "WHERE r.func=? GROUP BY r.str_addr ORDER BY MIN(r.site)", (h,))],
        "imports": [{"nombre": i, "veces": v} for i, v in db.execute(
            "SELECT import, COUNT(DISTINCT site) FROM import_refs WHERE func=? GROUP BY import ORDER BY import", (h,))],
        "vtables": [{"clase": c, "dir": v, "slot": s} for c, v, s in db.execute(
            "SELECT class, vtable, slot FROM vtables WHERE func=? ORDER BY vtable, slot", (h,))],
    }


# ---------- Ghidra ----------

def hay_proyecto(re_dir):
    return any(os.path.isdir(os.path.join(re_dir, p)) for p in ("ghidra-full", "ghidra-proj"))


def desde_ghidra(re_dir, dirn):
    """Ficha y código con Ghidra, o (None, None) si ninguna función contiene la dirección."""
    if not hay_proyecto(re_dir):
        raise Error("no hay proyecto de Ghidra en %s: corre tools/ghidra/importar.sh" % re_dir)
    print("decompilando con Ghidra…", file=sys.stderr)
    with tempfile.TemporaryDirectory(prefix="macky-funcion.") as tmp:
        salida = os.path.join(tmp, "f.tsv")
        p = subprocess.run([EJECUTAR, "--re", re_dir, "Funcion.java", salida, hexa(dirn)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, errors="replace")
        if p.returncode != 0 or not os.path.isfile(salida):
            raise Error("Ghidra falló: %s" % (p.stderr.strip() or "sin detalle"))
        with open(salida, encoding="utf-8", errors="replace") as fh:
            return leer_tsv(fh.read())


def leer_tsv(texto):
    cabeza, _, codigo = texto.partition("@@C\n")
    d, vecinos, strs, imps = None, {"caller": {}, "callee": {}}, {}, {}
    for linea in cabeza.splitlines():
        c = linea.split("\t")
        if c[0] == "func":
            d = {"dir": c[1], "nombre": c[2], "espacio": c[3], "bytes": int(c[4]), "thunk": c[5] == "1"}
        elif c[0] in vecinos:
            v = vecinos[c[0]].setdefault(c[1], {"dir": c[1], "nombre": c[2], "veces": 0, "sitio": c[3]})
            v["veces"] += 1
        elif c[0] == "string":
            strs.setdefault(c[1], {"dir": c[1], "texto": c[2], "sitio": c[3]})
        elif c[0] == "import":
            imps.setdefault(c[1], set()).add(c[2])
    if d is None:
        return None, None

    def orden(v):
        return sorted(v.values(), key=lambda x: (-x["veces"], x["dir"]))

    d.update(llamadores=orden(vecinos["caller"]), llama_a=orden(vecinos["callee"]), strings=list(strs.values()),
             imports=[{"nombre": n, "veces": len(s)} for n, s in sorted(imps.items())], vtables=[])
    return d, codigo.strip("\r\n")


# ---------- consulta y salida ----------

def consultar(re_dir, dirn, forzar_ghidra=False, sin_ghidra=False):
    if not os.path.isdir(re_dir):
        raise Error("no existe %s (usa --re <juego>/re)" % re_dir)
    ficha = codigo = None
    avisos = []
    if not forzar_ghidra:
        db = abrir_sqlite(re_dir)
        export = buscar_export(re_dir)
        entrada, seguro = dirn, True
        if db is not None:
            try:
                entrada, seguro = resolver(db, dirn)
                if entrada is not None:
                    ficha = datos_sqlite(db, entrada)
            except sqlite3.DatabaseError as e:
                avisos.append("xrefs.sqlite no se pudo consultar: %s" % e)
                entrada, seguro, ficha = dirn, True, None
            finally:
                db.close()
        if export and entrada is not None:
            codigo = leer_del_export(export, entrada)
        if ficha and not seguro:
            avisos.append("función deducida por tamaño (xrefs.sqlite sin tabla ranges); confirma con --ghidra")
        # Con un xrefs exacto que dice "ninguna función", Ghidra diría lo mismo.
        if ficha is None and entrada is None and seguro:
            return None
    if (ficha is None or codigo is None) and not sin_ghidra:
        motivo = None
        try:
            f2, c2 = desde_ghidra(re_dir, dirn)
        except Error as e:
            if ficha is None and codigo is None:
                raise
            f2 = c2 = None
            motivo = str(e)
        if f2 is not None:
            # La ficha de Ghidra manda si la de sqlite es de otra función.
            if ficha is None or ficha["dir"] != f2["dir"]:
                ficha, avisos = f2, []
            codigo = c2
        elif motivo:
            avisos.append(motivo.splitlines()[0])
    if ficha is None and codigo is None:
        return None
    if ficha is None:
        avisos.append("sin xrefs.sqlite: no hay llamadas, strings ni imports")
        ficha = {"dir": hexa(dirn), "nombre": "FUN_" + hexa(dirn), "espacio": "", "bytes": 0, "thunk": False,
                 "llamadores": [], "llama_a": [], "strings": [], "imports": [], "vtables": []}
    if codigo is None:
        avisos.append("sin decompilado")
    ficha.update(consulta=hexa(dirn), codigo=codigo, avisos=avisos)
    return ficha


def formatear(f, completo=False):
    nombre = (f["espacio"] + "::" if f["espacio"] else "") + f["nombre"]
    lineas = ["0x%s %s%s%s" % (f["dir"], nombre, " · %d bytes" % f["bytes"] if f["bytes"] else "",
                               " · thunk" if f["thunk"] else "")]
    if f["consulta"] != f["dir"]:
        lineas[0] += " (contiene 0x%s)" % f["consulta"]
    lineas += ["aviso: " + a for a in f["avisos"]]

    def lista(titulo, filas, tope):
        if not filas:
            return
        n = len(filas) if completo else tope
        lineas.append("%s (%d):" % (titulo, len(filas)))
        lineas.extend("  " + x for x in filas[:n])
        if len(filas) > n:
            lineas.append("  … %d más" % (len(filas) - n))

    def vecino(v):
        return "0x%s %s%s" % (v["dir"], v["nombre"], " ×%d" % v["veces"] if v["veces"] > 1 else "")

    def corto(s):
        s = json.dumps(s, ensure_ascii=False)
        return s if completo or len(s) <= 90 else s[:89] + "…"

    lista("la llaman", [vecino(v) for v in f["llamadores"]], 5)
    lista("llama a", [vecino(v) for v in f["llama_a"]], 5)
    lista("strings", ["0x%s %s" % (s["dir"], corto(s["texto"])) for s in f["strings"]], 4)
    if f["imports"]:
        nombres = [i["nombre"] for i in f["imports"]]
        n = len(nombres) if completo else 8
        lineas.append("imports (%d): %s%s" % (len(nombres), ", ".join(nombres[:n]), ", …" if len(nombres) > n else ""))
    lista("vtables", ["%s slot %s" % (v["clase"], v["slot"]) for v in f["vtables"]], 2)
    if f["codigo"]:
        cod = [x for x in f["codigo"].split("\n") if x.strip()]
        lineas.append("código (%d líneas):" % len(cod))
        hueco = MAX_LINEAS - len(lineas) - 1
        if completo or len(cod) <= hueco:
            lineas += cod
        else:
            lineas += cod[:max(hueco, 0)] + ["… faltan %d líneas: usa --completo" % (len(cod) - max(hueco, 0))]
    return "\n".join(lineas)


def ejecutar(args):
    try:
        f = consultar(args.re_dir, parsear_direccion(args.direccion), args.ghidra, args.sin_ghidra)
    except Error as e:
        print("macky funcion: %s" % e, file=sys.stderr)
        return 2
    if f is None:
        print("macky funcion: ninguna función contiene %s" % args.direccion, file=sys.stderr)
        return 1
    print(json.dumps(f, ensure_ascii=False, indent=2) if args.json else formatear(f, args.completo))
    return 0
