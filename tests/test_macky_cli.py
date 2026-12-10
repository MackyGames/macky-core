"""Pruebas de tools/macky (stdlib, sin archivos de juegos: los PE se arman aquí).

Correr: python3 -m unittest tests/test_macky_cli.py   (o ctest, si CMake la registra)
"""
import datetime
import io
import json
import time
import os
import warnings
import random
import stat
import struct
import subprocess
import sys
import tempfile
import unittest

RAIZ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(RAIZ, "tools"))
sys.dont_write_bytecode = True
warnings.simplefilter("ignore", ResourceWarning)

from macky_cli import analizar, barrido, brechas, comun, log, nuevo, pe, probar, shims  # noqa: E402

MACKY = os.path.join(RAIZ, "tools", "macky")


def construir_pe(es64=False, imports=(), delay=(), exports=(), nombres_seccion=(".text", ".rdata"), flags_text=0x60000020,
                 tls=False):
    """PE sintético: .text en RVA 0x1000, .rdata en 0x2000 con imports, delay-load y exports.
    imports/delay: [(dll, [nombre | ordinal int])]."""
    sz = 8 if es64 else 4
    base = 0x2000
    d = bytearray()

    def rva():
        return base + len(d)

    def u32(x):
        d.extend(struct.pack("<I", x))

    # descriptores de import (se rellenan al final)
    n_desc = len(imports)
    desc_off = len(d)
    d.extend(b"\0" * (20 * (n_desc + 1)))
    delay_off = len(d)
    d.extend(b"\0" * (32 * (len(delay) + 1)))

    def tablas(lista):
        out = []
        for dll, funcs in lista:
            ilt = rva()
            slots = len(d)
            d.extend(b"\0" * (sz * (len(funcs) + 1)))
            iat = rva()
            d.extend(b"\0" * (sz * (len(funcs) + 1)))
            for i, f in enumerate(funcs):
                if isinstance(f, int):
                    v = f | (1 << (8 * sz - 1))
                else:
                    if len(d) % 2:
                        d.append(0)
                    v = rva()
                    d.extend(struct.pack("<H", 0) + f.encode() + b"\0")
                d[slots + i * sz:slots + (i + 1) * sz] = struct.pack("<Q" if es64 else "<I", v)
            nombre = rva()
            d.extend(dll.encode() + b"\0")
            out.append((ilt, iat, nombre))
        return out

    ti = tablas(imports)
    td = tablas(delay)
    for i, (ilt, iat, nombre) in enumerate(ti):
        struct.pack_into("<IIIII", d, desc_off + 20 * i, ilt, 0, 0, nombre, iat)
    for i, (ilt, iat, nombre) in enumerate(td):
        struct.pack_into("<IIIIIIII", d, delay_off + 32 * i, 1, nombre, 0, iat, ilt, 0, 0, 0)
    exp_rva = exp_size = 0
    if exports:
        exp_rva = rva()
        exp_start = len(d)
        d.extend(b"\0" * 40)
        funcs_rva = rva()
        d.extend(b"\0" * (4 * len(exports)))
        names_rva = rva()
        d.extend(b"\0" * (4 * len(exports)))
        ords_rva = rva()
        for i in range(len(exports)):
            d.extend(struct.pack("<H", i))
        dllname = rva()
        d.extend(b"prueba.dll\0")
        for i, n in enumerate(exports):
            struct.pack_into("<I", d, funcs_rva - base + 4 * i, 0x1000)
            struct.pack_into("<I", d, names_rva - base + 4 * i, rva())
            d.extend(n.encode() + b"\0")
        struct.pack_into("<IIHHIIIIIII", d, exp_start, 0, 0, 0, 0, dllname, 1, len(exports), len(exports), funcs_rva, names_rva, ords_rva)
        exp_size = len(d) - exp_start
    rdata = bytes(d) + b"\0" * ((-len(d)) % 0x200)

    texto = b"\x90" * 0x200
    n_dirs = 16
    opt_size = (112 if es64 else 96) + 8 * n_dirs
    dirs = [(0, 0)] * n_dirs
    dirs[0] = (exp_rva, exp_size)
    dirs[1] = (base + desc_off, 20 * (n_desc + 1)) if imports else (0, 0)
    dirs[13] = (base + delay_off, 32 * (len(delay) + 1)) if delay else (0, 0)
    opt = bytearray()
    opt += struct.pack("<H", 0x20B if es64 else 0x10B) + b"\x0e\x00"
    opt += struct.pack("<III", 0x200, len(rdata), 0)
    opt += struct.pack("<II", 0x1000, 0x1000)  # entry, base of code
    if es64:
        opt += struct.pack("<Q", 0x140000000)
    else:
        opt += struct.pack("<II", 0x2000, 0x400000)
    opt += struct.pack("<II", 0x1000, 0x200)  # alineaciones
    opt += struct.pack("<HHHHHH", 6, 0, 0, 0, 6, 0)
    opt += struct.pack("<IIII", 0, 0x2000 + len(rdata), 0x200, 0)
    opt += struct.pack("<HH", 2, 0)  # subsistema GUI
    opt += struct.pack("<QQQQ" if es64 else "<IIII", 0x100000, 0x1000, 0x100000, 0x1000)
    opt += struct.pack("<II", 0, n_dirs)
    for r, s in dirs:
        opt += struct.pack("<II", r, s)
    assert len(opt) == opt_size, (len(opt), opt_size)
    nsec = 2
    coff = struct.pack("<HHIIIHH", 0x8664 if es64 else 0x14C, nsec, 0x5F000000, 0, 0, opt_size, 0x0102)
    sec = b""
    sec += struct.pack("<8sIIIIIIHHI", nombres_seccion[0].encode(), 0x200, 0x1000, 0x200, 0x200, 0, 0, 0, 0, flags_text)
    sec += struct.pack("<8sIIIIIIHHI", nombres_seccion[1].encode(), len(rdata), 0x2000, len(rdata), 0x400, 0, 0, 0, 0, 0x40000040)
    dos = b"MZ" + b"\0" * 0x3A + struct.pack("<I", 0x40)
    cab = dos + b"PE\0\0" + coff + bytes(opt) + sec
    cab += b"\0" * (0x200 - len(cab))
    return cab + texto + rdata


class Base(unittest.TestCase):
    def tmp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        return d.name

    def exe(self, **kw):
        ruta = os.path.join(self.tmp(), "prueba.exe")
        with open(ruta, "wb") as f:
            f.write(construir_pe(**kw))
        return ruta

    def macky(self, *a, **kw):
        r = subprocess.run([sys.executable, MACKY] + list(a), capture_output=True, text=True, **kw)
        return r.returncode, r.stdout, r.stderr


IMPORTS = [("KERNEL32.dll", ["GetTickCount", "CreateFileA", "Inventada"]), ("d3d9.dll", ["Direct3DCreate9"]),
           ("WS2_32.dll", [4]), ("steam_api.dll", ["SteamAPI_Init"])]


class TestPe(Base):
    def test_pe32_imports_y_exports(self):
        ruta = self.exe(imports=IMPORTS, delay=[("dinput8.dll", ["DirectInput8Create"])], exports=["Alfa", "Beta"])
        arch, img = pe.abrir(ruta)
        with arch:
            self.assertEqual((img.tipo, img.arq), ("PE32", "x86"))
            ims = {(i["dll"], i["nombre"] or i["ordinal"], i["retardado"]) for i in img.imports}
            self.assertIn(("kernel32.dll", "GetTickCount", False), ims)
            self.assertIn(("ws2_32.dll", 4, False), ims)
            self.assertIn(("dinput8.dll", "DirectInput8Create", True), ims)
            self.assertEqual([e["nombre"] for e in img.exports], ["Alfa", "Beta"])
            self.assertEqual(img.avisos, [])

    def test_pe32_plus(self):
        ruta = self.exe(es64=True, imports=IMPORTS, delay=[("d3d12.dll", [101])])
        arch, img = pe.abrir(ruta)
        with arch:
            self.assertEqual((img.tipo, img.arq), ("PE32+", "x64"))
            self.assertEqual(len(img.imports), 7)
            self.assertTrue(any(i["ordinal"] == 101 and i["retardado"] for i in img.imports))

    def test_no_es_pe(self):
        ruta = os.path.join(self.tmp(), "x.exe")
        for datos in (b"", b"MZ", b"hola" * 100, b"MZ" + b"\0" * 100):
            with open(ruta, "wb") as f:
                f.write(datos)
            with self.assertRaises(pe.PeError):
                pe.abrir(ruta)

    def test_corrupto_nunca_revienta(self):
        base = construir_pe(imports=IMPORTS, delay=[("dinput8.dll", ["DirectInput8Create"])], exports=["A", "B"])
        rnd = random.Random(7)
        ruta = os.path.join(self.tmp(), "c.exe")
        casos = [base[:n] for n in range(0, len(base), 37)]
        for _ in range(300):
            b = bytearray(base)
            for _ in range(rnd.randint(1, 12)):
                b[rnd.randrange(len(b))] = rnd.randrange(256)
            casos.append(bytes(b))
        for b in casos:
            with open(ruta, "wb") as f:
                f.write(b)
            try:
                arch, img = pe.abrir(ruta)
            except pe.PeError:
                continue
            with arch:
                analizar.analizar_pe(arch, img)  # no debe lanzar nada que no sea PeError

    def test_bucle_de_descriptores_acotado(self):
        # Un directorio de imports sin terminador no debe colgarse ni leer fuera del archivo.
        b = bytearray(construir_pe(imports=IMPORTS))
        for i in range(0x400, len(b)):
            b[i] = 0x41
        ruta = os.path.join(self.tmp(), "l.exe")
        with open(ruta, "wb") as f:
            f.write(b)
        try:
            arch, img = pe.abrir(ruta)
            arch.cerrar()
        except pe.PeError:
            pass


class TestAnalizar(Base):
    def test_resumen_y_categorias(self):
        ruta = self.exe(imports=IMPORTS, exports=[])
        c, out, _ = self.macky("analizar", ruta)
        self.assertEqual(c, 0)
        self.assertIn("PE32 x86", out)
        self.assertIn("sha256", out)
        self.assertIn("Gráficos: d3d9.dll", out)
        self.assertIn("Steam: steam_api.dll", out)
        self.assertLessEqual(len(out.splitlines()), 30)

    def test_json_y_salida(self):
        ruta = self.exe(imports=IMPORTS)
        c, out, _ = self.macky("analizar", ruta, "--json")
        import json
        d = json.loads(out)
        self.assertEqual(d["arquitectura"], "x86")
        self.assertEqual(len(d["sha256"]), 64)
        md = os.path.join(self.tmp(), "analisis.md")
        c, out, _ = self.macky("analizar", ruta, "--salida", md)
        self.assertEqual(c, 0)
        txt = open(md, encoding="utf-8").read()
        for sec in ("## 1. Identidad", "## 3. DLLs que importa", "## 9. Riesgos"):
            self.assertIn(sec, txt)
        self.assertIn("sin confirmar", txt)
        self.assertIn("`d3d9.dll`", txt)
        self.assertNotIn("Motor | Unreal", txt)  # nada inventado

    def test_packer_es_indicio(self):
        ruta = self.exe(imports=[("kernel32.dll", ["LoadLibraryA"])], nombres_seccion=("UPX0", ".rdata"), flags_text=0xE0000020)
        c, out, _ = self.macky("analizar", ruta)
        self.assertIn("UPX", out)
        self.assertIn("no confirmación", out)
        self.assertIn("escribibles y ejecutables", out)

    def test_archivo_basura(self):
        ruta = os.path.join(self.tmp(), "b.exe")
        open(ruta, "wb").write(b"MZ" + os.urandom(300))
        c, out, _ = self.macky("analizar", ruta)
        self.assertEqual(c, 2)
        c, out, _ = self.macky("analizar", os.path.join(self.tmp(), "no_existe.exe"))
        self.assertEqual(c, 2)

    def test_solo_lectura(self):
        ruta = self.exe(imports=IMPORTS)
        os.chmod(ruta, stat.S_IRUSR)
        antes = open(ruta, "rb").read()
        self.macky("analizar", ruta)
        self.macky("brechas", ruta)
        self.assertEqual(open(ruta, "rb").read(), antes)


FUENTE_X86 = r'''
void X86HybridExecutor::RegisterBuiltinShims() {
    RegisterKernelShims();
    RegisterLuego();
}
void X86HybridExecutor::RegisterKernelShims() {
    RegisterImportHandler("GetTickCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        cpu.regs[0] = exec.Ticks(); return true;
    });
    // RegisterImportHandler("Fantasma", ...) en un comentario no cuenta
    RegisterImportHandler("CreateFileA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b)) return false;
        (void)a; (void)b; cpu.regs[0] = 0u; return true;
    });
    for (const char* n : {"Uno", "Dos"}) {
        RegisterImportHandler(n, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool { return exec.Real(); });
    }
    RegisterImportHandler("Parcial", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        std::fprintf(stderr, "Parcial: caso no implementado\n"); return false;
    });
}
void X86HybridExecutor::RegisterLuego() {
    RegisterImportHandler("CreateFileA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        return exec.Abrir();
    });
    RegisterImportHandler("Direct3DCreate9", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        return exec.D3d();
    });
}
'''
FUENTE_X64 = r'''
void RegistrarX64(X64HybridExecutor& ex) {
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    reg("GetTickCount", [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, e.Ticks()); return true; });
    reg("IsDebuggerPresent", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; });
    for (const char* n : {"d3d12.dll!D3D12CreateDevice", "d3d12.dll!#101"}) reg(n, crear);
}
'''


class TestBrechas(Base):
    def raiz_falsa(self):
        r = self.tmp()
        for sub, nombre, txt in (("x86_recomp", "x86_shims.cpp", FUENTE_X86), ("x64_recomp", "x64_shims.cpp", FUENTE_X64)):
            os.makedirs(os.path.join(r, "src", sub), exist_ok=True)
            with open(os.path.join(r, "src", sub, nombre), "w") as f:
                f.write(txt)
        return r

    def test_extraccion(self):
        res = shims.extraer(self.raiz_falsa())
        x = res["x86"]
        self.assertEqual(x["GetTickCount"]["estado"], "implementado")
        self.assertEqual(x["CreateFileA"]["estado"], "implementado")      # el registro posterior reemplaza al stub
        self.assertEqual(x["CreateFileA"].get("antes"), "stub")
        self.assertEqual(x["Uno"]["estado"], "implementado")
        self.assertIn("Dos", x)
        self.assertEqual(x["Parcial"]["estado"], "parcial")
        self.assertNotIn("Fantasma", x)
        self.assertEqual(res["x64"]["isdebuggerpresent"if False else "IsDebuggerPresent"]["estado"], "stub")
        self.assertIn("d3d12.dll!D3D12CreateDevice", res["x64"])
        self.assertIn("d3d12.dll!#101", res["x64"])

    def test_stub_se_detecta(self):
        self.assertEqual(shims.clasificar("uint32_t a=0; if (!exec.Pop32(cpu, a)) return false; cpu.regs[0] = 1u; return true;"), "stub")
        self.assertEqual(shims.clasificar("cpu.regs[0] = exec.Valor(); return true;"), "implementado")

    def test_informe(self):
        ruta = self.exe(imports=IMPORTS + [("user32.dll", ["Falta1"])], delay=[("dinput8.dll", ["DirectInput8Create"])])
        raiz = self.raiz_falsa()
        c, out, _ = self.macky("brechas", ruta, "--raiz", raiz, "--json")
        import json
        d = json.loads(out)
        est = {(f["dll"], f["funcion"]): f["estado"] for f in d["imports"]}
        self.assertEqual(est[("kernel32.dll", "GetTickCount")], "implementado")
        self.assertEqual(est[("kernel32.dll", "CreateFileA")], "implementado")
        self.assertEqual(est[("kernel32.dll", "Inventada")], "falta")
        self.assertEqual(est[("user32.dll", "Falta1")], "falta")
        self.assertEqual(est[("steam_api.dll", "SteamAPI_Init")], "ajena")
        self.assertEqual(est[("dinput8.dll", "DirectInput8Create")], "falta")   # delay-load x86
        c, out, _ = self.macky("brechas", ruta, "--raiz", raiz)
        self.assertIn("COM", out)
        self.assertLessEqual(len(out.splitlines()), 30)

    def test_contra_repo_real(self):
        # La extracción real debe ver lo que sabemos que existe y nada de una función inventada.
        res = shims.extraer()
        for n in ("CreateFileA", "GetTickCount", "Direct3DCreate9", "LoadLibraryA", "CreateEventW", "OpenMutexA", "DirectInput8Create"):
            self.assertIn(n, res["x86"], n)
        self.assertNotIn("FuncionQueNoExiste", res["x86"])
        self.assertIn("d3d12.dll!D3D12CreateDevice", res["x64"])
        self.assertIn("iswalpha", res["x64"])
        self.assertEqual(res["x86"]["RemoveDirectoryA"]["estado"], "implementado")  # RegisterFileMutationShims reemplaza el stub


class TestLog(Base):
    def test_agrupa_y_prioriza(self):
        ruta = os.path.join(self.tmp(), "a.log")
        with open(ruta, "w") as f:
            for i in range(500):
                f.write("[12:00:%02d] LoadLibrary 'd3d9d.dll' not found at 0x%08x\n" % (i % 60, 0x1000 + i))
            f.write("info: arranque ok\n")
            f.write("FATAL: access violation en 0xdeadbeef\n")
            f.write("\n")
        c, out, _ = self.macky("log", ruta, "--sintomas", os.path.join(self.tmp(), "no.md"))
        self.assertEqual(c, 0)
        self.assertIn("x500", out)
        self.assertIn("FATAL", out)
        self.assertLess(out.index("FATAL"), out.index("x500") + 400)

    def test_sintomas(self):
        d = self.tmp()
        md = os.path.join(d, "sintomas.md")
        with open(md, "w", encoding="utf-8") as f:
            f.write("# i\n\n| Síntoma | Causa | Arreglo | Encontrado en |\n|---|---|---|---|\n"
                    "| El log trae `non2d_tex=N` cada cuadro | cubemap | muestrear cubo | macky-core |\n"
                    "| Otra cosa totalmente distinta aquí | x | y | z |\n")
        ruta = os.path.join(d, "a.log")
        with open(ruta, "w") as f:
            f.write("ok\n[x86 D3D9 fallbacks] non2d_tex=3 frame 9\n")
        c, out, _ = self.macky("log", ruta, "--sintomas", md)
        self.assertIn("sintomas.md:5", out)
        self.assertIn("log línea 2", out)
        self.assertNotIn("sintomas.md:6", out)

    def test_log_grande_en_streaming(self):
        ruta = os.path.join(self.tmp(), "g.log")
        with open(ruta, "w") as f:
            for i in range(200000):
                f.write("tick %d ms handle=0x%x\n" % (i, i * 7))
        c, out, _ = self.macky("log", ruta)
        self.assertEqual(c, 0)
        self.assertIn("200000 líneas, 1 patrones", out)

    def test_bytes_invalidos(self):
        ruta = os.path.join(self.tmp(), "b.log")
        open(ruta, "wb").write(b"error \xff\xfe\x00 raro\n" * 3)
        c, out, _ = self.macky("log", ruta)
        self.assertEqual(c, 0)
        self.assertIn("x3", out)


CTEST_FALLO = """Test project /x/build
    Start 1: test_a
1/3 Test #1: test_a ............................   Passed    0.01 sec
    Start 2: test_b
2/3 Test #2: test_b ............................***Failed    0.02 sec
expected 3 got 4
linea irrelevante
    Start 3: test_c
3/3 Test #3: test_c ............................   Passed    0.01 sec

67% tests passed, 1 tests failed out of 3

The following tests FAILED:
\t  2 - test_b (Failed)
"""


class TestProbar(Base):
    def test_parseo(self):
        resumen, fallos = probar.parsear_ctest(CTEST_FALLO)
        self.assertEqual(resumen, (2, 1, 3))
        self.assertEqual([f["nombre"] for f in fallos], ["test_b"])
        self.assertIn("expected 3 got 4", probar.ultimas(fallos[0]["salida"], 3)[0])

    def test_resumen_sin_fallos(self):
        for t in ("100% tests passed, 0 tests failed out of 38", "100% tests passed out of 38"):
            self.assertEqual(probar.parsear_ctest(t)[0], (38, 0, 38))

    def falsos(self, salida, codigo):
        d = self.tmp()
        for n, cuerpo in (("cmake", "#!/bin/sh\nexit 0\n"),
                          ("ctest", "#!/bin/sh\necho \"$MTL_DEBUG_LAYER|$MACKY_GPU_LEGACY\" >> %s/modos\ncat <<'EOF'\n%s\nEOF\nexit %d\n" % (d, salida, codigo))):
            p = os.path.join(d, n)
            open(p, "w").write(cuerpo)
            os.chmod(p, 0o755)
        return d

    def test_exit_code_y_modos(self):
        d = self.falsos(CTEST_FALLO, 8)
        env = dict(os.environ, PATH=d + os.pathsep + os.environ["PATH"], MACKY_BENCH_LOCK=os.path.join(d, "turno"))
        env.update(MTL_DEBUG_LAYER="1", MACKY_GPU_LEGACY="1")  # no deben colarse en los demás modos
        c, out, _ = self.macky("probar", env=env)
        self.assertEqual(c, 1)
        self.assertIn("FALLÓ test_b", out)
        self.assertEqual(out.count("[normal]") + out.count("[mtl]") + out.count("[legacy]"), 3)
        self.assertEqual(open(os.path.join(d, "modos")).read().split(), ["|", "1|", "|1"])
        self.assertNotIn("test_a", out)

    def test_verde(self):
        ok = "1/1 Test #1: t ......   Passed    0.01 sec\n\n100% tests passed, 0 tests failed out of 1\n"
        d = self.falsos(ok, 0)
        env = dict(os.environ, PATH=d + os.pathsep + os.environ["PATH"], MACKY_BENCH_LOCK=os.path.join(d, "turno"))
        c, out, _ = self.macky("probar", "--modo", "normal", "-R", "t", env=env)
        self.assertEqual(c, 0)
        self.assertIn("todo en verde", out)
        self.assertFalse(os.path.exists(os.path.join(d, "turno")))  # siempre lo suelta

    def test_turno_ajeno(self):
        d = self.falsos(CTEST_FALLO, 8)
        turno = os.path.join(d, "turno")
        os.mkdir(turno)
        env = dict(os.environ, PATH=d + os.pathsep + os.environ["PATH"], MACKY_BENCH_LOCK=turno)
        c, out, _ = self.macky("probar", "--espera", "0", env=env)
        self.assertEqual(c, 3)
        self.assertTrue(os.path.isdir(turno))  # no borra el turno de otro
        self.assertFalse(os.path.exists(os.path.join(d, "modos")))  # no corrió nada


class TestCorrer(Base):
    def juego(self, cuerpo, app=False):
        d = self.tmp()
        if app:
            mac = os.path.join(d, "Juego.app", "Contents", "MacOS")
            os.makedirs(mac)
            import plistlib
            with open(os.path.join(d, "Juego.app", "Contents", "Info.plist"), "wb") as f:
                plistlib.dump({"CFBundleExecutable": "Juego"}, f)
            ruta = os.path.join(mac, "Juego")
        else:
            ruta = os.path.join(d, "juego.sh")
        with open(ruta, "w") as f:
            f.write("#!/bin/sh\n" + cuerpo + "\n")
        os.chmod(ruta, 0o755)
        return (os.path.join(d, "Juego.app") if app else ruta), d

    def correr(self, objetivo, d, *a):
        env = dict(os.environ, MACKY_BENCH_LOCK=os.path.join(d, "turno"))
        return self.macky("correr", objetivo, "--log", os.path.join(d, "j.log"), *a, env=env)

    def test_hasta_cierra_y_suelta_turno(self):
        j, d = self.juego('echo "arrancando $MI_VAR"; echo "[d3d9] error: textura perdida"; echo "menu listo"; sleep 30')
        t = time.monotonic()
        c, out, _ = self.correr(j, d, "--hasta", "menu listo", "--env", "MI_VAR=hola")
        self.assertEqual(c, 0, out)
        self.assertLess(time.monotonic() - t, 15)
        self.assertIn("OK: el log mostró --hasta", out)
        self.assertIn("textura perdida", out)  # el resumen trae los errores
        self.assertIn("arrancando hola", open(os.path.join(d, "j.log")).read())
        self.assertFalse(os.path.exists(os.path.join(d, "turno")))

    def test_caida_por_senal(self):
        j, d = self.juego('echo antes; kill -SEGV $$')
        c, out, _ = self.correr(j, d)
        self.assertEqual(c, 1)
        self.assertIn("SE CAYÓ con SIGSEGV", out)

    def test_cuelgue_y_tope(self):
        j, d = self.juego('echo una; sleep 30')
        c, out, _ = self.correr(j, d, "--quieto", "1", "--max", "20")
        self.assertEqual(c, 1)
        self.assertIn("COLGADO", out)
        c, out, _ = self.correr(j, d, "--max", "1")
        self.assertEqual(c, 0)  # sin --hasta, llegar al tope no es fallo
        self.assertIn("TOPE de 1s", out)

    def test_fallo_y_app(self):
        j, d = self.juego('echo "Assertion failed: x"; sleep 30', app=True)
        c, out, _ = self.correr(j, d, "--fallo", "Assertion failed", "--json")
        self.assertEqual(c, 1)
        datos = json.loads(out)
        self.assertEqual(datos["motivo"], "fallo")
        self.assertTrue(datos["ejecutable"].endswith("Contents/MacOS/Juego"))

    def test_salida_normal_sin_hasta_es_fallo(self):
        j, d = self.juego('echo fin; exit 0')
        c, out, _ = self.correr(j, d, "--hasta", "nunca")
        self.assertEqual(c, 1)
        self.assertIn("sin ver --hasta", out)

    def test_turno_ajeno(self):
        j, d = self.juego('echo x')
        os.mkdir(os.path.join(d, "turno"))
        c, out, _ = self.correr(j, d, "--espera", "0")
        self.assertEqual(c, 3)
        self.assertFalse(os.path.exists(os.path.join(d, "j.log")))


class TestMedir(Base):
    def medir(self, d, *a):
        r = subprocess.run([sys.executable, MACKY, "medir", *a], capture_output=True, text=True,
                           env=dict(os.environ, MACKY_BENCH_LOCK=os.path.join(d, "lock")))
        self.assertFalse(os.path.exists(os.path.join(d, "lock")))  # siempre suelta el turno
        return r

    def bench(self, d, cuerpo):
        ruta = os.path.join(d, "bench.sh")
        with open(ruta, "w") as f:
            f.write("#!/bin/sh\n" + cuerpo)
        os.chmod(ruta, 0o755)
        return ruta

    def test_cambio_y_ruido(self):
        d = self.tmp()
        b = self.bench(d, 'echo "BENCH us=$V rss=5"; echo "otra us=999"\n')
        r = self.medir(d, "a=V=10 " + b, "b=V=13 " + b, "c=V=10.1 " + b, "--veces", "5", "--lineas", "^BENCH", "--json")
        self.assertEqual(r.returncode, 0, r.stdout)
        filas = {(f["campo"], f["variante"]): f for f in json.loads(r.stdout)["filas"]}
        self.assertEqual(filas[("us", "a")]["mediana"], 10)  # ignora la línea que no es BENCH
        self.assertEqual(filas[("us", "b")]["veredicto"], "CAMBIO")
        self.assertEqual(filas[("us", "c")]["veredicto"], "ruido")
        self.assertIn(("pared_s", "a"), filas)

    def test_salida_distinta_y_fallo(self):
        d = self.tmp()
        b = self.bench(d, 'echo "res=$R t=1"; exit ${X:-0}\n')
        r = self.medir(d, "a=R=1 " + b, "b=R=2 " + b, "--veces", "2", "--igual", "^res=.*")
        self.assertEqual(r.returncode, 1)
        self.assertIn("SALIDA DISTINTA", r.stdout)
        self.assertIn("menos de 5", r.stdout)
        r = self.medir(d, "a=X=3 " + b, "--veces", "1")
        self.assertEqual(r.returncode, 1)
        self.assertIn("FALLARON 1", r.stdout)
        self.assertEqual(self.medir(d, "sin-igual").returncode, 64)


class TestHookSugerir(Base):
    HOOK = os.path.join(os.path.dirname(MACKY), "hooks", "sugerir_macky.py")

    def hook(self, comando, cwd, sesion, tmp):
        datos = json.dumps({"tool_name": "Bash", "session_id": sesion, "cwd": cwd, "tool_input": {"command": comando}})
        r = subprocess.run([sys.executable, self.HOOK], input=datos, capture_output=True, text=True,
                           env=dict(os.environ, MACKY_GAMES_ROOT="/juegos", TMPDIR=tmp))
        self.assertEqual(r.returncode, 0)  # nunca bloquea
        return json.loads(r.stdout)["hookSpecificOutput"]["additionalContext"] if r.stdout else ""

    def test_sugiere_una_vez_y_sin_falsos(self):
        tmp = self.tmp()
        self.assertIn("macky probar", self.hook("cmake --build b && ctest --test-dir b", "/juegos/sims2-mac", "s1", tmp))
        self.assertEqual(self.hook("ctest -R x", "/juegos/sims2-mac", "s1", tmp), "")  # una vez por sesión
        c = self.hook("pgrep -fl Juego; tail -5 /tmp/j.log", "/juegos/x", "s2", tmp)
        self.assertIn("macky correr", c)
        self.assertIn("macky log", c)
        self.assertIn("macky funcion", self.hook("objdump -d --start-address=0x401000 a.exe", "/juegos/x", "s3", tmp))
        for cmd, cwd in (("grep -n ctest CMakeLists.txt", "/juegos/x"), ("ctest", "/otro/proyecto"),
                         ("/juegos/macky-core/tools/macky log /tmp/j.log", "/juegos/x"), ("git status", "/juegos/x")):
            self.assertEqual(self.hook(cmd, cwd, "s4", tmp), "", cmd)


class TestHookContexto(Base):
    HOOK = os.path.join(os.path.dirname(MACKY), "hooks", "aviso_contexto.py")

    def transcripcion(self, d, ctx):
        ruta = os.path.join(d, "t.jsonl")
        with open(ruta, "a") as f:
            f.write(json.dumps({"type": "assistant", "message": {"usage": {"input_tokens": 2, "cache_read_input_tokens": ctx - 2}}}) + "\n")
            f.write(json.dumps({"type": "assistant", "isSidechain": True, "message": {"usage": {"input_tokens": 1}}}) + "\n")
            f.write(json.dumps({"type": "user", "message": {"content": "x"}}) + "\n")
        return ruta

    def hook(self, ruta, cwd, sesion, tmp):
        datos = json.dumps({"tool_name": "Bash", "session_id": sesion, "cwd": cwd, "transcript_path": ruta})
        r = subprocess.run([sys.executable, self.HOOK], input=datos, capture_output=True, text=True,
                           env=dict(os.environ, MACKY_GAMES_ROOT="/juegos", TMPDIR=tmp))
        self.assertEqual(r.returncode, 0)  # nunca bloquea
        return json.loads(r.stdout) if r.stdout else {}

    def test_avisa_una_vez_por_umbral(self):
        tmp = self.tmp()
        ruta = self.transcripcion(tmp, 150000)
        self.assertEqual(self.hook(ruta, "/juegos/x", "s1", tmp), {})          # bajo el umbral
        self.transcripcion(tmp, 210000)
        o = self.hook(ruta, "/juegos/x", "s1", tmp)
        self.assertIn("~210k", o["systemMessage"])
        self.assertIn("sesión nueva", o["hookSpecificOutput"]["additionalContext"])
        self.assertEqual(self.hook(ruta, "/juegos/x", "s1", tmp), {})          # mismo umbral: una vez
        self.transcripcion(tmp, 260000)
        self.assertEqual(self.hook(ruta, "/juegos/x", "s1", tmp), {})          # aún en el escalón de 200k
        self.transcripcion(tmp, 305000)
        self.assertIn("~305k", self.hook(ruta, "/juegos/x", "s1", tmp)["systemMessage"])
        self.assertIn("~305k", self.hook(ruta, "/juegos/x", "s2", tmp)["systemMessage"])  # otra sesión
        self.assertEqual(self.hook(ruta, "/otro", "s3", tmp), {})               # fuera de MackyGames
        self.assertEqual(self.hook(os.path.join(tmp, "no"), "/juegos/x", "s4", tmp), {})


class TestHooksAntigravity(Base):
    """Los mismos hooks llamados por Antigravity: camelCase, PreInvocation e injectSteps."""
    HOOKS = os.path.join(os.path.dirname(MACKY), "hooks")

    def paso(self, ruta, ctx, comandos):
        with open(ruta, "a") as f:
            f.write(json.dumps({"type": "USER_INPUT", "content": "x"}) + "\n")
            f.write(json.dumps({"type": "PLANNER_RESPONSE", "input_tokens": 100, "cache_read_tokens": ctx - 100,
                                "tool_calls": [{"name": "run_command", "args": {"CommandLine": json.dumps(c)}} for c in comandos]
                                + [{"name": "read_file", "args": {"Path": "\"/x\""}}]}) + "\n")
            f.write(json.dumps({"type": "GENERIC", "content": "OK"}) + "\n")

    def hook(self, nombre, ruta, tmp, evento="PreInvocation", cwd="/juegos/x", conv="c1"):
        datos = json.dumps({"conversationId": conv, "transcriptPath": ruta, "hookEventName": evento, "cwd": cwd,
                            "workspacePaths": [cwd], "invocationNum": 1})
        r = subprocess.run([sys.executable, os.path.join(self.HOOKS, nombre)], input=datos, capture_output=True,
                           text=True, env=dict(os.environ, MACKY_GAMES_ROOT="/juegos", TMPDIR=tmp))
        self.assertEqual(r.returncode, 0)
        return json.loads(r.stdout)  # siempre JSON válido: Antigravity lee la salida estricta

    def texto(self, o):
        return o["injectSteps"][0]["systemMessage"]["systemMessage"] if o else ""

    def test_contexto(self):
        tmp = self.tmp()
        ruta = os.path.join(tmp, "transcript.jsonl")
        self.paso(ruta, 120000, [])
        self.assertEqual(self.hook("aviso_contexto.py", ruta, tmp), {})
        self.paso(ruta, 230000, [])
        o = self.hook("aviso_contexto.py", ruta, tmp)
        self.assertIn("~230k", self.texto(o))
        self.assertIn("sesión nueva", o["injectSteps"][0]["systemMessage"]["metadata"]["user_markdown"])
        self.assertEqual(set(o), {"injectSteps"})  # sin claves que Antigravity rechace
        self.assertEqual(self.hook("aviso_contexto.py", ruta, tmp), {})              # una vez por escalón
        self.assertEqual(self.hook("aviso_contexto.py", ruta, tmp, evento="PostToolUse", conv="c2"), {})

    def test_sugerir(self):
        tmp = self.tmp()
        ruta = os.path.join(tmp, "transcript.jsonl")
        self.paso(ruta, 1000, ["cd /juegos/x && ctest --test-dir build", "tail -40 /tmp/juego.log"])
        t = self.texto(self.hook("sugerir_macky.py", ruta, tmp))
        self.assertIn("macky probar", t)
        self.assertIn("macky log", t)
        self.assertEqual(self.hook("sugerir_macky.py", ruta, tmp), {})               # una vez por conversación
        self.paso(ruta, 1000, ["ls"])
        self.assertEqual(self.hook("sugerir_macky.py", ruta, tmp, conv="c3"), {})
        self.paso(ruta, 1000, ["pgrep -fl Juego"])
        self.assertEqual(self.hook("sugerir_macky.py", ruta, tmp, cwd="/otro", conv="c4"), {})


class TestNuevo(Base):
    def test_crea_y_rehusa(self):
        d = self.tmp()
        c, out, _ = self.macky("nuevo", "Juego-Prueba", "--destino", d)
        self.assertEqual(c, 0, out)
        r = os.path.join(d, "juego-prueba-mac")
        for f in ("PLAN.md", ".gitignore", "README.md", "LICENSE", "AGENTS.md", "CLAUDE.md", "docs/analisis.md", "guiones/README.md", "guiones/arranque.txt"):
            self.assertTrue(os.path.isfile(os.path.join(r, f)), f)
        self.assertIn("../AGENTS.md", open(os.path.join(r, "AGENTS.md")).read())
        self.assertEqual(open(os.path.join(r, "CLAUDE.md")).read().strip(), "@AGENTS.md")
        self.assertFalse(os.path.exists(os.path.join(r, ".git")))
        self.assertIn("## 1. Identidad", open(os.path.join(r, "docs", "analisis.md")).read())
        guion = open(os.path.join(r, "guiones", "arranque.txt")).read()
        self.assertIn("captura juego_prueba_arranque.png", guion)
        self.assertTrue(guion.rstrip().endswith("salir"))
        self.assertIn("docs/guion.md", open(os.path.join(r, "PLAN.md")).read())
        self.assertFalse(os.path.exists(os.path.join(r, "KANBAN.md")))
        readme = open(os.path.join(r, "README.md"), encoding="utf-8").read()
        self.assertTrue(readme.startswith("# juego-prueba para Mac"))
        self.assertIn("## Licencia", readme)
        self.assertIn("[licencia MIT](LICENSE)", readme)
        self.assertNotIn("{", readme)
        lic = open(os.path.join(r, "LICENSE"), encoding="utf-8").read()
        self.assertTrue(lic.startswith("MIT License"))
        self.assertIn("Copyright (c) %d Lovozeto - Esteban Loboguerrero" % datetime.date.today().year, lic)
        gi = open(os.path.join(r, ".gitignore"), encoding="utf-8").read().split()
        for regla in ("*.exe", "build/", ".DS_Store", ".claude/worktrees/"):
            self.assertIn(regla, gi)
        marca = os.path.join(r, "PLAN.md")
        open(marca, "a").write("mio\n")
        c, out, _ = self.macky("nuevo", "juego-prueba-mac", "--destino", d)
        self.assertEqual(c, 1)
        self.assertIn("mio", open(marca).read())

    def test_nombre_malo(self):
        d = self.tmp()
        for n in ("../x", "a b", "", "a/b"):
            c, _, _ = self.macky("nuevo", n, "--destino", d)
            self.assertEqual(c, 2, n)
        self.assertEqual(os.listdir(d), [])


class TestTokens(Base):
    def transcripcion(self, raiz, repo, filas):
        d = os.path.join(raiz, "-Users-x-MackyGames-" + repo)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "s.jsonl"), "w") as f:
            for i, (ts, uso, herramientas) in enumerate(filas):
                contenido = [{"type": "tool_use", "id": "t%d_%d" % (i, k), "name": n, "input": inp}
                             for k, (n, inp) in enumerate(herramientas)]
                f.write(json.dumps({"type": "assistant", "timestamp": ts, "sessionId": "s1",
                                    "message": {"id": "m%d" % i, "usage": uso, "content": contenido}}) + "\n")
                f.write("no es json\n")

    def test_antes_y_despues(self):
        raiz = self.tmp()
        u = {"input_tokens": 10, "cache_read_input_tokens": 990, "output_tokens": 5}
        self.transcripcion(raiz, "juego-mac", [
            ("2026-01-01T10:00:00Z", u, [("Bash", {"command": "cd /x && pgrep -fl Juego"}),
                                          ("Bash", {"command": "tail -50 /tmp/juego.log"})]),
            ("2026-01-01T11:00:00Z", u, [("Bash", {"command": "ctest --test-dir build"}),
                                          ("SendMessage", {"to": "a", "message": "b"})]),
            ("2026-01-02T10:00:00Z", u, [("Bash", {"command": "tools/macky correr x.app --hasta fin"}),
                                          ("Bash", {"command": "../macky-core/tools/macky probar"})]),
        ])
        c, out, _ = self.macky("tokens", "--raiz", raiz, "--proyecto", "juego-mac", "--corte", "2026-01-02T00:00Z", "--json")
        self.assertEqual(c, 0, out)
        p = json.loads(out)["proyectos"]["juego-mac"]
        self.assertEqual(p["antes"]["respuestas"], 2)
        self.assertEqual(p["antes"]["contexto_promedio"], 1000)
        self.assertEqual(p["antes"]["cuentas"], {"vigilar": 1, "leer_log": 1, "pruebas": 1, "mensajes": 1})
        self.assertEqual(p["despues"]["cuentas"], {"macky:correr": 1, "macky:probar": 1})  # macky probar no cuenta como pruebas
        self.assertEqual(p["despues"]["por_100"]["macky"], 200.0)

    def test_sin_transcripciones_y_fecha_mala(self):
        raiz = self.tmp()
        c, out, _ = self.macky("tokens", "--raiz", raiz, "--proyecto", "nada-mac", "--corte", "2026-01-01")
        self.assertEqual(c, 0, out)
        self.assertIn("sin transcripciones", out)
        c, out, _ = self.macky("tokens", "--raiz", raiz, "--corte", "ayer")
        self.assertEqual(c, 64)


def tsv_barrido(filas, kind="d3d9", tool="8-aaaa"):
    """Barrido sintético: filas = [(hash, nombre, estado, motivo, out_hash)]."""
    t = "# macky-barrido 1\n# kind %s\n# tool %s\n# os 26A\n%s\n" % (kind, tool, "\t".join(barrido.COLUMNAS))
    for h, n, st, mo, o in filas:
        t += "\t".join([h, n, "vs", "vs_1_1", st, mo or "-", o or "-", "1.50"]) + "\n"
    return t


def palabras(*t):
    return b"".join(struct.pack("<I", x) for x in t)


class TestBarrido(Base):
    def escribir(self, nombre, texto):
        ruta = os.path.join(self.tmp(), nombre)
        with open(ruta, "w") as f:
            f.write(texto)
        return ruta

    def test_comparar_clasifica_y_falla_con_regresiones(self):
        antes = self.escribir("a.tsv", tsv_barrido([
            ("h1", "uno", "ok", "", "m1"), ("h2", "dos", "ok", "", "m2"), ("h3", "tres", "failed", "op 7", ""),
            ("h4", "cuatro", "ok", "", "m4"), ("h5", "cinco", "failed", "op 8", ""), ("h6", "seis", "ok", "", "m6")]))
        desp = self.escribir("b.tsv", tsv_barrido([
            ("h1", "uno", "ok", "", "m1"), ("h2", "dos", "failed", "op 9", ""), ("h3", "tres", "ok", "", "m3"),
            ("h4", "cuatro", "ok", "", "m4bis"), ("h5", "cinco", "failed", "op 11", ""), ("h7", "siete", "failed", "x", "")]))
        c, out, _ = self.macky("barrido", "comparar", antes, desp)
        self.assertEqual(c, 1, out)
        self.assertIn("regresiones 1, arreglados 1, fallos nuevos 1, MSL cambiado 1, iguales 1", out)
        self.assertIn("REGRESIONES", out)
        self.assertIn("dos  op 9", out)
        self.assertIn("Motivo de fallo cambiado", out)
        self.assertIn("Solo en ANTES (1)", out)
        c, out, _ = self.macky("barrido", "comparar", antes, desp, "--json")
        datos = __import__("json").loads(out)
        self.assertEqual(datos["cuentas"]["regresiones"], 1)

    def test_comparar_sin_regresiones_sale_0(self):
        a = self.escribir("a.tsv", tsv_barrido([("h1", "uno", "failed", "op 7", ""), ("h2", "dos", "ok", "", "m")]))
        b = self.escribir("b.tsv", tsv_barrido([("h1", "uno", "ok", "", "m1"), ("h2", "dos", "ok", "", "m")]))
        c, out, _ = self.macky("barrido", "comparar", a, b)
        self.assertEqual(c, 0, out)
        self.assertIn("arreglados 1", out)

    def test_comparar_tipos_distintos_o_archivo_ajeno(self):
        a = self.escribir("a.tsv", tsv_barrido([("h1", "uno", "ok", "", "m")]))
        b = self.escribir("b.tsv", tsv_barrido([("h1", "uno", "ok", "", "m")], kind="dxil"))
        self.assertEqual(self.macky("barrido", "comparar", a, b)[0], 2)
        x = self.escribir("x.tsv", "hola\n")
        self.assertEqual(self.macky("barrido", "comparar", a, x)[0], 2)

    def test_resumen_agrupa_motivos(self):
        a = self.escribir("a.tsv", tsv_barrido([("h1", "uno", "ok", "", "m"), ("h2", "dos", "failed", "opcode 7 @12", ""),
                                                ("h3", "tres", "failed", "opcode 9 @40", "")]))
        c, out, _ = self.macky("barrido", "resumen", a)
        self.assertEqual(c, 0)
        self.assertIn("3 shaders", out)
        self.assertRegex(out, r"2 failed\s+opcode <n> @<n>")

    def test_motivos_sin_numeros(self):
        self.assertEqual(barrido.normalizar_motivo("op 0x1F en 123"), "op <hex> en <n>")

    def test_destino_dentro_del_repo_se_rechaza(self):
        carpeta = self.tmp()
        c, _, err = self.macky("barrido", "correr", "d3d9", carpeta, "--destino", os.path.join(RAIZ, "barridos_prueba"))
        self.assertEqual(c, 2)
        self.assertIn("fuera del repo", err)
        self.assertFalse(os.path.exists(os.path.join(RAIZ, "barridos_prueba")))

    def test_correr_y_comparar_de_punta_a_punta(self):
        if not barrido.buscar_formatos():
            self.skipTest("macky_formatos no está compilado")
        shaders, dest = self.tmp(), self.tmp()
        ok = palabras(0xFFFE0101, 1, 0xC00F0000, 0x90E40000, 0xFFFF)
        malo = palabras(0xFFFE0101, 0x7F, 0xC00F0000, 0x90E40000, 0xFFFF)  # opcode que el traductor rechaza
        datos = {"a.bin": ok, "b.bin": palabras(0xFFFF0300, 0xFFFF), "c.bin": malo, "e.bin": b"no soy un shader"}
        for n, d in datos.items():
            with open(os.path.join(shaders, n), "wb") as f:
                f.write(d)
        c, out, err = self.macky("barrido", "correr", "d3d9", shaders, "--destino", dest, "--etiqueta", "uno")
        self.assertEqual(c, 0, out + err)
        self.assertIn("4 shaders", out)
        meta, filas = barrido.leer_barrido(os.path.join(dest, "uno.tsv"))
        self.assertEqual(meta["kind"], "d3d9")
        estados = {f["name"]: f["status"] for f in filas}
        self.assertEqual(estados, {"a.bin": "ok", "b.bin": "ok", "c.bin": "failed", "e.bin": "failed"})
        self.assertTrue(all(len(f["hash"]) == 64 for f in filas))
        self.assertTrue(all(len(f["out_hash"]) == 64 for f in filas if f["status"] == "ok"))
        # Mismo contenido, mismo traductor: nada cambió.
        self.assertEqual(self.macky("barrido", "correr", "d3d9", shaders, "--destino", dest, "--etiqueta", "dos")[0], 0)
        c, out, _ = self.macky("barrido", "comparar", "uno", "dos", "--destino", dest)
        self.assertEqual(c, 0, out)
        self.assertIn("regresiones 0, arreglados 0, fallos nuevos 0, MSL cambiado 0, iguales 4", out)
        # Un tercer barrido simulado: a.bin ya no traduce (regresión) y c.bin cambia de salida.
        with open(os.path.join(dest, "uno.tsv")) as f:
            texto = f.read()
        lineas = []
        for l in texto.split("\n"):
            cel = l.split("\t")
            if len(cel) == 8 and cel[1] == "a.bin":
                cel[4], cel[5], cel[6] = "failed", "rompió", "-"
            if len(cel) == 8 and cel[1] == "b.bin":
                cel[6] = "0" * 64
            lineas.append("\t".join(cel))
        with open(os.path.join(dest, "tres.tsv"), "w") as f:
            f.write("\n".join(lineas))
        c, out, _ = self.macky("barrido", "comparar", "uno", "tres", "--destino", dest)
        self.assertEqual(c, 1, out)
        self.assertIn("a.bin  rompió", out)
        self.assertIn("MSL cambiado 1", out)

    def test_dxil_sin_dxbc_falla_por_archivo_no_por_barrido(self):
        if not barrido.buscar_formatos():
            self.skipTest("macky_formatos no está compilado")
        shaders, dest = self.tmp(), self.tmp()
        with open(os.path.join(shaders, "x.dxil"), "wb") as f:
            f.write(b"no es DXBC ni hlslc")
        c, out, err = self.macky("barrido", "correr", "dxil", shaders, "--destino", dest, "--etiqueta", "d")
        self.assertEqual(c, 0, out + err)
        _, filas = barrido.leer_barrido(os.path.join(dest, "d.tsv"))
        self.assertEqual(filas[0]["status"], "failed")


class TestLanzador(Base):
    def test_descubre_subcomandos(self):
        c, out, _ = self.macky("--help")
        for s in ("analizar", "barrido", "brechas", "log", "probar", "nuevo", "tokens"):
            self.assertIn(s, out)

    def test_subcomando_roto_no_tumba_a_los_demas(self):
        ruta = os.path.join(RAIZ, "tools", "macky_cli", "zz_roto_prueba.py")
        try:
            open(ruta, "w").write("raise RuntimeError('a propósito')\nAYUDA='x'\n")
            c, out, _ = self.macky("--help")
            self.assertIn("analizar", out)
            self.assertIn("(roto)", out)
        finally:
            os.remove(ruta)


if __name__ == "__main__":
    unittest.main()
