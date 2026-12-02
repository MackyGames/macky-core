"""Lector de PE32 / PE32+ de solo lectura, pensado para archivos no confiables.

Reglas: nunca ejecuta ni escribe nada del archivo; cada lectura se valida contra el tamaño; todo
bucle tiene tope; un campo corrupto produce una advertencia o PeError, nunca una excepción rara.
"""
import hashlib
import math
import mmap
import struct

MAX_SECCIONES = 96          # límite de Windows
MAX_DESCRIPTORES = 1024
MAX_ENTRADAS_DLL = 30000
MAX_EXPORTS = 100000
MAX_NOMBRE = 260

FLAG_EJEC = 0x20000000
FLAG_ESCR = 0x80000000
FLAG_LEER = 0x40000000

MAQUINAS = {0x014C: "x86", 0x8664: "x64", 0xAA64: "ARM64", 0x01C4: "ARMNT", 0x0200: "IA64"}
SUBSISTEMAS = {1: "native", 2: "GUI", 3: "consola", 9: "WinCE GUI", 14: "Xbox"}


class PeError(Exception):
    pass


class Archivo:
    """Contexto de solo lectura sobre el archivo (mmap)."""

    def __init__(self, ruta):
        self.ruta = ruta
        self._f = open(ruta, "rb")  # solo lectura
        self.tam = self._f.seek(0, 2)
        self._f.seek(0)
        if self.tam == 0:
            self.datos = b""
            self._mm = None
        else:
            self._mm = mmap.mmap(self._f.fileno(), 0, access=mmap.ACCESS_READ)
            self.datos = self._mm

    def cerrar(self):
        if self._mm is not None:
            try:
                self.datos.close()
            except Exception:
                pass
        self._f.close()

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.cerrar()

    def sha256(self):
        h = hashlib.sha256()
        self._f.seek(0)
        while True:
            b = self._f.read(1 << 20)
            if not b:
                break
            h.update(b)
        return h.hexdigest()


def entropia(buf):
    n = len(buf)
    if n == 0:
        return 0.0
    cuentas = [buf.count(bytes((i,))) for i in range(256)] if n <= (1 << 22) else None
    if cuentas is None:  # muestra: 32 bloques repartidos de 64 KB
        paso = n // 32
        muestra = b"".join(bytes(buf[i * paso:i * paso + 65536]) for i in range(32))
        return entropia(muestra)
    e = 0.0
    for c in cuentas:
        if c:
            p = c / n
            e -= p * math.log2(p)
    return e


class Pe:
    def __init__(self, arch):
        self.d = arch.datos
        self.tam = arch.tam
        self.avisos = []
        self._parse()

    # -- lectura segura
    def u(self, fmt, off):
        n = struct.calcsize(fmt)
        if off < 0 or off + n > self.tam:
            raise PeError("lectura fuera del archivo en 0x%x" % off)
        return struct.unpack_from("<" + fmt, self.d, off)[0]

    def cstr(self, off, maxn=MAX_NOMBRE):
        if off < 0 or off >= self.tam:
            return None
        fin = min(self.tam, off + maxn)
        raw = bytes(self.d[off:fin])
        z = raw.find(b"\0")
        if z < 0:
            if fin - off >= maxn:
                return None
            z = len(raw)
        s = raw[:z]
        if not s or any(c < 0x20 or c > 0x7E for c in s):
            return None
        return s.decode("ascii")

    def rva_off(self, rva):
        if rva < 0:
            return None
        if rva < self.tam_cabeceras and rva < self.tam:
            return rva
        for s in self.secciones:
            tam = max(s["vsize"], s["rawsize"]) if s["vsize"] else s["rawsize"]
            if s["vaddr"] <= rva < s["vaddr"] + tam:
                delta = rva - s["vaddr"]
                if delta >= s["rawsize"]:
                    return None  # parte sin datos en disco (bss)
                off = s["rawptr"] + delta
                return off if off < self.tam else None
        return None

    # -- parseo
    def _parse(self):
        if self.tam < 0x40 or bytes(self.d[0:2]) != b"MZ":
            raise PeError("no es un PE (falta la firma MZ)")
        pe_off = self.u("I", 0x3C)
        if pe_off < 0x40 or pe_off + 24 > self.tam or bytes(self.d[pe_off:pe_off + 4]) != b"PE\0\0":
            raise PeError("firma PE inválida (e_lfanew=0x%x)" % pe_off)
        self.pe_off = pe_off
        c = pe_off + 4
        self.maquina = self.u("H", c)
        nsec = self.u("H", c + 2)
        self.timestamp = self.u("I", c + 4)
        tam_opt = self.u("H", c + 16)
        self.caracteristicas = self.u("H", c + 18)
        opt = c + 20
        if tam_opt < 96 or opt + tam_opt > self.tam:
            raise PeError("cabecera opcional inválida (tamaño %d)" % tam_opt)
        magic = self.u("H", opt)
        if magic == 0x10B:
            self.es64 = False
            dd_off, nd_off = opt + 96, opt + 92
            self.image_base = self.u("I", opt + 28)
        elif magic == 0x20B:
            self.es64 = True
            dd_off, nd_off = opt + 112, opt + 108
            if tam_opt < 112:
                raise PeError("cabecera PE32+ truncada")
            self.image_base = self.u("Q", opt + 24)
        else:
            raise PeError("magic opcional desconocido 0x%x (ni PE32 ni PE32+)" % magic)
        self.opt_off = opt
        self.entry_rva = self.u("I", opt + 16)
        self.alineacion_seccion = self.u("I", opt + 32)
        self.tam_imagen = self.u("I", opt + 56)
        self.tam_cabeceras = self.u("I", opt + 60)
        self.subsistema = self.u("H", opt + 68)
        self.dll_flags = self.u("H", opt + 70)
        nd = self.u("I", nd_off)
        nd = min(nd, 16, max(0, (tam_opt - (dd_off - opt)) // 8))
        self.dirs = []
        for i in range(nd):
            self.dirs.append((self.u("I", dd_off + 8 * i), self.u("I", dd_off + 8 * i + 4)))
        self.dd_off = dd_off

        if nsec > MAX_SECCIONES:
            self.avisos.append("NumberOfSections=%d supera el máximo de Windows (%d); se leen %d" % (nsec, MAX_SECCIONES, MAX_SECCIONES))
            nsec = MAX_SECCIONES
        self.secciones = []
        so = opt + tam_opt
        for i in range(nsec):
            o = so + 40 * i
            if o + 40 > self.tam:
                self.avisos.append("tabla de secciones truncada en la sección %d" % i)
                break
            nombre = bytes(self.d[o:o + 8]).split(b"\0")[0]
            self.secciones.append({
                "nombre": "".join(chr(b) if 0x20 <= b < 0x7F else "?" for b in nombre),
                "vsize": self.u("I", o + 8), "vaddr": self.u("I", o + 12),
                "rawsize": self.u("I", o + 16), "rawptr": self.u("I", o + 20),
                "flags": self.u("I", o + 36), "off_cabecera": o,
            })
        for s in self.secciones:
            ini = s["rawptr"]
            if ini >= self.tam:
                s["leido"] = 0
                s["entropia"] = None
                continue
            n = min(s["rawsize"], self.tam - ini)
            if n < s["rawsize"]:
                self.avisos.append("sección %s: RawSize=0x%x excede el archivo" % (s["nombre"], s["rawsize"]))
            s["leido"] = n
            s["entropia"] = round(entropia(self.d[ini:ini + n]), 2) if n else None
        fin = max([s["rawptr"] + s["rawsize"] for s in self.secciones if s["rawptr"] < self.tam] or [self.tam_cabeceras])
        self.overlay = max(0, self.tam - fin)
        self.overlay_off = fin

        self.imports = []      # {dll, nombre|None, ordinal|None, retardado}
        self.exports = []
        self.nombre_dll = None
        self.tls_callbacks = []
        for fn in (self._imports, self._delay, self._exports, self._tls):
            try:
                fn()
            except PeError as e:
                self.avisos.append("%s: %s" % (fn.__name__.strip("_"), e))

    def dir(self, i):
        return self.dirs[i] if i < len(self.dirs) else (0, 0)

    def _hilos(self, thunk_rva, dll, retardado):
        tam = 8 if self.es64 else 4
        bit = 1 << (63 if self.es64 else 31)
        off = self.rva_off(thunk_rva)
        if off is None:
            self.avisos.append("tabla de thunks de %s fuera del archivo (rva 0x%x)" % (dll, thunk_rva))
            return 0
        n = 0
        while n < MAX_ENTRADAS_DLL:
            o = off + n * tam
            if o + tam > self.tam:
                self.avisos.append("tabla de thunks de %s truncada" % dll)
                break
            v = self.u("Q" if self.es64 else "I", o)
            if v == 0:
                break
            if v & bit:
                self.imports.append({"dll": dll, "nombre": None, "ordinal": v & 0xFFFF, "retardado": retardado,
                                     "off_thunk": o, "rva_thunk": thunk_rva + n * tam})
            else:
                no = self.rva_off(v & 0x7FFFFFFF)
                nombre = self.cstr(no + 2) if no is not None else None
                if nombre is None:
                    self.avisos.append("import con nombre ilegible en %s (thunk 0x%x)" % (dll, thunk_rva + n * tam))
                else:
                    self.imports.append({"dll": dll, "nombre": nombre, "ordinal": None, "retardado": retardado,
                                         "off_thunk": o, "rva_thunk": thunk_rva + n * tam})
            n += 1
        else:
            self.avisos.append("tabla de %s recortada a %d entradas" % (dll, MAX_ENTRADAS_DLL))
        return n

    def _imports(self):
        rva, tam = self.dir(1)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None:
            raise PeError("directorio de imports fuera del archivo (rva 0x%x)" % rva)
        for i in range(MAX_DESCRIPTORES):
            o = off + 20 * i
            if o + 20 > self.tam:
                self.avisos.append("imports: descriptores truncados")
                break
            oft, _, _, nombre_rva, ft = struct.unpack_from("<IIIII", self.d, o)
            if oft == 0 and nombre_rva == 0 and ft == 0:
                break
            no = self.rva_off(nombre_rva)
            dll = self.cstr(no) if no is not None else None
            if dll is None:
                self.avisos.append("imports: nombre de DLL ilegible (descriptor %d)" % i)
                continue
            self._hilos(oft or ft, dll.lower(), False)

    def _delay(self):
        rva, tam = self.dir(13)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None:
            raise PeError("directorio delay-load fuera del archivo (rva 0x%x)" % rva)
        for i in range(MAX_DESCRIPTORES):
            o = off + 32 * i
            if o + 32 > self.tam:
                self.avisos.append("delay-load: descriptores truncados")
                break
            attrs, nombre, _, _, int_rva = struct.unpack_from("<IIIII", self.d, o)[:5]
            if attrs == 0 and nombre == 0:
                break
            if not attrs & 1:  # formato viejo: direcciones, no RVAs
                nombre = (nombre - self.image_base) & 0xFFFFFFFF
                int_rva = (int_rva - self.image_base) & 0xFFFFFFFF
            no = self.rva_off(nombre)
            dll = self.cstr(no) if no is not None else None
            if dll is None:
                self.avisos.append("delay-load: nombre de DLL ilegible (descriptor %d)" % i)
                continue
            self._hilos(int_rva, dll.lower(), True)

    def _exports(self):
        rva, tam = self.dir(0)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None or off + 40 > self.tam:
            raise PeError("directorio de exports fuera del archivo (rva 0x%x)" % rva)
        nombre_rva = self.u("I", off + 12)
        base = self.u("I", off + 16)
        nfunc = self.u("I", off + 20)
        nnom = min(self.u("I", off + 24), MAX_EXPORTS)
        f_off = self.rva_off(self.u("I", off + 28))
        n_off = self.rva_off(self.u("I", off + 32))
        o_off = self.rva_off(self.u("I", off + 36))
        no = self.rva_off(nombre_rva)
        self.nombre_dll = self.cstr(no) if no is not None else None
        self.exports_total = nfunc
        if n_off is None or o_off is None:
            return
        for i in range(nnom):
            if n_off + 4 * i + 4 > self.tam or o_off + 2 * i + 2 > self.tam:
                self.avisos.append("exports truncados")
                break
            ni = self.rva_off(self.u("I", n_off + 4 * i))
            nombre = self.cstr(ni) if ni is not None else None
            if nombre:
                self.exports.append({"nombre": nombre, "ordinal": base + self.u("H", o_off + 2 * i)})

    def _tls(self):
        rva, tam = self.dir(9)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None:
            raise PeError("directorio TLS fuera del archivo")
        tam_p = 8 if self.es64 else 4
        cb_va = self.u("Q" if self.es64 else "I", off + 3 * tam_p)
        if not cb_va:
            return
        o = self.rva_off(cb_va - self.image_base) if cb_va >= self.image_base else None
        if o is None:
            return
        for i in range(32):
            if o + tam_p * (i + 1) > self.tam:
                break
            v = self.u("Q" if self.es64 else "I", o + tam_p * i)
            if not v:
                break
            self.tls_callbacks.append(v)

    # -- ayudas
    def seccion_de_rva(self, rva):
        for s in self.secciones:
            if s["vaddr"] <= rva < s["vaddr"] + max(s["vsize"], s["rawsize"]):
                return s
        return None

    @property
    def arq(self):
        return MAQUINAS.get(self.maquina, "desconocida 0x%04x" % self.maquina)

    @property
    def tipo(self):
        return "PE32+" if self.es64 else "PE32"


def abrir(ruta):
    arch = Archivo(ruta)
    try:
        return arch, Pe(arch)
    except Exception:
        arch.cerrar()
        raise
