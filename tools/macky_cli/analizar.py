"""macky analizar: resumen corto de un .exe de Windows (solo lectura) y plantilla de análisis."""
import datetime
import os

from . import catalogo, comun, pe

AYUDA = "Resume un .exe (PE32/PE32+): hash, secciones, packer/DRM, imports y APIs; --salida escribe la plantilla de análisis."


def configurar(p):
    p.add_argument("exe", help="ruta del .exe (solo lectura)")
    p.add_argument("--dlls", metavar="CARPETA", help="carpeta del juego: marca qué DLLs importadas vienen con él")
    comun.agregar_flags_salida(p)


def _flags(f):
    return ("R" if f & pe.FLAG_LEER else "-") + ("W" if f & pe.FLAG_ESCR else "-") + ("X" if f & pe.FLAG_EJEC else "-")


def indicios(img, total_imports):
    """Lista de (texto, evidencia). Indicios de packer o DRM: nunca afirmaciones."""
    res = []
    for s in img.secciones:
        marca = catalogo.SECCIONES_PACKER.get(s["nombre"].lower())
        if marca:
            res.append(("sección '%s' típica de %s" % (s["nombre"], marca),
                        "cabecera de sección @0x%x" % s["off_cabecera"]))
    for s in img.secciones:
        ej = s["flags"] & pe.FLAG_EJEC
        if ej and s["entropia"] is not None and s["entropia"] >= 7.2 and s["leido"] > 4096:
            res.append(("sección ejecutable '%s' con entropía %.2f (≥7.2: comprimida o cifrada)" % (s["nombre"], s["entropia"]),
                        "entropía Shannon de %d bytes desde @0x%x" % (s["leido"], s["rawptr"])))
        if ej and s["rawsize"] == 0 and s["vsize"] > 0:
            res.append(("sección ejecutable '%s' sin datos en disco (se llena en ejecución)" % s["nombre"],
                        "RawSize=0, VirtualSize=0x%x" % s["vsize"]))
    wx = [s for s in img.secciones if s["flags"] & pe.FLAG_EJEC and s["flags"] & pe.FLAG_ESCR]
    if wx:
        res.append(("secciones escribibles y ejecutables a la vez: %s" % ", ".join(s["nombre"] for s in wx),
                    "flags de sección @0x%x..." % wx[0]["off_cabecera"]))
    sec_ep = img.seccion_de_rva(img.entry_rva)
    if sec_ep is None:
        res.append(("el punto de entrada 0x%x no cae en ninguna sección" % img.entry_rva, "AddressOfEntryPoint"))
    elif img.secciones and sec_ep is not img.secciones[0] and not (sec_ep["flags"] & pe.FLAG_EJEC and sec_ep["nombre"].lower() in (".text", "code")):
        res.append(("el punto de entrada está en '%s', no en la primera sección ni en .text" % sec_ep["nombre"],
                    "AddressOfEntryPoint=0x%x" % img.entry_rva))
    if total_imports <= 8 and img.secciones:
        res.append(("solo %d imports: típico de un ejecutable que resuelve el resto con LoadLibrary/GetProcAddress" % total_imports,
                    "directorio de imports"))
    if img.tls_callbacks:
        res.append(("%d callbacks TLS (corren antes del punto de entrada; los usan protectores y antitrampas)" % len(img.tls_callbacks),
                    "directorio TLS, callbacks " + ", ".join("0x%x" % c for c in img.tls_callbacks[:4])))
    if img.overlay > max(1 << 20, img.tam // 4):
        res.append(("overlay de %.1f MB tras la última sección (datos anexos, a veces empaquetado o instalador)" % (img.overlay / 1048576.0),
                    "desde @0x%x" % img.overlay_off))
    return res


def analizar_pe(arch, img, carpeta_dlls=None):
    por_dll = {}
    for i in img.imports:
        por_dll.setdefault(i["dll"], []).append(i)
    cats = {}
    for i in img.imports:
        for c in catalogo.categorias_de(i["dll"], i["nombre"]):
            cats.setdefault(c, []).append("%s!%s" % (i["dll"], i["nombre"] or "#%d" % i["ordinal"]))
    for dll in por_dll:  # una DLL dedicada cuenta aunque solo se importe por ordinal
        for c in catalogo.categorias_de(dll, None):
            cats.setdefault(c, [])
    presentes = {}
    if carpeta_dlls:
        try:
            nombres = {n.lower(): n for n in os.listdir(carpeta_dlls)}
        except OSError as e:
            nombres = {}
            img.avisos.append("--dlls: %s" % e)
        for dll in por_dll:
            n = nombres.get(dll)
            if n:
                try:
                    presentes[dll] = os.path.getsize(os.path.join(carpeta_dlls, n))
                except OSError:
                    pass
    ts = None
    if img.timestamp:
        try:
            ts = datetime.datetime.fromtimestamp(img.timestamp, datetime.timezone.utc).strftime("%Y-%m-%d")
        except (OverflowError, OSError, ValueError):
            ts = None
    sec_ep = img.seccion_de_rva(img.entry_rva)
    return {
        "archivo": os.path.abspath(arch.ruta), "tamano": arch.tam, "sha256": arch.sha256(),
        "formato": img.tipo, "arquitectura": img.arq, "maquina": img.maquina,
        "subsistema": pe.SUBSISTEMAS.get(img.subsistema, str(img.subsistema)),
        "es_dll": bool(img.caracteristicas & 0x2000),
        "image_base": img.image_base, "entry_rva": img.entry_rva, "entry_seccion": sec_ep["nombre"] if sec_ep else None,
        "timestamp_utc": ts, "off_machine": img.pe_off + 4,
        "secciones": [{k: s[k] for k in ("nombre", "vaddr", "vsize", "rawptr", "rawsize", "flags", "entropia", "off_cabecera")} for s in img.secciones],
        "imports": [{"dll": i["dll"], "nombre": i["nombre"], "ordinal": i["ordinal"], "retardado": i["retardado"]} for i in img.imports],
        "imports_por_dll": {d: len(v) for d, v in por_dll.items()},
        "dlls_sistema": sorted(d for d in por_dll if catalogo.es_sistema(d)),
        "dlls_otras": sorted(d for d in por_dll if not catalogo.es_sistema(d)),
        "dlls_en_carpeta": presentes,
        "categorias": cats,
        "exports": [e["nombre"] for e in img.exports], "nombre_dll_export": img.nombre_dll,
        "directorios": {n: (img.dir(i)[0] != 0) for i, n in ((0, "exports"), (1, "imports"), (3, "excepciones (.pdata)"),
                                                           (5, "reubicaciones"), (9, "TLS"), (13, "delay-load"), (14, "CLR"))},
        "tls_callbacks": [hex(c) for c in img.tls_callbacks],
        "indicios": [{"texto": t, "evidencia": e} for t, e in indicios(img, len(img.imports))],
        "overlay_bytes": img.overlay, "avisos": img.avisos,
    }


def _mb(n):
    return "%.1f MB" % (n / 1048576.0) if n >= 1048576 else "%.1f KB" % (n / 1024.0)


def _lineas(d, completo):
    L = []
    L.append("%s  (%s, sha256 %s%s)" % (os.path.basename(d["archivo"]), _mb(d["tamano"]),
                                        d["sha256"] if completo else d["sha256"][:16] + "…", ""))
    imp = d["imports"]
    L.append("%s %s, %s%s, imagebase 0x%x, entry 0x%x en %s%s" % (
        d["formato"], d["arquitectura"], d["subsistema"], " (DLL)" if d["es_dll"] else "", d["image_base"], d["entry_rva"],
        d["entry_seccion"] or "(ninguna)", ", build %s (el timestamp puede ser falso)" % d["timestamp_utc"] if d["timestamp_utc"] and completo else ""))
    L.append("Secciones (%d): nombre vsize rawsize entropía flags" % len(d["secciones"]))
    lim = len(d["secciones"]) if completo else 7
    for s in d["secciones"][:lim]:
        L.append("  %-9s %9s %9s  %s  %s" % (s["nombre"], hex(s["vsize"]), hex(s["rawsize"]),
                                            "%.2f" % s["entropia"] if s["entropia"] is not None else " n/d", _flags(s["flags"])))
    if len(d["secciones"]) > lim:
        L.append("  ... %d secciones más" % (len(d["secciones"]) - lim))
    if d["indicios"]:
        L.append("Indicios de packer/DRM (pistas, no confirmación):")
        for x in d["indicios"][: (None if completo else 5)]:
            L.append("  - %s" % x["texto"])
    else:
        L.append("Indicios de packer/DRM: ninguno de los que se buscan (no descarta nada)")
    ret = sum(1 for i in imp if i["retardado"])
    ordn = sum(1 for i in imp if i["nombre"] is None)
    L.append("Imports: %d DLL, %d funciones (%d delay-load, %d por ordinal); no incluye LoadLibrary/GetProcAddress en ejecución ni llamadas COM" %
             (len(d["imports_por_dll"]), len(imp), ret, ordn))
    por = {}
    for i in imp:
        por.setdefault(i["dll"], []).append(i["nombre"] or "#%d" % i["ordinal"])
    orden = sorted(por, key=lambda k: (catalogo.es_sistema(k) and not any(catalogo.categorias_de(k, None)), -len(por[k])))
    lim = len(orden) if completo else 7
    for dll in orden[:lim]:
        nombres = por[dll]
        if completo:
            L.append("  %s (%d): %s" % (dll, len(nombres), ", ".join(nombres)))
        else:
            extra = " +%d" % (len(nombres) - 3) if len(nombres) > 3 else ""
            marca = "" if catalogo.es_sistema(dll) else "  [no es de Windows]"
            if dll in d["dlls_en_carpeta"]:
                marca += " [en la carpeta]"
            L.append("  %s (%d): %s%s%s" % (dll, len(nombres), ", ".join(nombres[:3]), extra, marca))
    if len(orden) > lim:
        L.append("  ... %d DLL más" % (len(orden) - lim))
    if d["categorias"]:
        for c in ("grafico", "audio", "entrada", "video", "steam", "xbox", "drm"):
            if c in d["categorias"]:
                ev = d["categorias"][c]
                dlls = sorted({e.split("!")[0] for e in ev}) or ["(solo por ordinal)"]
                L.append("%s: %s%s" % (catalogo.etiqueta(c), ", ".join(dlls),
                                       "  p. ej. " + ", ".join(ev[:3]) if ev else ""))
    else:
        L.append("Gráficos/audio/entrada/video/Steam/Xbox: ningún import reconocido (puede resolverse en ejecución)")
    if d["avisos"]:
        L.append("Avisos del lector (%d): %s" % (len(d["avisos"]), "; ".join(d["avisos"][: (None if completo else 2)])))
    return L


SC = "sin confirmar"


def plantilla(d):
    """Plantilla de docs/plantilla-analisis.md con lo que se sabe y su evidencia; lo demás, sin confirmar."""
    cmd = "`tools/macky analizar %s`" % os.path.basename(d["archivo"])
    imp = d["imports"]
    por = {}
    for i in imp:
        por.setdefault(i["dll"], []).append(i["nombre"] or "#%d" % i["ordinal"])

    def cat(c):
        ev = d["categorias"].get(c)
        if ev is None:
            return None
        dlls = sorted({e.split("!")[0] for e in ev}) or sorted(x for x in por if c in catalogo.categorias_de(x, None))
        return ", ".join(dlls), ", ".join(ev[:6]) if ev else "importa solo por ordinal"

    def fila(campo, valor, evid):
        return "| %s | %s | %s |" % (campo, valor, evid)

    def fila_cat(campo, c, extra=""):
        r = cat(c)
        if r is None:
            return fila(campo, "%s: ningún import reconocido (puede cargarse en ejecución)" % SC, "%s sin imports de esa familia" % cmd)
        return fila(campo, r[0] + extra, "%s: %s" % (cmd, r[1]))

    L = ["# Análisis del original: %s" % os.path.basename(d["archivo"]), "",
         "Generado por %s sobre la copia del usuario (solo lectura). Cada dato lleva su evidencia; lo que la herramienta no puede saber dice \"%s\"." % (cmd, SC), "",
         "## 1. Identidad", "", "| Campo | Valor | Evidencia |", "|---|---|---|",
         fila("Juego y edición", SC, "el .exe no lo dice; hace falta recurso de versión, tienda o `.nfo`"),
         fila("Tienda y versión", SC, "SHA-256 del ejecutable: `%s` (sirve para identificar la build)" % d["sha256"]),
         fila("Ejecutable(s) principal(es)", "`%s` (%s, %s)" % (os.path.basename(d["archivo"]), _mb(d["tamano"]), d["subsistema"]), cmd),
         fila("Arquitectura (x86 / x64)", "%s (%s)" % (d["arquitectura"], d["formato"]),
              "%s: IMAGE_FILE_HEADER.Machine=0x%04x @0x%x" % (cmd, d["maquina"], d["off_machine"])),
         fila("Motor", SC, "ningún import ni sección lo identifica con seguridad"), "",
         "## 2. CPU (para la recompilación estática)", "", "| Campo | Valor | Evidencia |", "|---|---|---|",
         fila("Arquitectura y conjunto de instrucciones (x87, SSE, AVX, …)", "%s; instrucciones usadas: %s" % (d["arquitectura"], SC),
              "la cabecera PE solo da la arquitectura; las instrucciones piden desensamblar"),
         fila("Tablas que ayudan a descubrir el código (`.pdata`, relocalizaciones, exportaciones, vtables)",
              "excepciones (.pdata): %s; reubicaciones: %s; exports: %d con nombre; vtables: %s" % (
                  "sí" if d["directorios"]["excepciones (.pdata)"] else "no", "sí" if d["directorios"]["reubicaciones"] else "no",
                  len(d["exports"]), SC), "%s: directorios de datos de la cabecera opcional" % cmd),
         fila("Saltos indirectos difíciles", SC, "requiere desensamblado"),
         fila("Código generado en ejecución (JIT propio, scripts compilados)", SC, "requiere ejecución o desensamblado")]
    if d["indicios"]:
        prot = "indicios (no confirmados): " + "; ".join(x["texto"] for x in d["indicios"][:6])
        ev = "; ".join("%s" % x["evidencia"] for x in d["indicios"][:6])
    else:
        prot = "ningún indicio de los que busca la herramienta; no confirma que no haya protección"
        ev = "%s: nombres de sección, entropía, TLS, imports" % cmd
    L += [fila("Protección o empaquetado del ejecutable (packers, DRM, antitrampas)", prot, ev),
          fila("Hilos y memoria compartida", SC, "requiere ejecución o desensamblado"),
          fila("Resultado de la primera prueba estática: % del código descubierto", SC, "aún no se corrió `macky_recomp`"),
          fila("Vía elegida (estática / híbrida) y por qué", SC, "se decide con la fila anterior"), "",
          "## 3. DLLs que importa", "",
          "Una fila por DLL. \"De quién\" sale de una lista de DLLs de Windows y redistribuibles de Microsoft; lo que no está en esa lista queda como propio o de terceros sin confirmar.", "",
          "| DLL | De quién (Windows, juego, terceros) | Para qué | Funciones o interfaces que usa |", "|---|---|---|---|"]
    for dll in sorted(por):
        nombres = por[dll]
        de = "Windows o redistribuible Microsoft" if catalogo.es_sistema(dll) else "propia o de terceros (%s)" % SC
        if dll in d["dlls_en_carpeta"]:
            de = "viene en la carpeta del juego (%s)" % _mb(d["dlls_en_carpeta"][dll])
        cs = catalogo.categorias_de(dll, None)
        para = ", ".join(catalogo.etiqueta(c) for c in cs) if cs else SC
        fn = ", ".join(nombres[:10]) + (" … (+%d)" % (len(nombres) - 10) if len(nombres) > 10 else "")
        L.append("| `%s` | %s | %s | %d: %s |" % (dll, de, para, len(nombres), fn))
    L += ["", "Evidencia de la tabla: %s (imports normales y delay-load; no incluye `LoadLibrary`/`GetProcAddress` en ejecución ni llamadas COM)." % cmd, "",
          "## 4. Gráficos", "", "| Campo | Valor | Evidencia |", "|---|---|---|",
          fila_cat("API (DirectDraw, D3D8, D3D9, D3D11, D3D12, OpenGL, Vulkan)", "grafico"),
          fila("Formato y versión de shaders", SC, "no se ve en los imports; mirar `d3dx9_*`/`d3dcompiler_*` y los datos del juego"),
          fila("Dónde están los shaders y cuántos son", SC, "requiere los archivos de datos"),
          fila("Resoluciones y modos de ventana", SC, "requiere ejecución"), "",
          "## 5. Audio, entrada y video", "", "| Campo | Valor | Evidencia |", "|---|---|---|",
          fila_cat("Audio", "audio"), fila_cat("Entrada", "entrada"), fila_cat("Video", "video"), "",
          "## 6. Plataforma y cuenta", "", "| Campo | Valor | Evidencia |", "|---|---|---|",
          fila_cat("Steam", "steam"), fila_cat("Cuenta de Microsoft / Xbox", "xbox"), fila_cat("Antitrampas o DRM", "drm"),
          fila("Red y multijugador", ", ".join(x for x in por if x in ("ws2_32.dll", "wsock32.dll", "wininet.dll", "winhttp.dll", "dplayx.dll", "dpnet.dll")) or SC,
               "%s: DLLs de red importadas" % cmd), "",
          "## 7. Datos y rutas", "", "| Campo | Valor | Evidencia |", "|---|---|---|",
          fila("Formatos de archivo propios", SC, "requiere los archivos de datos"),
          fila("Dónde guarda partidas", SC, "requiere ejecución o desensamblado"),
          fila("Dónde guarda configuración (archivos, Registro)",
               "usa el Registro (importa %s); claves: %s" % (", ".join(sorted({i["nombre"] for i in imp if i["nombre"] and i["nombre"].startswith("Reg")})[:4]), SC)
               if any(i["nombre"] and i["nombre"].startswith("RegOpen") for i in imp) else SC,
               "%s: imports de advapi32" % cmd if any(i["nombre"] and i["nombre"].startswith("RegOpen") for i in imp) else "sin imports `Reg*`; puede usar archivos"), "",
          "## 8. Dependencias y dueño (paso 4 de *Juego nuevo*)", "",
          "Se llena con `tools/macky brechas %s` y las decisiones de dueño; no se asigna solo." % os.path.basename(d["archivo"]), "",
          "| Dependencia | Dueño (`macky-core`, `steam-bridge`, `xbox-bridge`, este repo, abierto) | Estado (existe, agregado al PLAN, abierto) |", "|---|---|---|",
          "| | %s | %s |" % (SC, SC), "",
          "## 9. Riesgos", ""]
    riesgos = [x["texto"] for x in d["indicios"]]
    if riesgos:
        L += ["- Indicios de protección (por confirmar): " + "; ".join(riesgos[:6]) + "."]
    L += ["- Todo lo marcado \"%s\" arriba sigue abierto; no se dio por supuesto." % SC]
    if d["avisos"]:
        L += ["- El lector avisó de %d anomalías en el archivo: %s." % (len(d["avisos"]), "; ".join(d["avisos"][:4]))]
    return L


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
        d = analizar_pe(arch, img, comun.expandir(args.dlls) if args.dlls else None)
    corto, completo = _lineas(d, False), _lineas(d, True)
    if args.salida and not args.json:
        comun.escribir_archivo(args.salida, "\n".join(plantilla(d)))
        for l in comun.recortar(corto):
            print(l)
        print("Plantilla escrita en %s (lo no verificable dice \"sin confirmar\")" % args.salida)
        return 0
    comun.emitir(args, corto, completo, d)
    return 0
