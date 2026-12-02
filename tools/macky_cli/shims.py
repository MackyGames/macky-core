"""Extrae de src/ qué imports de Windows implementa macky-core (sin lista a mano).

Fuente real: las llamadas que registran manejadores en los ejecutores híbridos.
  x86: X86HybridExecutor::RegisterImportHandler("Nombre", lambda)   (src/x86_recomp/)
       además, imports que x86_lifter.cpp resuelve en línea (`imp.function_name == "X"`)
  x64: X64HybridExecutor::RegisterImport("[dll!]Nombre", lambda), el alias local `reg(...)`
       y RegisterSyscall("NtX") (src/x64_recomp/)
El nombre se busca solo por función en x86 (el registro no guarda la DLL) y por `dll!función`
o función en x64.

Estados: implementado | parcial (el manejador dice en su texto "no implementado"/"no soportado")
| stub (el manejador solo saca argumentos y devuelve una constante). Es una heurística sobre el
texto del manejador: lo que no es lambda literal se cuenta como implementado.

Límites declarados (ver `no_resueltos`): nombres calculados en ejecución (tablas de estructuras,
concatenaciones que no sean base+sufijo) no se pueden leer del texto.
"""
import os
import re

from . import comun

ARQ_POR_CARPETA = (("x86_recomp", "x86"), ("x64_recomp", "x64"))
RE_LLAMADA = {
    "x86": re.compile(r"\bRegisterImportHandler\s*\("),
    "x64": re.compile(r"(?<![\w.>])(?:ex_?\.|e\.|exec\.|this->)?(?:RegisterImport|reg)\s*\(|\bRegisterSyscall\s*\("),
}
MARCAS_PARCIAL = re.compile(r"no implementad|not implemented|no soportad|not supported|unsupported|sin soporte", re.I)


def quitar_comentarios(src):
    """Reemplaza comentarios por espacios (conserva saltos de línea y posiciones)."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1])
            i = j + 1
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def cerrar(src, i, abre, cierra):
    """Índice del cierre que empareja el `abre` en src[i] (respeta cadenas); -1 si no hay."""
    prof, n = 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            i += 1
            while i < n and src[i] != c:
                i += 2 if src[i] == "\\" else 1
        elif c == abre:
            prof += 1
        elif c == cierra:
            prof -= 1
            if prof == 0:
                return i
        i += 1
    return -1


def partir_args(src, ini, fin):
    """Parte src[ini:fin] por comas de nivel 0."""
    args, prof, cur, i = [], 0, ini, ini
    while i < fin:
        c = src[i]
        if c == '"' or c == "'":
            i += 1
            while i < fin and src[i] != c:
                i += 2 if src[i] == "\\" else 1
        elif c in "({[":
            prof += 1
        elif c in ")}]":
            prof -= 1
        elif c == "," and prof == 0:
            args.append((cur, i))
            cur = i + 1
        i += 1
    args.append((cur, fin))
    return args


RE_LIT = re.compile(r'"((?:[^"\\]|\\.)*)"')


def literales(txt):
    return [m.group(1) for m in RE_LIT.finditer(txt)]


def lista_de(src, ident, pos):
    """Literales de la lista sobre la que itera `for (... ident : lista)` justo antes de pos, o de una
    tabla con nombre declarada en el archivo. None si no se puede leer."""
    previo = src[max(0, pos - 900):pos]
    ms = list(re.finditer(r"for\s*\(\s*[^;:{}]*?\b" + re.escape(ident) + r"\s*:\s*(\{[^}]*\}|[\w:]+)\s*\)", previo))
    if not ms:
        return None
    destino = ms[-1].group(1)
    if destino.startswith("{"):
        return literales(destino)
    m = re.search(r"\b" + re.escape(destino.split("::")[-1]) + r"\b[^;{=]*=\s*\{", src)
    if not m:
        return None
    fin = cerrar(src, m.end() - 1, "{", "}")
    return literales(src[m.end() - 1:fin]) if fin > 0 else None


def tabla_campo(src, var, pos):
    """Primer literal de cada entrada `{"nombre", ...}` de la tabla sobre la que itera `for (... var : TABLA)`."""
    previo = src[max(0, pos - 1500):pos]
    ms = list(re.finditer(r"for\s*\(\s*[^;:{}]*?\b" + re.escape(var) + r"\s*:\s*(\w+)\s*\)", previo))
    if not ms:
        return None
    m = re.search(r"\b" + re.escape(ms[-1].group(1)) + r"\b\s*\[[^\]]*\]\s*=\s*\{", src)
    if not m:
        return None
    fin = cerrar(src, m.end() - 1, "{", "}")
    if fin < 0:
        return None
    nombres, i = [], m.end()
    while i < fin:
        if src[i] == "{":
            j = cerrar(src, i, "{", "}")
            lit = RE_LIT.search(src[i:j])
            if lit:
                nombres.append(lit.group(1))
            i = j
        i += 1
    return nombres or None


def nombres_de(src, a_ini, a_fin, pos):
    """Resuelve el primer argumento a una lista de nombres, o None si no se puede."""
    txt = src[a_ini:a_fin].strip()
    base = re.search(r"std::string\(\s*(\w+)\s*\)", txt)
    if base:
        bases = lista_de(src, base.group(1), pos)
        suf = literales(txt) or [""]
        return [b + s for b in bases for s in suf] if bases else None
    lits = literales(txt)
    if lits:
        return lits
    campo = re.match(r"(\w+)\.(\w+)$", txt)
    if campo:
        return tabla_campo(src, campo.group(1), pos)
    ident = re.match(r"(\w+)(?:\.c_str\(\))?$", txt)
    if ident:
        v = ident.group(1)
        lst = lista_de(src, v, pos)
        if lst is not None:
            return lst
        # std::string v = std::string("pfx") + (T.campo + K);  -> pfx + nombre[K:]
        m = re.search(r"std::string\s+" + v + r'\s*=\s*std::string\("([^"]*)"\)\s*\+\s*\(\s*(\w+)\.\w+\s*\+\s*(\d+)\s*\)',
                      src[max(0, pos - 900):pos])
        if m:
            base = tabla_campo(src, m.group(2), pos)
            return [m.group(1) + b[int(m.group(3)):] for b in base] if base else None
    return None


def clasificar(cuerpo):
    """'stub' si el manejador solo saca argumentos y devuelve constante; 'parcial' si declara no soportar algo."""
    if cuerpo is None:
        return "implementado"
    if MARCAS_PARCIAL.search(cuerpo):
        return "parcial"
    t = re.sub(r"\s+", " ", cuerpo)
    # for (int i = 0; i < N; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
    t = re.sub(r"for \(int \w+ = 0; \w+ < \d+; \+\+\w+\) \{[^{}]*Pop32[^{}]*\}", "", t)
    perm = [
        r"u?int(?:8|16|32|64)_t [\w\[\]=\s,{}0-9]+;",
        r"\(void\)\s*\w+(?:\s*;\s*\(void\)\s*\w+)*;",
        r"if \(!?\w+\.Pop32\([^()]*\)(?: \|\| !?\w+\.Pop32\([^()]*\))*\) return false;",
        r"cpu\.regs\[0\] = (?:0x[0-9a-fA-F]+|\d+)[uU]?;",
        r"cpu\.regs\[0\] = \(\w+ != 0\) \? 1u : 0u;",
        r"Ret\(cpu, (?:0x[0-9a-fA-F]+|\d+)(?:u|ull|ULL)?\);",
        r"cpu\.gpr\[X64CpuState::RAX\] = (?:0x[0-9a-fA-F]+|\d+)(?:u|ull)?;",
        r"return (?:true|false);",
    ]
    prev = None
    while prev != t:
        prev = t
        for p in perm:
            t = re.sub(p, "", t).strip()
    t = t.strip(" ;{}")
    return "stub" if t == "" and "regs[0]" in cuerpo or (t == "" and "Ret(" in cuerpo) else "implementado"


def cuerpo_lambda(src, ini, fin):
    """Texto del cuerpo del lambda dentro de src[ini:fin] o None si no es un lambda con llaves."""
    m = re.search(r"\]\s*\([^()]*\)\s*(?:->\s*\w+\s*)?\{", src[ini:fin])
    if not m:
        return None
    b = ini + m.end() - 1
    e = cerrar(src, b, "{", "}")
    return src[b + 1:e] if 0 < e <= fin else None


RE_DEF = re.compile(r"^(?!\s|#|namespace|\}|using|template|struct|class|enum)[^\n;]*?\b(\w+)\s*\([^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{", re.M)


def funciones(src):
    """[(nombre, inicio, fin)] de las funciones definidas en columna 0 (incluye métodos `Clase::Nombre`)."""
    out = []
    for m in RE_DEF.finditer(src):
        ab = m.end() - 1
        fin = cerrar(src, ab, "{", "}")
        if fin > 0:
            out.append((m.group(1), ab, fin))
    return out


def funcion_en(funcs, pos):
    for nombre, a, b in funcs:
        if a <= pos <= b:
            return nombre
    return None


def aplicar(res, pendientes, funcs_por_archivo, srcs):
    """Vuelca los registros a res. En x86 respeta el orden real: el último registro gana, y el orden sale de
    las llamadas de RegisterBuiltinShims (un shim posterior reemplaza al anterior). x64 no repite nombres."""
    for rec in pendientes["x64"]:
        res["x64"][rec["clave"]] = rec["info"]
    regs = pendientes["x86"]
    por_func = {}
    for r in regs:
        por_func.setdefault(r["func"], []).append(r)
    defs = {}
    for rel, fs in funcs_por_archivo.items():
        if rel.startswith("src/x86_recomp/"):
            for nombre, a, b in fs:
                defs.setdefault(nombre, []).append((rel, a, b))
    visto, secuencia = set(), []

    def visitar(nombre):
        if nombre in visto or nombre not in defs:
            return
        visto.add(nombre)
        for rel, a, b in defs[nombre]:
            eventos = [(r["pos"], "reg", r) for r in por_func.get(nombre, []) if r["archivo"] == rel]
            cuerpo = srcs[rel][a:b]
            for c in re.finditer(r"\b(Register\w+|Install\w+)\s*\(", cuerpo):
                if c.group(1) != nombre:
                    eventos.append((a + c.start(), "call", c.group(1)))
            for _, tipo, x in sorted(eventos, key=lambda e: e[0]):
                if tipo == "reg":
                    secuencia.append(x)
                else:
                    visitar(x)

    visitar("RegisterBuiltinShims")
    usados = {id(r) for r in secuencia}
    resto = [r for r in regs if id(r) not in usados]
    res["sin_alcanzar"] = len(resto)
    res["orden"] = "RegisterBuiltinShims" if secuencia else "orden de archivo (no se encontró RegisterBuiltinShims)"
    # lo que no se alcanza desde RegisterBuiltinShims (p. ej. dinput8, ddraw, d3d9) va primero y solo puede perder
    for rec in resto + secuencia:
        prev = res["x86"].get(rec["clave"])
        res["x86"][rec["clave"]] = dict(rec["info"])
        if prev and prev["estado"] != rec["info"]["estado"]:
            res["x86"][rec["clave"]]["antes"] = prev["estado"]


def extraer(raiz=None):
    """-> {"x86": {nombre: info}, "x64": {clave: info}, "no_resueltos": [...], "archivos": n}"""
    raiz = raiz or comun.raiz_repo()
    res = {"x86": {}, "x64": {}, "no_resueltos": [], "registros": 0, "orden": "", "sin_alcanzar": 0}
    pendientes = {"x86": [], "x64": []}
    funcs_por_archivo, srcs = {}, {}
    for carpeta, arq in ARQ_POR_CARPETA:
        d = os.path.join(raiz, "src", carpeta)
        if not os.path.isdir(d):
            continue
        for nombre in sorted(os.listdir(d)):
            if not nombre.endswith((".cpp", ".mm", ".hpp")):
                continue
            ruta = os.path.join(d, nombre)
            with open(ruta, encoding="utf-8", errors="replace") as f:
                src = quitar_comentarios(f.read())
            rel = "src/%s/%s" % (carpeta, nombre)
            srcs[rel] = src
            funcs = funciones(src)
            for m in RE_LLAMADA[arq].finditer(src):
                ap = m.end() - 1
                if src[max(0, m.start() - 12):m.start()].strip().endswith(("void", "bool", "auto")):
                    continue  # definición o declaración, no llamada
                cp = cerrar(src, ap, "(", ")")
                if cp < 0:
                    continue
                args = partir_args(src, ap + 1, cp)
                if len(args) < 2 or not src[args[0][0]:args[0][1]].strip():
                    continue
                linea = src.count("\n", 0, m.start()) + 1
                nombres = nombres_de(src, args[0][0], args[0][1], m.start())
                res["registros"] += 1
                arg0 = src[args[0][0]:args[0][1]].strip()
                if not nombres and re.fullmatch(r"\w+", arg0 or "-") and re.search(
                        r"(?:const\s+std::string&|const\s+char\*|std::string)\s+" + arg0 + r"\b", src[max(0, m.start() - 700):m.start()]):
                    res["registros"] -= 1  # envoltorio genérico (el nombre es un parámetro): sus llamadas se leen aparte
                    continue
                if not nombres:
                    res["no_resueltos"].append("%s:%d  %s" % (rel, linea, re.sub(r"\s+", " ", src[args[0][0]:args[0][1]].strip())[:60]))
                    continue
                es_syscall = m.group(0).startswith("RegisterSyscall")
                estado = clasificar(cuerpo_lambda(src, args[1][0], cp)) if not es_syscall else "implementado"
                for n in nombres:
                    if es_syscall:
                        n = "ntdll.dll!Nt" + n[2:]
                    dll, fn = (n.split("!", 1) if "!" in n else (None, n))
                    clave = fn if arq == "x86" else (dll.lower() + "!" + fn if dll else fn)
                    pendientes[arq].append({"clave": clave, "info": {"estado": estado, "archivo": rel, "linea": linea, "dll": dll, "funcion": fn},
                                            "archivo": rel, "func": funcion_en(funcs, m.start()), "pos": m.start()})
            funcs_por_archivo[rel] = funcs
    aplicar(res, pendientes, funcs_por_archivo, srcs)
    # x64: envoltorios de la familia printf: RegisterSprintf<char>(ex, "nombre", ...)
    ruta = os.path.join(raiz, "src", "x64_recomp", "x64_printf.cpp")
    if os.path.exists(ruta):
        with open(ruta, encoding="utf-8", errors="replace") as f:
            src = quitar_comentarios(f.read())
        for m in re.finditer(r'\bRegister\w+(?:<[^>]*>)?\(\s*ex\s*,\s*"([^"]+)"', src):
            res["x64"].setdefault(m.group(1), {"estado": "implementado", "archivo": "src/x64_recomp/x64_printf.cpp",
                                              "linea": src.count("\n", 0, m.start()) + 1, "dll": None, "funcion": m.group(1)})
    # x86: el lifter resuelve algunos imports en línea
    ruta = os.path.join(raiz, "src", "x86_recomp", "x86_lifter.cpp")
    if os.path.exists(ruta):
        with open(ruta, encoding="utf-8", errors="replace") as f:
            src = quitar_comentarios(f.read())
        for m in re.finditer(r'imp\.function_name\s*==\s*"([^"]+)"', src):
            res["x86"].setdefault(m.group(1), {"estado": "implementado", "archivo": "src/x86_recomp/x86_lifter.cpp",
                                              "linea": src.count("\n", 0, m.start()) + 1, "dll": None, "funcion": m.group(1),
                                              "nota": "en línea en el lifter"})
    return res


def ordinales_x86(raiz=None):
    """{dll: {ordinal: nombre}} leído de la tabla que el cargador x86 (pe_loader.cpp) usa para los imports por ordinal."""
    raiz = raiz or comun.raiz_repo()
    ruta = os.path.join(raiz, "src", "x86_recomp", "pe_loader.cpp")
    res, dlls = {}, []
    if not os.path.exists(ruta):
        return res
    with open(ruta, encoding="utf-8", errors="replace") as f:
        src = quitar_comentarios(f.read())
    for linea in src.splitlines():
        d = re.findall(r'lower_dll == "([^"]+)"', linea)
        if d:
            dlls = d
        m = re.search(r'case (\d+): ord_name = "(\w+)"', linea) or re.search(r'ord == (\d+)\) ord_name = "(\w+)"', linea)
        if m:
            for dll in dlls:
                res.setdefault(dll, {})[int(m.group(1))] = m.group(2)
    return res


def buscar(res, arq, dll, funcion):
    """Info del shim para un import (dll en minúsculas con .dll, función o None si es por ordinal)."""
    if funcion is None:
        return None
    t = res[arq]
    if arq == "x86":
        return t.get(funcion)
    return t.get(dll + "!" + funcion) or t.get(funcion)
