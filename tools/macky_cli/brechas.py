"""macky brechas: imports del .exe frente a lo que macky-core implementa (leído de src/)."""
import os

from . import catalogo, comun, pe, shims

AYUDA = "Compara los imports de un .exe con los shims reales de macky-core: implementado, parcial/stub o falta."

ORDEN = ("falta", "stub", "parcial", "implementado")
COM_DX = ("d3d8", "d3d9", "d3d10", "d3d11", "d3d12", "ddraw", "dsound", "dinput", "dinput8", "dxgi", "xaudio2", "xinput")


def configurar(p):
    p.add_argument("exe", help="ruta del .exe (solo lectura)")
    p.add_argument("--raiz", metavar="CARPETA", help="macky-core a leer (por defecto este repo)")
    comun.agregar_flags_salida(p)


def clasificar_imports(img, res, ordinales):
    arq = "x64" if img.es64 else "x86"
    filas = []
    for i in img.imports:
        dll, fn, ordn = i["dll"], i["nombre"], i["ordinal"]
        nombre = fn
        if fn is None:
            if arq == "x86":
                nombre = (ordinales.get(dll) or {}).get(ordn)
            else:
                nombre = "#%d" % ordn if shims.buscar(res, "x64", dll, "#%d" % ordn) else None
        fila = {"dll": dll, "funcion": fn or "#%d" % ordn, "retardado": i["retardado"], "ordinal": ordn}
        if not catalogo.es_sistema(dll):
            fila.update(estado="ajena", motivo="DLL que no es de Windows (propia o de terceros; la carga el cargador o la cubre otro módulo)")
        else:
            info = shims.buscar(res, arq, dll, nombre) if nombre else None
            if info is None:
                fila.update(estado="falta", motivo="sin manejador registrado" if nombre else "import por ordinal sin nombre conocido")
            else:
                fila.update(estado=info["estado"], donde="%s:%d" % (info["archivo"], info["linea"]))
                if info.get("nota"):
                    fila["nota"] = info["nota"]
            if i["retardado"] and arq == "x86":
                fila["estado_shim"] = fila["estado"]
                fila.update(estado="falta", motivo="delay-load: el cargador x86 (pe_loader.cpp) no lee ese directorio")
        filas.append(fila)
    return filas


def _agrupar(filas, estado):
    por = {}
    for f in filas:
        if f["estado"] == estado:
            por.setdefault(f["dll"], []).append(f["funcion"])
    return por


def _linea_grupo(por, tope_dll, tope_fn):
    L = []
    dlls = sorted(por, key=lambda d: (-len(por[d]), d))
    for d in dlls[:tope_dll]:
        n = sorted(por[d])
        L.append("  %s (%d): %s%s" % (d, len(n), ", ".join(n[:tope_fn]), " +%d" % (len(n) - tope_fn) if len(n) > tope_fn else ""))
    if len(dlls) > tope_dll:
        L.append("  ... %d DLL más" % (len(dlls) - tope_dll))
    return L


def reporte(img, nombre, filas, res):
    cuenta = {}
    for f in filas:
        cuenta[f["estado"]] = cuenta.get(f["estado"], 0) + 1
    arq = "x64" if img.es64 else "x86"
    total = len(filas)
    hdr = "%s (%s): %d imports  implementado %d | stub %d | parcial %d | falta %d | DLL ajena %d" % (
        nombre, arq, total, cuenta.get("implementado", 0), cuenta.get("stub", 0), cuenta.get("parcial", 0),
        cuenta.get("falta", 0), cuenta.get("ajena", 0))
    base = ["Fuente: %d manejadores %s leídos de src/ (%d registros; %d sin resolver). Coincide por nombre%s." % (
        len(res[arq]), arq, res["registros"], len(res["no_resueltos"]), "" if arq == "x64" else " de función, sin distinguir la DLL")]

    def bloque(completo):
        L = [hdr] + base
        tf, tn = (10 ** 6, 10 ** 6) if completo else (7, 8)
        falta = _agrupar(filas, "falta")
        if falta:
            L.append("FALTA (%d):" % cuenta["falta"])
            L += _linea_grupo(falta, tf, tn)
            delay = sorted({f["funcion"] for f in filas if f.get("motivo", "").startswith("delay-load")})
            if delay:
                L.append("  de ellos, delay-load en x86 (el cargador no los lee, aunque tengan manejador): %d" % len(delay))
        for est, etq in (("stub", "STUB (el manejador solo devuelve una constante; puede ser correcto)"), ("parcial", "PARCIAL (el manejador declara algo no soportado)")):
            g = _agrupar(filas, est)
            if g:
                L.append("%s (%d):" % (etq, cuenta[est]))
                L += _linea_grupo(g, tf if completo else 3, tn if completo else 6)
        ajena = _agrupar(filas, "ajena")
        if ajena:
            L.append("DLL ajena (%d imports, no se cuentan como falta):" % cuenta["ajena"])
            L += _linea_grupo(ajena, tf, 4 if not completo else tn)
        dx = sorted({f["dll"] for f in filas if any(f["dll"].startswith(c) for c in COM_DX)})
        if dx:
            L.append("DirectX/COM (%s): los imports solo muestran la función de entrada; las llamadas a métodos COM (IDirect3DDevice9::..., vtables) NO salen en la tabla de imports y no se miden aquí." % ", ".join(dx))
        L.append("Límites: LoadLibrary/GetProcAddress en ejecución no se ven; 'implementado' = hay manejador, no que sea fiel al original.")
        if completo:
            L.append("Detalle (estado función @ origen):")
            for f in sorted(filas, key=lambda f: (ORDEN.index(f["estado"]) if f["estado"] in ORDEN else 9, f["dll"], f["funcion"])):
                L.append("  %-12s %s!%s %s" % (f["estado"], f["dll"], f["funcion"], f.get("donde") or f.get("motivo", "")))
        return L
    return bloque(False), bloque(True), cuenta


def ejecutar(args):
    ruta = comun.expandir(args.exe)
    try:
        arch, img = pe.abrir(ruta)
    except OSError as e:
        print("no se pudo leer %s: %s" % (ruta, e))
        return 2
    except pe.PeError as e:
        print("%s: %s" % (ruta, e))
        return 2
    with arch:
        if img.maquina not in (0x14C, 0x8664):
            print("%s: arquitectura %s; macky-core solo traduce x86 y x64" % (ruta, img.arq))
            return 2
        raiz = comun.expandir(args.raiz) if args.raiz else comun.raiz_repo()
        res = shims.extraer(raiz)
        filas = clasificar_imports(img, res, shims.ordinales_x86(raiz))
        corto, completo, cuenta = reporte(img, os.path.basename(ruta), filas, res)
        datos = {"archivo": ruta, "arquitectura": img.arq, "resumen": cuenta, "imports": filas,
                 "fuente": {"manejadores": len(res["x64" if img.es64 else "x86"]), "registros": res["registros"],
                            "no_resueltos": res["no_resueltos"]}, "avisos": img.avisos}
    comun.emitir(args, corto, completo, datos)
    return 0
