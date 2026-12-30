"""Tests for tools/macky (stdlib only, no game files: the PE images are built here).

Run: python3 -m unittest tests/test_macky_cli.py   (or ctest, if CMake registers it)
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

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.dont_write_bytecode = True
warnings.simplefilter("ignore", ResourceWarning)

from macky_cli import analyze, common, gaps, log, new, pe, shims, sweep  # noqa: E402
from macky_cli import test as test_cmd  # noqa: E402

MACKY = os.path.join(ROOT, "tools", "macky")


def build_pe(is64=False, imports=(), delay=(), exports=(), section_names=(".text", ".rdata"), flags_text=0x60000020,
             tls=False):
    """Synthetic PE: .text at RVA 0x1000, .rdata at 0x2000 with imports, delay-load and exports.
    imports/delay: [(dll, [name | ordinal int])]."""
    sz = 8 if is64 else 4
    base = 0x2000
    d = bytearray()

    def rva():
        return base + len(d)

    def u32(x):
        d.extend(struct.pack("<I", x))

    # import descriptors (filled in at the end)
    n_desc = len(imports)
    desc_off = len(d)
    d.extend(b"\0" * (20 * (n_desc + 1)))
    delay_off = len(d)
    d.extend(b"\0" * (32 * (len(delay) + 1)))

    def tables(entries):
        out = []
        for dll, funcs in entries:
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
                d[slots + i * sz:slots + (i + 1) * sz] = struct.pack("<Q" if is64 else "<I", v)
            name = rva()
            d.extend(dll.encode() + b"\0")
            out.append((ilt, iat, name))
        return out

    ti = tables(imports)
    td = tables(delay)
    for i, (ilt, iat, name) in enumerate(ti):
        struct.pack_into("<IIIII", d, desc_off + 20 * i, ilt, 0, 0, name, iat)
    for i, (ilt, iat, name) in enumerate(td):
        struct.pack_into("<IIIIIIII", d, delay_off + 32 * i, 1, name, 0, iat, ilt, 0, 0, 0)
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
        d.extend(b"sample.dll\0")
        for i, n in enumerate(exports):
            struct.pack_into("<I", d, funcs_rva - base + 4 * i, 0x1000)
            struct.pack_into("<I", d, names_rva - base + 4 * i, rva())
            d.extend(n.encode() + b"\0")
        struct.pack_into("<IIHHIIIIIII", d, exp_start, 0, 0, 0, 0, dllname, 1, len(exports), len(exports), funcs_rva, names_rva, ords_rva)
        exp_size = len(d) - exp_start
    rdata = bytes(d) + b"\0" * ((-len(d)) % 0x200)

    text = b"\x90" * 0x200
    n_dirs = 16
    opt_size = (112 if is64 else 96) + 8 * n_dirs
    dirs = [(0, 0)] * n_dirs
    dirs[0] = (exp_rva, exp_size)
    dirs[1] = (base + desc_off, 20 * (n_desc + 1)) if imports else (0, 0)
    dirs[13] = (base + delay_off, 32 * (len(delay) + 1)) if delay else (0, 0)
    opt = bytearray()
    opt += struct.pack("<H", 0x20B if is64 else 0x10B) + b"\x0e\x00"
    opt += struct.pack("<III", 0x200, len(rdata), 0)
    opt += struct.pack("<II", 0x1000, 0x1000)  # entry, base of code
    if is64:
        opt += struct.pack("<Q", 0x140000000)
    else:
        opt += struct.pack("<II", 0x2000, 0x400000)
    opt += struct.pack("<II", 0x1000, 0x200)  # alignments
    opt += struct.pack("<HHHHHH", 6, 0, 0, 0, 6, 0)
    opt += struct.pack("<IIII", 0, 0x2000 + len(rdata), 0x200, 0)
    opt += struct.pack("<HH", 2, 0)  # GUI subsystem
    opt += struct.pack("<QQQQ" if is64 else "<IIII", 0x100000, 0x1000, 0x100000, 0x1000)
    opt += struct.pack("<II", 0, n_dirs)
    for r, s in dirs:
        opt += struct.pack("<II", r, s)
    assert len(opt) == opt_size, (len(opt), opt_size)
    nsec = 2
    coff = struct.pack("<HHIIIHH", 0x8664 if is64 else 0x14C, nsec, 0x5F000000, 0, 0, opt_size, 0x0102)
    sec = b""
    sec += struct.pack("<8sIIIIIIHHI", section_names[0].encode(), 0x200, 0x1000, 0x200, 0x200, 0, 0, 0, 0, flags_text)
    sec += struct.pack("<8sIIIIIIHHI", section_names[1].encode(), len(rdata), 0x2000, len(rdata), 0x400, 0, 0, 0, 0, 0x40000040)
    dos = b"MZ" + b"\0" * 0x3A + struct.pack("<I", 0x40)
    header = dos + b"PE\0\0" + coff + bytes(opt) + sec
    header += b"\0" * (0x200 - len(header))
    return header + text + rdata


class Base(unittest.TestCase):
    def tmp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        return d.name

    def exe(self, **kw):
        path = os.path.join(self.tmp(), "sample.exe")
        with open(path, "wb") as f:
            f.write(build_pe(**kw))
        return path

    def macky(self, *a, **kw):
        r = subprocess.run([sys.executable, MACKY] + list(a), capture_output=True, text=True, **kw)
        return r.returncode, r.stdout, r.stderr


IMPORTS = [("KERNEL32.dll", ["GetTickCount", "CreateFileA", "Invented"]), ("d3d9.dll", ["Direct3DCreate9"]),
           ("WS2_32.dll", [4]), ("steam_api.dll", ["SteamAPI_Init"])]


class TestPe(Base):
    def test_pe32_imports_and_exports(self):
        path = self.exe(imports=IMPORTS, delay=[("dinput8.dll", ["DirectInput8Create"])], exports=["Alpha", "Beta"])
        f, img = pe.open_pe(path)
        with f:
            self.assertEqual((img.kind, img.arch), ("PE32", "x86"))
            ims = {(i["dll"], i["name"] or i["ordinal"], i["delayed"]) for i in img.imports}
            self.assertIn(("kernel32.dll", "GetTickCount", False), ims)
            self.assertIn(("ws2_32.dll", 4, False), ims)
            self.assertIn(("dinput8.dll", "DirectInput8Create", True), ims)
            self.assertEqual([e["name"] for e in img.exports], ["Alpha", "Beta"])
            self.assertEqual(img.warnings, [])

    def test_pe32_plus(self):
        path = self.exe(is64=True, imports=IMPORTS, delay=[("d3d12.dll", [101])])
        f, img = pe.open_pe(path)
        with f:
            self.assertEqual((img.kind, img.arch), ("PE32+", "x64"))
            self.assertEqual(len(img.imports), 7)
            self.assertTrue(any(i["ordinal"] == 101 and i["delayed"] for i in img.imports))

    def test_not_a_pe(self):
        path = os.path.join(self.tmp(), "x.exe")
        for data in (b"", b"MZ", b"hello" * 100, b"MZ" + b"\0" * 100):
            with open(path, "wb") as f:
                f.write(data)
            with self.assertRaises(pe.PeError):
                pe.open_pe(path)

    def test_corrupt_never_crashes(self):
        base = build_pe(imports=IMPORTS, delay=[("dinput8.dll", ["DirectInput8Create"])], exports=["A", "B"])
        rnd = random.Random(7)
        path = os.path.join(self.tmp(), "c.exe")
        cases = [base[:n] for n in range(0, len(base), 37)]
        for _ in range(300):
            b = bytearray(base)
            for _ in range(rnd.randint(1, 12)):
                b[rnd.randrange(len(b))] = rnd.randrange(256)
            cases.append(bytes(b))
        for b in cases:
            with open(path, "wb") as f:
                f.write(b)
            try:
                f, img = pe.open_pe(path)
            except pe.PeError:
                continue
            with f:
                analyze.analyze_pe(f, img)  # must not raise anything other than PeError

    def test_descriptor_loop_is_bounded(self):
        # An import directory without a terminator must not hang or read outside the file.
        b = bytearray(build_pe(imports=IMPORTS))
        for i in range(0x400, len(b)):
            b[i] = 0x41
        path = os.path.join(self.tmp(), "l.exe")
        with open(path, "wb") as f:
            f.write(b)
        try:
            f, img = pe.open_pe(path)
            f.close()
        except pe.PeError:
            pass


class TestAnalyze(Base):
    def test_summary_and_categories(self):
        path = self.exe(imports=IMPORTS, exports=[])
        c, out, _ = self.macky("analyze", path)
        self.assertEqual(c, 0)
        self.assertIn("PE32 x86", out)
        self.assertIn("sha256", out)
        self.assertIn("Graphics: d3d9.dll", out)
        self.assertIn("Steam: steam_api.dll", out)
        self.assertLessEqual(len(out.splitlines()), 30)

    def test_json_and_output(self):
        path = self.exe(imports=IMPORTS)
        c, out, _ = self.macky("analyze", path, "--json")
        import json
        d = json.loads(out)
        self.assertEqual(d["architecture"], "x86")
        self.assertEqual(len(d["sha256"]), 64)
        md = os.path.join(self.tmp(), "analysis.md")
        c, out, _ = self.macky("analyze", path, "--output", md)
        self.assertEqual(c, 0)
        txt = open(md, encoding="utf-8").read()
        for sec in ("## 1. Identity", "## 3. Imported DLLs", "## 9. Risks"):
            self.assertIn(sec, txt)
        self.assertIn("unconfirmed", txt)
        self.assertIn("`d3d9.dll`", txt)
        self.assertNotIn("Engine | Unreal", txt)  # nothing invented

    def test_old_spanish_names_still_work(self):
        path = self.exe(imports=IMPORTS)
        md = os.path.join(self.tmp(), "analisis.md")
        c, out, _ = self.macky("analizar", path, "--salida", md)
        self.assertEqual(c, 0)
        self.assertTrue(os.path.isfile(md))
        c, out, _ = self.macky("--help")
        self.assertNotIn("analizar", out)

    def test_packer_is_a_hint(self):
        path = self.exe(imports=[("kernel32.dll", ["LoadLibraryA"])], section_names=("UPX0", ".rdata"), flags_text=0xE0000020)
        c, out, _ = self.macky("analyze", path)
        self.assertIn("UPX", out)
        self.assertIn("not confirmation", out)
        self.assertIn("writable and executable", out)

    def test_garbage_file(self):
        path = os.path.join(self.tmp(), "b.exe")
        open(path, "wb").write(b"MZ" + os.urandom(300))
        c, out, _ = self.macky("analyze", path)
        self.assertEqual(c, 2)
        c, out, _ = self.macky("analyze", os.path.join(self.tmp(), "missing.exe"))
        self.assertEqual(c, 2)

    def test_read_only(self):
        path = self.exe(imports=IMPORTS)
        os.chmod(path, stat.S_IRUSR)
        before = open(path, "rb").read()
        self.macky("analyze", path)
        self.macky("gaps", path)
        self.assertEqual(open(path, "rb").read(), before)


SOURCE_X86 = r'''
void X86HybridExecutor::RegisterBuiltinShims() {
    RegisterKernelShims();
    RegisterLater();
}
void X86HybridExecutor::RegisterKernelShims() {
    RegisterImportHandler("GetTickCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        cpu.regs[0] = exec.Ticks(); return true;
    });
    // RegisterImportHandler("Ghost", ...) inside a comment does not count
    RegisterImportHandler("CreateFileA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b)) return false;
        (void)a; (void)b; cpu.regs[0] = 0u; return true;
    });
    for (const char* n : {"One", "Two"}) {
        RegisterImportHandler(n, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool { return exec.Real(); });
    }
    RegisterImportHandler("Partial", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        std::fprintf(stderr, "Partial: case not implemented\n"); return false;
    });
    RegisterImportHandler("PartialEs", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        std::fprintf(stderr, "PartialEs: caso no implementado\n"); return false;
    });
}
void X86HybridExecutor::RegisterLater() {
    RegisterImportHandler("CreateFileA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        return exec.Open();
    });
    RegisterImportHandler("Direct3DCreate9", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        return exec.D3d();
    });
}
'''
SOURCE_X64 = r'''
void RegisterX64(X64HybridExecutor& ex) {
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    reg("GetTickCount", [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, e.Ticks()); return true; });
    reg("IsDebuggerPresent", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0); return true; });
    for (const char* n : {"d3d12.dll!D3D12CreateDevice", "d3d12.dll!#101"}) reg(n, create);
}
'''


class TestGaps(Base):
    def fake_root(self):
        r = self.tmp()
        for sub, name, txt in (("x86_recomp", "x86_shims.cpp", SOURCE_X86), ("x64_recomp", "x64_shims.cpp", SOURCE_X64)):
            os.makedirs(os.path.join(r, "src", sub), exist_ok=True)
            with open(os.path.join(r, "src", sub, name), "w") as f:
                f.write(txt)
        return r

    def test_extraction(self):
        res = shims.extract(self.fake_root())
        x = res["x86"]
        self.assertEqual(x["GetTickCount"]["status"], "implemented")
        self.assertEqual(x["CreateFileA"]["status"], "implemented")      # the later registration replaces the stub
        self.assertEqual(x["CreateFileA"].get("before"), "stub")
        self.assertEqual(x["One"]["status"], "implemented")
        self.assertIn("Two", x)
        self.assertEqual(x["Partial"]["status"], "partial")
        self.assertEqual(x["PartialEs"]["status"], "partial")   # src/ log text may still be Spanish
        self.assertNotIn("Ghost", x)
        self.assertEqual(res["x64"]["IsDebuggerPresent"]["status"], "stub")
        self.assertIn("d3d12.dll!D3D12CreateDevice", res["x64"])
        self.assertIn("d3d12.dll!#101", res["x64"])

    def test_stub_is_detected(self):
        self.assertEqual(shims.classify("uint32_t a=0; if (!exec.Pop32(cpu, a)) return false; cpu.regs[0] = 1u; return true;"), "stub")
        self.assertEqual(shims.classify("cpu.regs[0] = exec.Value(); return true;"), "implemented")

    def test_report(self):
        path = self.exe(imports=IMPORTS + [("user32.dll", ["Missing1"])], delay=[("dinput8.dll", ["DirectInput8Create"])])
        root = self.fake_root()
        c, out, _ = self.macky("gaps", path, "--root", root, "--json")
        import json
        d = json.loads(out)
        st = {(f["dll"], f["function"]): f["status"] for f in d["imports"]}
        self.assertEqual(st[("kernel32.dll", "GetTickCount")], "implemented")
        self.assertEqual(st[("kernel32.dll", "CreateFileA")], "implemented")
        self.assertEqual(st[("kernel32.dll", "Invented")], "missing")
        self.assertEqual(st[("user32.dll", "Missing1")], "missing")
        self.assertEqual(st[("steam_api.dll", "SteamAPI_Init")], "foreign")
        self.assertEqual(st[("dinput8.dll", "DirectInput8Create")], "missing")   # delay-load x86
        c, out, _ = self.macky("gaps", path, "--root", root)
        self.assertIn("COM", out)
        self.assertLessEqual(len(out.splitlines()), 30)
        # old Spanish subcommand and flag stay as hidden aliases
        c2, out2, _ = self.macky("brechas", path, "--raiz", root)
        self.assertEqual((c2, out2), (c, out))

    def test_against_real_repo(self):
        # The real extraction must see what we know exists and nothing of an invented function.
        res = shims.extract()
        for n in ("CreateFileA", "GetTickCount", "Direct3DCreate9", "LoadLibraryA", "CreateEventW", "OpenMutexA", "DirectInput8Create"):
            self.assertIn(n, res["x86"], n)
        self.assertNotIn("FunctionThatDoesNotExist", res["x86"])
        self.assertIn("d3d12.dll!D3D12CreateDevice", res["x64"])
        self.assertIn("iswalpha", res["x64"])
        self.assertEqual(res["x86"]["RemoveDirectoryA"]["status"], "implemented")  # RegisterFileMutationShims replaces the stub


class TestLog(Base):
    def test_groups_and_prioritizes(self):
        path = os.path.join(self.tmp(), "a.log")
        with open(path, "w") as f:
            for i in range(500):
                f.write("[12:00:%02d] LoadLibrary 'd3d9d.dll' not found at 0x%08x\n" % (i % 60, 0x1000 + i))
            f.write("info: startup ok\n")
            f.write("FATAL: access violation at 0xdeadbeef\n")
            f.write("\n")
        c, out, _ = self.macky("log", path, "--symptoms", os.path.join(self.tmp(), "no.md"))
        self.assertEqual(c, 0)
        self.assertIn("x500", out)
        self.assertIn("FATAL", out)
        self.assertLess(out.index("FATAL"), out.index("x500") + 400)

    def test_symptoms(self):
        d = self.tmp()
        md = os.path.join(d, "sintomas.md")
        for header in ("| Symptom | Cause | Fix | Found in |", "| Síntoma | Causa | Arreglo | Encontrado en |"):
            with open(md, "w", encoding="utf-8") as f:
                f.write("# i\n\n" + header + "\n|---|---|---|---|\n"
                        "| The log shows `non2d_tex=N` every frame | cubemap | sample the cube | macky-core |\n"
                        "| Something else entirely different here | x | y | z |\n")
            path = os.path.join(d, "a.log")
            with open(path, "w") as f:
                f.write("ok\n[x86 D3D9 fallbacks] non2d_tex=3 frame 9\n")
            c, out, _ = self.macky("log", path, "--symptoms", md)
            self.assertIn("sintomas.md:5", out)
            self.assertIn("log line 2", out)
            self.assertNotIn("sintomas.md:6", out)
            self.assertNotIn("sintomas.md:3", out)  # the header is not a row

    def test_large_log_streaming(self):
        path = os.path.join(self.tmp(), "g.log")
        with open(path, "w") as f:
            for i in range(200000):
                f.write("tick %d ms handle=0x%x\n" % (i, i * 7))
        c, out, _ = self.macky("log", path)
        self.assertEqual(c, 0)
        self.assertIn("200000 lines, 1 distinct patterns", out)

    def test_invalid_bytes(self):
        path = os.path.join(self.tmp(), "b.log")
        open(path, "wb").write(b"error \xff\xfe\x00 odd\n" * 3)
        c, out, _ = self.macky("log", path)
        self.assertEqual(c, 0)
        self.assertIn("x3", out)


CTEST_FAIL = """Test project /x/build
    Start 1: test_a
1/3 Test #1: test_a ............................   Passed    0.01 sec
    Start 2: test_b
2/3 Test #2: test_b ............................***Failed    0.02 sec
expected 3 got 4
irrelevant line
    Start 3: test_c
3/3 Test #3: test_c ............................   Passed    0.01 sec

67% tests passed, 1 tests failed out of 3

The following tests FAILED:
\t  2 - test_b (Failed)
"""


class TestTestCmd(Base):
    def test_parse(self):
        summary, failures = test_cmd.parse_ctest(CTEST_FAIL)
        self.assertEqual(summary, (2, 1, 3))
        self.assertEqual([f["name"] for f in failures], ["test_b"])
        self.assertIn("expected 3 got 4", test_cmd.last_lines(failures[0]["output"], 3)[0])

    def test_summary_without_failures(self):
        for t in ("100% tests passed, 0 tests failed out of 38", "100% tests passed out of 38"):
            self.assertEqual(test_cmd.parse_ctest(t)[0], (38, 0, 38))

    def fakes(self, output, code):
        d = self.tmp()
        for n, body in (("cmake", "#!/bin/sh\nexit 0\n"),
                        ("ctest", "#!/bin/sh\necho \"$MTL_DEBUG_LAYER|$MACKY_GPU_LEGACY\" >> %s/modes\ncat <<'EOF'\n%s\nEOF\nexit %d\n" % (d, output, code))):
            p = os.path.join(d, n)
            open(p, "w").write(body)
            os.chmod(p, 0o755)
        return d

    def test_exit_code_and_modes(self):
        d = self.fakes(CTEST_FAIL, 8)
        env = dict(os.environ, PATH=d + os.pathsep + os.environ["PATH"], MACKY_BENCH_LOCK=os.path.join(d, "lock"))
        env.update(MTL_DEBUG_LAYER="1", MACKY_GPU_LEGACY="1")  # must not leak into the other modes
        c, out, _ = self.macky("test", env=env)
        self.assertEqual(c, 1)
        self.assertIn("FAILED test_b", out)
        self.assertEqual(out.count("[normal]") + out.count("[mtl]") + out.count("[legacy]"), 3)
        self.assertEqual(open(os.path.join(d, "modes")).read().split(), ["|", "1|", "|1"])
        self.assertNotIn("test_a", out)

    def test_green(self):
        ok = "1/1 Test #1: t ......   Passed    0.01 sec\n\n100% tests passed, 0 tests failed out of 1\n"
        d = self.fakes(ok, 0)
        env = dict(os.environ, PATH=d + os.pathsep + os.environ["PATH"], MACKY_BENCH_LOCK=os.path.join(d, "lock"))
        c, out, _ = self.macky("test", "--mode", "normal", "-R", "t", env=env)
        self.assertEqual(c, 0)
        self.assertIn("all green", out)
        self.assertFalse(os.path.exists(os.path.join(d, "lock")))  # always releases it

    def test_old_alias_and_mode_value(self):
        ok = "1/1 Test #1: t ......   Passed    0.01 sec\n\n100% tests passed, 0 tests failed out of 1\n"
        d = self.fakes(ok, 0)
        env = dict(os.environ, PATH=d + os.pathsep + os.environ["PATH"], MACKY_BENCH_LOCK=os.path.join(d, "lock"))
        c, out, err = self.macky("probar", "--modo", "todos", "--sin-build", env=env)
        self.assertEqual(c, 0, out + err)
        self.assertEqual(out.count("[normal]") + out.count("[mtl]") + out.count("[legacy]"), 3)
        self.assertNotIn("build OK", out)

    def test_someone_elses_lock(self):
        d = self.fakes(CTEST_FAIL, 8)
        lock = os.path.join(d, "lock")
        os.mkdir(lock)
        env = dict(os.environ, PATH=d + os.pathsep + os.environ["PATH"], MACKY_BENCH_LOCK=lock)
        c, out, _ = self.macky("test", "--wait", "0", env=env)
        self.assertEqual(c, 3)
        self.assertTrue(os.path.isdir(lock))  # does not remove another session's lock
        self.assertFalse(os.path.exists(os.path.join(d, "modes")))  # nothing ran


class TestRun(Base):
    def game(self, body, app=False):
        d = self.tmp()
        if app:
            mac = os.path.join(d, "Game.app", "Contents", "MacOS")
            os.makedirs(mac)
            import plistlib
            with open(os.path.join(d, "Game.app", "Contents", "Info.plist"), "wb") as f:
                plistlib.dump({"CFBundleExecutable": "Game"}, f)
            path = os.path.join(mac, "Game")
        else:
            path = os.path.join(d, "game.sh")
        with open(path, "w") as f:
            f.write("#!/bin/sh\n" + body + "\n")
        os.chmod(path, 0o755)
        return (os.path.join(d, "Game.app") if app else path), d

    def run_game(self, target, d, *a, cmd="run"):
        env = dict(os.environ, MACKY_BENCH_LOCK=os.path.join(d, "lock"))
        return self.macky(cmd, target, "--log", os.path.join(d, "j.log"), *a, env=env)

    def test_until_closes_and_releases_lock(self):
        j, d = self.game('echo "starting $MY_VAR"; echo "[d3d9] error: lost texture"; echo "menu ready"; sleep 30')
        t = time.monotonic()
        c, out, _ = self.run_game(j, d, "--until", "menu ready", "--env", "MY_VAR=hello")
        self.assertEqual(c, 0, out)
        self.assertLess(time.monotonic() - t, 15)
        self.assertIn("OK: the log showed --until", out)
        self.assertIn("lost texture", out)  # the summary carries the errors
        self.assertIn("starting hello", open(os.path.join(d, "j.log")).read())
        self.assertFalse(os.path.exists(os.path.join(d, "lock")))

    def test_old_alias_and_flags(self):
        j, d = self.game('echo "menu ready"; sleep 30')
        c, out, err = self.run_game(j, d, "--hasta", "menu ready", "--espera", "5", cmd="correr")
        self.assertEqual(c, 0, out + err)
        self.assertIn("OK: the log showed --until", out)

    def test_crash_by_signal(self):
        j, d = self.game('echo before; kill -SEGV $$')
        c, out, _ = self.run_game(j, d)
        self.assertEqual(c, 1)
        self.assertIn("CRASHED with SIGSEGV", out)

    def test_hang_and_cap(self):
        j, d = self.game('echo one; sleep 30')
        c, out, _ = self.run_game(j, d, "--idle", "1", "--max", "20")
        self.assertEqual(c, 1)
        self.assertIn("HUNG", out)
        c, out, _ = self.run_game(j, d, "--max", "1")
        self.assertEqual(c, 0)  # without --until, reaching the cap is not a failure
        self.assertIn("CAP of 1s", out)

    def test_fail_and_app(self):
        j, d = self.game('echo "Assertion failed: x"; sleep 30', app=True)
        c, out, _ = self.run_game(j, d, "--fail", "Assertion failed", "--json")
        self.assertEqual(c, 1)
        data = json.loads(out)
        self.assertEqual(data["reason"], "fail")
        self.assertTrue(data["executable"].endswith("Contents/MacOS/Game"))

    def test_normal_exit_without_until_is_failure(self):
        j, d = self.game('echo end; exit 0')
        c, out, _ = self.run_game(j, d, "--until", "never")
        self.assertEqual(c, 1)
        self.assertIn("without seeing --until", out)

    def test_script_steps_both_languages(self):
        from macky_cli import run as run_cmd
        d = self.tmp()
        for lines, stuck in ((["MACKY_GUION inicio 2 pasos", "MACKY_GUION paso 1 va esperar 1 cuadros",
                                "MACKY_GUION paso 1 ok", "MACKY_GUION paso 2 va captura x.png"], "paso 2 va"),
                             (["MACKY_GUION start 2 steps", "MACKY_GUION step 1 running wait 1 frames",
                               "MACKY_GUION step 1 ok", "MACKY_GUION step 2 running capture x.png"], "step 2 running")):
            path = os.path.join(d, "g.log")
            open(path, "w").write("\n".join(lines) + "\n")
            steps = run_cmd.script_steps(path)
            self.assertEqual(len(steps), 3, steps)
            self.assertIn(stuck, steps[-1])
            self.assertIn("stopped here", steps[-1])
            open(path, "a").write(lines[0].split()[0] + (" fin ok" if "paso" in stuck else " end ok") + "\n")
            self.assertFalse(any("stopped here" in s for s in run_cmd.script_steps(path)))

    def test_someone_elses_lock(self):
        j, d = self.game('echo x')
        os.mkdir(os.path.join(d, "lock"))
        c, out, _ = self.run_game(j, d, "--wait", "0")
        self.assertEqual(c, 3)
        self.assertFalse(os.path.exists(os.path.join(d, "j.log")))


class TestMeasure(Base):
    def measure(self, d, *a, cmd="measure"):
        r = subprocess.run([sys.executable, MACKY, cmd, *a], capture_output=True, text=True,
                           env=dict(os.environ, MACKY_BENCH_LOCK=os.path.join(d, "lock")))
        self.assertFalse(os.path.exists(os.path.join(d, "lock")))  # always releases the lock
        return r

    def bench(self, d, body):
        path = os.path.join(d, "bench.sh")
        with open(path, "w") as f:
            f.write("#!/bin/sh\n" + body)
        os.chmod(path, 0o755)
        return path

    def test_change_and_noise(self):
        d = self.tmp()
        b = self.bench(d, 'echo "BENCH us=$V rss=5"; echo "other us=999"\n')
        r = self.measure(d, "a=V=10 " + b, "b=V=13 " + b, "c=V=10.1 " + b, "--runs", "5", "--lines", "^BENCH", "--json")
        self.assertEqual(r.returncode, 0, r.stdout)
        rows = {(f["field"], f["variant"]): f for f in json.loads(r.stdout)["rows"]}
        self.assertEqual(rows[("us", "a")]["median"], 10)  # ignores the line that is not BENCH
        self.assertEqual(rows[("us", "b")]["verdict"], "CHANGE")
        self.assertEqual(rows[("us", "c")]["verdict"], "noise")
        self.assertIn(("wall_s", "a"), rows)

    def test_different_output_and_failure(self):
        d = self.tmp()
        b = self.bench(d, 'echo "res=$R t=1"; exit ${X:-0}\n')
        r = self.measure(d, "a=R=1 " + b, "b=R=2 " + b, "--runs", "2", "--same", "^res=.*")
        self.assertEqual(r.returncode, 1)
        self.assertIn("OUTPUT DIFFERS", r.stdout)
        self.assertIn("fewer than 5", r.stdout)
        r = self.measure(d, "a=X=3 " + b, "--runs", "1")
        self.assertEqual(r.returncode, 1)
        self.assertIn("1 run(s) FAILED", r.stdout)
        self.assertEqual(self.measure(d, "no-equals").returncode, 64)

    def test_old_alias_and_flags(self):
        d = self.tmp()
        b = self.bench(d, 'echo "us=1"\n')
        r = self.measure(d, "a=" + b, "--veces", "1", "--sin-candado", cmd="medir")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("1 runs", r.stdout)


class TestHookSuggest(Base):
    HOOK = os.path.join(os.path.dirname(MACKY), "hooks", "suggest_macky.py")
    OLD_HOOK = os.path.join(os.path.dirname(MACKY), "hooks", "sugerir_macky.py")

    def hook(self, command, cwd, session, tmp, hook=None):
        data = json.dumps({"tool_name": "Bash", "session_id": session, "cwd": cwd, "tool_input": {"command": command}})
        r = subprocess.run([sys.executable, hook or self.HOOK], input=data, capture_output=True, text=True,
                           env=dict(os.environ, MACKY_GAMES_ROOT="/games", TMPDIR=tmp))
        self.assertEqual(r.returncode, 0)  # never blocks
        return json.loads(r.stdout)["hookSpecificOutput"]["additionalContext"] if r.stdout else ""

    def test_suggests_once_and_no_false_hits(self):
        tmp = self.tmp()
        self.assertIn("macky test", self.hook("cmake --build b && ctest --test-dir b", "/games/sims2-mac", "s1", tmp))
        self.assertEqual(self.hook("ctest -R x", "/games/sims2-mac", "s1", tmp), "")  # once per session
        c = self.hook("pgrep -fl Game; tail -5 /tmp/j.log", "/games/x", "s2", tmp)
        self.assertIn("macky run", c)
        self.assertIn("--until", c)
        self.assertIn("macky log", c)
        self.assertIn("macky function", self.hook("objdump -d --start-address=0x401000 a.exe", "/games/x", "s3", tmp))
        for cmd, cwd in (("grep -n ctest CMakeLists.txt", "/games/x"), ("ctest", "/other/project"),
                         ("/games/macky-core/tools/macky log /tmp/j.log", "/games/x"), ("git status", "/games/x")):
            self.assertEqual(self.hook(cmd, cwd, "s4", tmp), "", cmd)

    def test_old_path_stub(self):
        # ~/.claude/settings.json still points at the old name: the stub must behave exactly like the new hook.
        tmp = self.tmp()
        self.assertIn("macky test", self.hook("ctest", "/games/x", "s5", tmp, hook=self.OLD_HOOK))


class TestHookContext(Base):
    HOOK = os.path.join(os.path.dirname(MACKY), "hooks", "context_warning.py")

    def transcript(self, d, ctx):
        path = os.path.join(d, "t.jsonl")
        with open(path, "a") as f:
            f.write(json.dumps({"type": "assistant", "message": {"usage": {"input_tokens": 2, "cache_read_input_tokens": ctx - 2}}}) + "\n")
            f.write(json.dumps({"type": "assistant", "isSidechain": True, "message": {"usage": {"input_tokens": 1}}}) + "\n")
            f.write(json.dumps({"type": "user", "message": {"content": "x"}}) + "\n")
        return path

    def hook(self, path, cwd, session, tmp):
        data = json.dumps({"tool_name": "Bash", "session_id": session, "cwd": cwd, "transcript_path": path})
        r = subprocess.run([sys.executable, self.HOOK], input=data, capture_output=True, text=True,
                           env=dict(os.environ, MACKY_GAMES_ROOT="/games", TMPDIR=tmp))
        self.assertEqual(r.returncode, 0)  # never blocks
        return json.loads(r.stdout) if r.stdout else {}

    def test_warns_once_per_threshold(self):
        tmp = self.tmp()
        path = self.transcript(tmp, 150000)
        self.assertEqual(self.hook(path, "/games/x", "s1", tmp), {})          # below the threshold
        self.transcript(tmp, 210000)
        o = self.hook(path, "/games/x", "s1", tmp)
        self.assertIn("~210k", o["systemMessage"])
        self.assertIn("new session", o["hookSpecificOutput"]["additionalContext"])
        self.assertEqual(self.hook(path, "/games/x", "s1", tmp), {})          # same threshold: once
        self.transcript(tmp, 260000)
        self.assertEqual(self.hook(path, "/games/x", "s1", tmp), {})          # still on the 200k step
        self.transcript(tmp, 305000)
        self.assertIn("~305k", self.hook(path, "/games/x", "s1", tmp)["systemMessage"])
        self.assertIn("~305k", self.hook(path, "/games/x", "s2", tmp)["systemMessage"])  # another session
        self.assertEqual(self.hook(path, "/other", "s3", tmp), {})             # outside MackyGames
        self.assertEqual(self.hook(os.path.join(tmp, "no"), "/games/x", "s4", tmp), {})


class TestHooksAntigravity(Base):
    """The same hooks called by Antigravity: camelCase, PreInvocation and injectSteps."""
    HOOKS = os.path.join(os.path.dirname(MACKY), "hooks")

    def step(self, path, ctx, commands):
        with open(path, "a") as f:
            f.write(json.dumps({"type": "USER_INPUT", "content": "x"}) + "\n")
            f.write(json.dumps({"type": "PLANNER_RESPONSE", "input_tokens": 100, "cache_read_tokens": ctx - 100,
                                "tool_calls": [{"name": "run_command", "args": {"CommandLine": json.dumps(c)}} for c in commands]
                                + [{"name": "read_file", "args": {"Path": "\"/x\""}}]}) + "\n")
            f.write(json.dumps({"type": "GENERIC", "content": "OK"}) + "\n")

    def hook(self, name, path, tmp, event="PreInvocation", cwd="/games/x", conv="c1"):
        data = json.dumps({"conversationId": conv, "transcriptPath": path, "hookEventName": event, "cwd": cwd,
                           "workspacePaths": [cwd], "invocationNum": 1})
        r = subprocess.run([sys.executable, os.path.join(self.HOOKS, name)], input=data, capture_output=True,
                           text=True, env=dict(os.environ, MACKY_GAMES_ROOT="/games", TMPDIR=tmp))
        self.assertEqual(r.returncode, 0)
        return json.loads(r.stdout)  # always valid JSON: Antigravity reads the output strictly

    def text(self, o):
        return o["injectSteps"][0]["systemMessage"]["systemMessage"] if o else ""

    def test_context(self):
        tmp = self.tmp()
        path = os.path.join(tmp, "transcript.jsonl")
        self.step(path, 120000, [])
        self.assertEqual(self.hook("context_warning.py", path, tmp), {})
        self.step(path, 230000, [])
        o = self.hook("context_warning.py", path, tmp)
        self.assertIn("~230k", self.text(o))
        self.assertIn("new session", o["injectSteps"][0]["systemMessage"]["metadata"]["user_markdown"])
        self.assertEqual(set(o), {"injectSteps"})  # no keys Antigravity would reject
        self.assertEqual(self.hook("context_warning.py", path, tmp), {})              # once per step
        self.assertEqual(self.hook("context_warning.py", path, tmp, event="PostToolUse", conv="c2"), {})

    def test_suggest(self):
        tmp = self.tmp()
        path = os.path.join(tmp, "transcript.jsonl")
        self.step(path, 1000, ["cd /games/x && ctest --test-dir build", "tail -40 /tmp/game.log"])
        t = self.text(self.hook("suggest_macky.py", path, tmp))
        self.assertIn("macky test", t)
        self.assertIn("macky log", t)
        self.assertEqual(self.hook("suggest_macky.py", path, tmp), {})               # once per conversation
        self.step(path, 1000, ["ls"])
        self.assertEqual(self.hook("suggest_macky.py", path, tmp, conv="c3"), {})
        self.step(path, 1000, ["pgrep -fl Game"])
        self.assertEqual(self.hook("suggest_macky.py", path, tmp, cwd="/other", conv="c4"), {})

    def test_kb_pending(self):
        tmp = self.tmp()
        dest = os.path.join(tmp, "kb.md")
        data = json.dumps({"session_id": "s", "cwd": "/games/x", "hook_event_name": "SubagentStop",
                           "last_assistant_message": "done\nKB-PENDIENTE:\n- rule one\n- rule two\n"})
        for name in ("kb_pending.py", "kb_pendientes.py"):  # the old name is the settings.json transition stub
            r = subprocess.run([sys.executable, os.path.join(self.HOOKS, name)], input=data, capture_output=True,
                               text=True, env=dict(os.environ, MACKY_GAMES_ROOT="/games", MACKY_KB_PENDIENTES=dest))
            self.assertEqual((r.returncode, r.stdout), (0, ""))
        with open(dest) as f:
            text = f.read()
        self.assertEqual(text.count("- rule one"), 1)  # the same block is noted once


class TestNew(Base):
    def test_creates_and_refuses(self):
        d = self.tmp()
        c, out, _ = self.macky("new", "Sample-Game", "--dest", d)
        self.assertEqual(c, 0, out)
        r = os.path.join(d, "sample-game-mac")
        for f in ("PLAN.md", ".gitignore", "README.md", "LICENSE", "AGENTS.md", "CLAUDE.md", "docs/analisis.md", "guiones/README.md", "guiones/arranque.txt"):
            self.assertTrue(os.path.isfile(os.path.join(r, f)), f)
        self.assertIn("../AGENTS.md", open(os.path.join(r, "AGENTS.md")).read())
        self.assertEqual(open(os.path.join(r, "CLAUDE.md")).read().strip(), "@AGENTS.md")
        self.assertFalse(os.path.exists(os.path.join(r, ".git")))
        self.assertTrue(open(os.path.join(r, "docs", "analisis.md")).read().startswith("#"))
        script = open(os.path.join(r, "guiones", "arranque.txt")).read()
        self.assertIn("captura sample_game_arranque.png", script)
        self.assertTrue(script.rstrip().endswith("salir"))
        plan = open(os.path.join(r, "PLAN.md")).read()
        self.assertIn("docs/guion.md", plan)
        self.assertIn("macky analyze", plan)
        self.assertIn("macky gaps", plan)
        self.assertIn("macky run", open(os.path.join(r, "guiones", "README.md")).read())
        self.assertFalse(os.path.exists(os.path.join(r, "KANBAN.md")))
        readme = open(os.path.join(r, "README.md"), encoding="utf-8").read()
        self.assertTrue(readme.startswith("# sample-game for Mac"))
        self.assertIn("## License", readme)
        self.assertIn("[MIT license](LICENSE)", readme)
        self.assertNotIn("{", readme)
        lic = open(os.path.join(r, "LICENSE"), encoding="utf-8").read()
        self.assertTrue(lic.startswith("MIT License"))
        self.assertIn("Copyright (c) %d Lovozeto - Esteban Loboguerrero" % datetime.date.today().year, lic)
        gi = open(os.path.join(r, ".gitignore"), encoding="utf-8").read().split()
        for rule in ("*.exe", "build/", ".DS_Store", ".claude/worktrees/"):
            self.assertIn(rule, gi)
        mark = os.path.join(r, "PLAN.md")
        open(mark, "a").write("mine\n")
        c, out, _ = self.macky("nuevo", "sample-game-mac", "--destino", d)  # old alias and flag
        self.assertEqual(c, 1)
        self.assertIn("mine", open(mark).read())

    def test_bad_name(self):
        d = self.tmp()
        for n in ("../x", "a b", "", "a/b"):
            c, _, _ = self.macky("new", n, "--dest", d)
            self.assertEqual(c, 2, n)
        self.assertEqual(os.listdir(d), [])


class TestTokens(Base):
    def transcript(self, root, repo, rows):
        d = os.path.join(root, "-Users-x-MackyGames-" + repo)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "s.jsonl"), "w") as f:
            for i, (ts, usage, tools) in enumerate(rows):
                content = [{"type": "tool_use", "id": "t%d_%d" % (i, k), "name": n, "input": inp}
                           for k, (n, inp) in enumerate(tools)]
                f.write(json.dumps({"type": "assistant", "timestamp": ts, "sessionId": "s1",
                                    "message": {"id": "m%d" % i, "usage": usage, "content": content}}) + "\n")
                f.write("not json\n")

    def test_before_and_after(self):
        root = self.tmp()
        u = {"input_tokens": 10, "cache_read_input_tokens": 990, "output_tokens": 5}
        self.transcript(root, "game-mac", [
            ("2026-01-01T10:00:00Z", u, [("Bash", {"command": "cd /x && pgrep -fl Game"}),
                                          ("Bash", {"command": "tail -50 /tmp/game.log"})]),
            ("2026-01-01T11:00:00Z", u, [("Bash", {"command": "ctest --test-dir build"}),
                                          ("SendMessage", {"to": "a", "message": "b"})]),
            ("2026-01-02T10:00:00Z", u, [("Bash", {"command": "tools/macky correr x.app --hasta fin"}),
                                          ("Bash", {"command": "../macky-core/tools/macky test"})]),
        ])
        c, out, _ = self.macky("tokens", "--root", root, "--project", "game-mac", "--cutoff", "2026-01-02T00:00Z", "--json")
        self.assertEqual(c, 0, out)
        p = json.loads(out)["projects"]["game-mac"]
        self.assertEqual(p["before"]["responses"], 2)
        self.assertEqual(p["before"]["context_average"], 1000)
        self.assertEqual(p["before"]["counts"], {"watch": 1, "read_log": 1, "tests": 1, "messages": 1})
        # old Spanish names count as the English ones; macky test does not count as tests
        self.assertEqual(p["after"]["counts"], {"macky:run": 1, "macky:test": 1})
        self.assertEqual(p["after"]["per_100"]["macky"], 200.0)

    def test_no_transcripts_and_bad_date(self):
        root = self.tmp()
        c, out, _ = self.macky("tokens", "--root", root, "--project", "none-mac", "--cutoff", "2026-01-01")
        self.assertEqual(c, 0, out)
        self.assertIn("no transcripts", out)
        c, out, _ = self.macky("tokens", "--raiz", root, "--corte", "yesterday")
        self.assertEqual(c, 64)


def tsv_sweep(rows, kind="d3d9", tool="8-aaaa", header="# macky-barrido 1"):
    """Synthetic sweep: rows = [(hash, name, status, reason, out_hash)]."""
    t = "%s\n# kind %s\n# tool %s\n# os 26A\n%s\n" % (header, kind, tool, "\t".join(sweep.COLUMNS))
    for h, n, st, mo, o in rows:
        t += "\t".join([h, n, "vs", "vs_1_1", st, mo or "-", o or "-", "1.50"]) + "\n"
    return t


def words(*t):
    return b"".join(struct.pack("<I", x) for x in t)


class TestSweep(Base):
    def write(self, name, text):
        path = os.path.join(self.tmp(), name)
        with open(path, "w") as f:
            f.write(text)
        return path

    def test_compare_classifies_and_fails_on_regressions(self):
        before = self.write("a.tsv", tsv_sweep([
            ("h1", "one", "ok", "", "m1"), ("h2", "two", "ok", "", "m2"), ("h3", "three", "failed", "op 7", ""),
            ("h4", "four", "ok", "", "m4"), ("h5", "five", "failed", "op 8", ""), ("h6", "six", "ok", "", "m6")]))
        after = self.write("b.tsv", tsv_sweep([
            ("h1", "one", "ok", "", "m1"), ("h2", "two", "failed", "op 9", ""), ("h3", "three", "ok", "", "m3"),
            ("h4", "four", "ok", "", "m4bis"), ("h5", "five", "failed", "op 11", ""), ("h7", "seven", "failed", "x", "")],
            header="# macky-sweep 1"))
        c, out, _ = self.macky("sweep", "compare", before, after)
        self.assertEqual(c, 1, out)
        self.assertIn("regressions 1, fixed 1, new failures 1, MSL changed 1, same 1", out)
        self.assertIn("REGRESSIONS", out)
        self.assertIn("two  op 9", out)
        self.assertIn("Failure reason changed", out)
        self.assertIn("Only in BEFORE (1)", out)
        c, out, _ = self.macky("sweep", "compare", before, after, "--json")
        data = json.loads(out)
        self.assertEqual(data["counts"]["regressions"], 1)
        # old subcommand names still work
        self.assertEqual(self.macky("barrido", "comparar", before, after)[0], 1)

    def test_compare_without_regressions_exits_0(self):
        a = self.write("a.tsv", tsv_sweep([("h1", "one", "failed", "op 7", ""), ("h2", "two", "ok", "", "m")]))
        b = self.write("b.tsv", tsv_sweep([("h1", "one", "ok", "", "m1"), ("h2", "two", "ok", "", "m")]))
        c, out, _ = self.macky("sweep", "compare", a, b)
        self.assertEqual(c, 0, out)
        self.assertIn("fixed 1", out)

    def test_compare_different_kinds_or_foreign_file(self):
        a = self.write("a.tsv", tsv_sweep([("h1", "one", "ok", "", "m")]))
        b = self.write("b.tsv", tsv_sweep([("h1", "one", "ok", "", "m")], kind="dxil"))
        self.assertEqual(self.macky("sweep", "compare", a, b)[0], 2)
        x = self.write("x.tsv", "hello\n")
        self.assertEqual(self.macky("sweep", "compare", a, x)[0], 2)

    def test_summary_groups_reasons(self):
        a = self.write("a.tsv", tsv_sweep([("h1", "one", "ok", "", "m"), ("h2", "two", "failed", "opcode 7 @12", ""),
                                           ("h3", "three", "failed", "opcode 9 @40", "")]))
        c, out, _ = self.macky("sweep", "summary", a)
        self.assertEqual(c, 0)
        self.assertIn("3 shaders", out)
        self.assertRegex(out, r"2 failed\s+opcode <n> @<n>")
        self.assertEqual(self.macky("barrido", "resumen", a)[0], 0)

    def test_reasons_without_numbers(self):
        self.assertEqual(sweep.normalize_reason("op 0x1F at 123"), "op <hex> at <n>")

    def test_dest_inside_repo_is_refused(self):
        folder = self.tmp()
        c, _, err = self.macky("sweep", "run", "d3d9", folder, "--dest", os.path.join(ROOT, "sweeps_test"))
        self.assertEqual(c, 2)
        self.assertIn("outside the repo", err)
        self.assertFalse(os.path.exists(os.path.join(ROOT, "sweeps_test")))
        c, _, err = self.macky("barrido", "correr", "d3d9", folder, "--destino", os.path.join(ROOT, "sweeps_test"))
        self.assertEqual(c, 2)
        self.assertIn("outside the repo", err)

    def test_run_and_compare_end_to_end(self):
        if not sweep.find_formats():
            self.skipTest("macky_formats is not built")
        shaders, dest = self.tmp(), self.tmp()
        ok = words(0xFFFE0101, 1, 0xC00F0000, 0x90E40000, 0xFFFF)
        bad = words(0xFFFE0101, 0x7F, 0xC00F0000, 0x90E40000, 0xFFFF)  # opcode the translator rejects
        data = {"a.bin": ok, "b.bin": words(0xFFFF0300, 0xFFFF), "c.bin": bad, "e.bin": b"not a shader"}
        for n, d in data.items():
            with open(os.path.join(shaders, n), "wb") as f:
                f.write(d)
        c, out, err = self.macky("sweep", "run", "d3d9", shaders, "--dest", dest, "--label", "one")
        self.assertEqual(c, 0, out + err)
        self.assertIn("4 shaders", out)
        meta, rows = sweep.read_sweep(os.path.join(dest, "one.tsv"))
        self.assertEqual(meta["kind"], "d3d9")
        statuses = {f["name"]: f["status"] for f in rows}
        self.assertEqual(statuses, {"a.bin": "ok", "b.bin": "ok", "c.bin": "failed", "e.bin": "failed"})
        self.assertTrue(all(len(f["hash"]) == 64 for f in rows))
        self.assertTrue(all(len(f["out_hash"]) == 64 for f in rows if f["status"] == "ok"))
        # Same content, same translator: nothing changed.
        self.assertEqual(self.macky("sweep", "run", "d3d9", shaders, "--dest", dest, "--label", "two")[0], 0)
        c, out, _ = self.macky("sweep", "compare", "one", "two", "--dest", dest)
        self.assertEqual(c, 0, out)
        self.assertIn("regressions 0, fixed 0, new failures 0, MSL changed 0, same 4", out)
        # A third simulated sweep: a.bin no longer translates (regression) and b.bin changes output.
        with open(os.path.join(dest, "one.tsv")) as f:
            text = f.read()
        lines = []
        for l in text.split("\n"):
            cel = l.split("\t")
            if len(cel) == 8 and cel[1] == "a.bin":
                cel[4], cel[5], cel[6] = "failed", "broke", "-"
            if len(cel) == 8 and cel[1] == "b.bin":
                cel[6] = "0" * 64
            lines.append("\t".join(cel))
        with open(os.path.join(dest, "three.tsv"), "w") as f:
            f.write("\n".join(lines))
        c, out, _ = self.macky("sweep", "compare", "one", "three", "--dest", dest)
        self.assertEqual(c, 1, out)
        self.assertIn("a.bin  broke", out)
        self.assertIn("MSL changed 1", out)

    def test_dxil_without_dxbc_fails_per_file_not_per_sweep(self):
        if not sweep.find_formats():
            self.skipTest("macky_formats is not built")
        shaders, dest = self.tmp(), self.tmp()
        with open(os.path.join(shaders, "x.dxil"), "wb") as f:
            f.write(b"neither DXBC nor hlslc")
        c, out, err = self.macky("sweep", "run", "dxil", shaders, "--dest", dest, "--label", "d")
        self.assertEqual(c, 0, out + err)
        _, rows = sweep.read_sweep(os.path.join(dest, "d.tsv"))
        self.assertEqual(rows[0]["status"], "failed")


class TestLauncher(Base):
    OLD = ("probar", "correr", "medir", "nuevo", "analizar", "funcion", "barrido", "brechas")

    def test_discovers_subcommands(self):
        c, out, _ = self.macky("--help")
        for s in ("analyze", "sweep", "gaps", "log", "test", "new", "run", "measure", "function", "tokens", "repos"):
            self.assertIn(s, out)

    def test_old_names_are_hidden_aliases(self):
        c, out, _ = self.macky("--help")
        for s in self.OLD:
            self.assertNotIn(s, out)
        c, out, err = self.macky("test", "--help")
        self.assertEqual(c, 0, err)
        self.assertIn("--no-build", out)
        c, out2, err = self.macky("probar", "--help")
        self.assertEqual(c, 0, err)
        self.assertEqual(out2.replace("probar", "test"), out)
        self.assertNotIn("--sin-build", out)

    def test_old_flags_are_rewritten(self):
        sys.path.insert(0, os.path.join(ROOT, "tools"))
        import importlib.machinery
        import importlib.util
        loader = importlib.machinery.SourceFileLoader("macky_launcher", MACKY)
        launcher = importlib.util.module_from_spec(importlib.util.spec_from_loader("macky_launcher", loader))
        loader.exec_module(launcher)
        mods, _ = launcher.discover()
        self.assertEqual(launcher.rewrite_aliases(["log", "x.log", "--completo", "--salida=o.txt"], mods),
                         ["log", "x.log", "--full", "--output=o.txt"])
        self.assertEqual(launcher.rewrite_aliases(["correr", "a.app", "--hasta", "x", "--", "--hasta"], mods),
                         ["run", "a.app", "--until", "x", "--", "--hasta"])
        self.assertEqual(launcher.rewrite_aliases(["barrido", "resumen", "uno", "--juego", "g"], mods),
                         ["sweep", "summary", "uno", "--game", "g"])
        path = os.path.join(self.tmp(), "a.log")
        open(path, "w").write("error one\n" * 40 + "\n".join("line %d %s" % (i, "x" * i) for i in range(40)))
        c, out, _ = self.macky("log", path, "--completo")
        self.assertEqual(c, 0)
        self.assertNotIn("more lines (--full", out)

    def test_broken_subcommand_does_not_take_the_others_down(self):
        path = os.path.join(ROOT, "tools", "macky_cli", "zz_broken_test.py")
        try:
            open(path, "w").write("raise RuntimeError('on purpose')\nHELP='x'\n")
            c, out, _ = self.macky("--help")
            self.assertIn("analyze", out)
            self.assertIn("(broken)", out)
        finally:
            os.remove(path)


if __name__ == "__main__":
    unittest.main()
