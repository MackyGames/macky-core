"""tools/ghidra and macky function, with synthetic data and a fake Ghidra (needs neither Ghidra nor Java).

    python3 -I tests/test_ghidra_tools.py
"""
import argparse
import contextlib
import importlib.util
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
TOOLS = os.path.join(ROOT, "tools", "ghidra")


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


function = load("function", os.path.join(ROOT, "tools", "macky_cli", "function.py"))
build_xrefs = load("build_xrefs", os.path.join(TOOLS, "build_xrefs.py"))

TSV = {
    # 00401100 has a split body: 0x401100-0x40110f and 0x401300-0x40130f.
    "functions": ["00401000\tFUN_00401000\t\t32\t0", "00401100\tmain\tns\t32\t0", "00401200\tFUN_00401200\t\t16\t1"],
    "ranges": ["00401000\t00401000\t0040101f", "00401100\t00401100\t0040110f", "00401100\t00401300\t0040130f",
               "00401200\t00401200\t0040120f"],
    "calls": ["00401000\t00401100\t00401005", "00401000\t00401100\t0040100a", "00401100\t00401200\t00401105"],
    "strings": ["00402000\ta\thello \\n ñ"],
    "string_refs": ["00402000\t00401100\t00401102"],
    "import_refs": ["Sleep\t00401100\t00401108", "Sleep\t00401100\t00401108", "Beep\t00401100\t0040110a"],
    "vtables": ["vt_1\t00403000\t%d\t00401100\tmain" % i for i in range(3)] + ["vt_2\t00404000\t0\t00401000\tx"],
}


def make_re(base, with_ranges=True):
    tsv = os.path.join(base, "tsv")
    os.mkdir(tsv)
    for t, rows in TSV.items():
        with open(os.path.join(tsv, t + ".tsv"), "w", encoding="utf-8") as fh:
            fh.writelines(f + "\n" for f in rows)
    with contextlib.redirect_stdout(io.StringIO()):
        build_xrefs.main(tsv, os.path.join(base, "xrefs.sqlite"))
    shutil.rmtree(tsv)
    if not with_ranges:
        import sqlite3
        db = sqlite3.connect(os.path.join(base, "xrefs.sqlite"))
        db.execute("DROP TABLE ranges")
        db.commit()
        db.close()
    with open(os.path.join(base, "game-decomp-full.c"), "w") as fh:
        fh.write("// ==== 00401000 FUN_00401000\n\nvoid a(void)\n{\n}\n\n")
        fh.write("// ==== 00401100 main\n\nint main(void)\n{\n" + "".join("  x%d();\n" % i for i in range(200)) + "}\n\n")
        fh.write("// ==== 00401200 FUN_00401200\n\nvoid c(void)\n{\n}\n")


def run(*argv):
    p = argparse.ArgumentParser()
    function.configure(p)
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        rc = function.run(p.parse_args(list(argv)))
    return rc, out.getvalue(), err.getvalue()


class Base(unittest.TestCase):
    def setUp(self):
        # No dot folders in the path: Ghidra does not accept them and the scripts reject them.
        self.tmp = os.path.realpath(tempfile.mkdtemp(prefix="macky ghidra "))
        self.addCleanup(shutil.rmtree, self.tmp, True)


class Function(Base):
    def test_card(self):
        make_re(self.tmp)
        rc, out, _ = run("0x401100", "--re", self.tmp, "--json", "--no-ghidra")
        self.assertEqual(rc, 0)
        d = json.loads(out)
        self.assertEqual((d["name"], d["namespace"], d["bytes"]), ("main", "ns", 32))
        self.assertEqual([(v["addr"], v["count"]) for v in d["callers"]], [("00401000", 2)])
        self.assertEqual([v["addr"] for v in d["calls"]], ["00401200"])
        self.assertEqual(d["strings"][0]["text"], "hello \\n ñ")
        self.assertEqual(d["imports"], [{"name": "Beep", "count": 1}, {"name": "Sleep", "count": 1}])
        self.assertEqual(len(d["vtables"]), 3)
        self.assertIn("x199();", d["code"])
        self.assertNotIn("void c", d["code"])
        self.assertEqual(d["warnings"], [])

    def test_short_and_full(self):
        make_re(self.tmp)
        _, out, _ = run("401100", "--re", self.tmp, "--no-ghidra")
        self.assertLessEqual(len(out.splitlines()), function.MAX_LINES)
        self.assertIn("--full", out)
        _, out, _ = run("FUN_00401100", "--re", self.tmp, "--no-ghidra", "--full")
        self.assertIn("x199();", out)

    def test_address_in_the_middle(self):
        make_re(self.tmp)
        for d, entry in (("0x401001", "00401000"), ("0x401305", "00401100"), ("0x40120f", "00401200")):
            rc, out, _ = run(d, "--re", self.tmp, "--json", "--no-ghidra")
            self.assertEqual(rc, 0)
            self.assertEqual(json.loads(out)["addr"], entry)
        # The hole of the split body belongs to nobody, even if it falls inside entry+size.
        self.assertEqual(run("0x401115", "--re", self.tmp, "--no-ghidra")[0], 1)
        self.assertEqual(run("0x500000", "--re", self.tmp, "--no-ghidra")[0], 1)

    def test_old_sqlite_without_ranges(self):
        make_re(self.tmp, with_ranges=False)
        d = json.loads(run("0x401003", "--re", self.tmp, "--json", "--no-ghidra")[1])
        self.assertEqual(d["addr"], "00401000")
        self.assertTrue(any("inferred" in a for a in d["warnings"]))
        # A known call site is exact.
        d = json.loads(run("0x401005", "--re", self.tmp, "--json", "--no-ghidra")[1])
        self.assertEqual((d["addr"], d["warnings"]), ("00401000", []))

    def test_does_not_write_into_re(self):
        make_re(self.tmp)
        before = {f: os.stat(os.path.join(self.tmp, f)).st_mtime_ns for f in os.listdir(self.tmp)}
        run("0x401100", "--re", self.tmp, "--no-ghidra")
        self.assertEqual(before, {f: os.stat(os.path.join(self.tmp, f)).st_mtime_ns for f in os.listdir(self.tmp)})

    def test_missing_and_errors(self):
        make_re(self.tmp)
        os.remove(os.path.join(self.tmp, "xrefs.sqlite"))
        rc, out, _ = run("0x401200", "--re", self.tmp, "--no-ghidra")
        self.assertEqual(rc, 0)
        self.assertIn("no xrefs.sqlite", out)
        os.remove(os.path.join(self.tmp, "game-decomp-full.c"))
        rc, _, err = run("0x401200", "--re", self.tmp)
        self.assertEqual(rc, 2)
        self.assertIn("import.sh", err)
        self.assertEqual(run("zz", "--re", self.tmp)[0], 2)
        self.assertEqual(run("0x1", "--re", os.path.join(self.tmp, "nothing"))[0], 2)

    def test_unsorted_export(self):
        path = os.path.join(self.tmp, "x-decomp-full.c")
        with open(path, "w") as fh:
            for a in ("00409000", "00401000", "00405000", "00403000"):
                fh.write("// ==== %s F\n\nvoid f_%s(void)\n" % (a, a))
        for a in ("00409000", "00401000", "00405000", "00403000"):
            self.assertIn("f_" + a, function.read_from_export(path, int(a, 16)))
        self.assertIsNone(function.read_from_export(path, 0x402000))

    def test_bisection_every_function(self):
        path = os.path.join(self.tmp, "x-decomp-full.c")
        with open(path, "w") as fh:
            for i in range(257):
                fh.write("// ==== %08x F\n\nf_%d;\n%s" % (0x401000 + i * 16, i, "y;\n" * (i % 7)))
        for i in range(257):
            self.assertTrue(function.read_from_export(path, 0x401000 + i * 16).lstrip().startswith("f_%d;" % i))
        for i in (0, 100, 256):
            self.assertIsNone(function.read_from_export(path, 0x401001 + i * 16))

    def test_ghidra_tsv(self):
        card, code = function.read_tsv("func\t00401000\tf\t\t5\t0\ncaller\t00402000\tg\t00402001\n"
                                      "import\tSleep\t00401001\nimport\tSleep\t00401001\n@@C\nvoid f(void)\n")
        self.assertEqual(card["imports"], [{"name": "Sleep", "count": 1}])
        self.assertEqual(card["callers"][0]["name"], "g")
        self.assertEqual(code, "void f(void)")
        self.assertEqual(function.read_tsv(""), (None, None))


FAKE = r"""#!/bin/bash
# Fake analyzeHeadless: creates the project on import and simulates the scripts.
echo "$@" >> "$CALL_LOG"
[ -z "${FAIL:-}" ] || { echo "ERROR REPORT: Import failed"; exit 0; }
P=$1; N=$2; shift 2
while [ $# -gt 0 ]; do
  case "$1" in
    -import) mkdir -p "$P/$N.rep"; : > "$P/$N.gpr"; echo new > "$P/$N.rep/data"; echo "INFO  REPORT: Import succeeded" ;;
    -postScript) echo "INFO  $2> done in $P (GhidraScript)  "
       case "$2" in
         ExportFull.java) echo "// ==== 00401000 F" > "$3" ;;
         Coverage.java) echo x > "$3" ;;
         ExportXrefs.java) for t in functions calls strings string_refs import_refs vtables ranges; do : > "$3/$t.tsv"; done ;;
         DumpFunction.java) printf 'func\t00401000\talive\t\t5\t0\n@@C\nvoid alive(void)\n' > "$3" ;;
       esac ;;
  esac
  shift
done
"""


class Scripts(Base):
    def setUp(self):
        super().setUp()
        self.ghidra = os.path.join(self.tmp, "ghidra_X", "support")
        os.makedirs(self.ghidra)
        path = os.path.join(self.ghidra, "analyzeHeadless")
        with open(path, "w") as fh:
            fh.write(FAKE)
        os.chmod(path, 0o755)
        self.reg = os.path.join(self.tmp, "call_log")
        self.exe = os.path.join(self.tmp, "My Game.exe")
        with open(self.exe, "wb") as fh:
            fh.write(b"MZ")
        self.re = os.path.join(self.tmp, "game", "re")
        self.env = dict(os.environ, GHIDRA_HOME=self.tmp, JAVA_HOME="/", CALL_LOG=self.reg)

    def sh(self, script, *args, **env):
        return subprocess.run([os.path.join(TOOLS, script)] + list(args), env=dict(self.env, **env),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def call_log(self):
        with open(self.reg) as fh:
            return fh.read()

    def import_(self, *extra, **env):
        return self.sh("import.sh", self.exe, "--re", self.re, *extra, **env)

    def test_flow(self):
        r = self.import_("--noexec-from", "0x14c8000", "--noexec-sections", ".a,.b", "--complete")
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(os.path.join(self.re, ".gitignore")) as fh:
            self.assertEqual(fh.read(), "*\n")
        self.assertIn("-preScript SetNoExec.java from=0x14c8000 sections=.a,.b", self.call_log())
        for f in ("ghidra-proj/My_Game.gpr", "ghidra-full/My_Game.gpr", "my_game-decomp-full.c", "xrefs.sqlite", "proyecto.conf",
                  "my_game-decomp-full-fuera.txt", "logs/import.log", "logs/complete.log"):
            self.assertTrue(os.path.exists(os.path.join(self.re, f)), f)
        self.assertEqual([f for f in os.listdir(self.re) if "new" in f or "old" in f], [])
        # Repeating without --force touches nothing.
        self.assertNotEqual(self.import_().returncode, 0)
        self.assertNotEqual(self.sh("complete.sh", "--re", self.re).returncode, 0)
        self.assertEqual(self.sh("complete.sh", "--re", self.re, "--export-only").returncode, 0)
        self.assertEqual(self.sh("complete.sh", "--re", self.re, "--force").returncode, 0)
        # The old Spanish flags are hidden aliases.
        self.assertEqual(self.sh("complete.sh", "--re", self.re, "--solo-exportar").returncode, 0)
        self.assertEqual(self.sh("complete.sh", "--re", self.re, "--forzar").returncode, 0)

    def test_failed_import_keeps_the_old_one(self):
        self.assertEqual(self.import_().returncode, 0)
        data = os.path.join(self.re, "ghidra-proj", "My_Game.rep", "data")
        with open(data, "w") as fh:
            fh.write("old")
        self.assertNotEqual(self.import_("--force", FAIL="1").returncode, 0)
        with open(data) as fh:
            self.assertEqual(fh.read(), "old")
        self.assertEqual(self.import_("--forzar").returncode, 0)  # old Spanish alias
        with open(data) as fh:
            self.assertEqual(fh.read(), "new\n")

    def test_read_on_clone_and_lock(self):
        self.import_()
        proj = os.path.join(self.re, "ghidra-proj")
        open(os.path.join(proj, "My_Game.lock"), "w").close()
        r = self.sh("run.sh", "--re", self.re, "X.java", "arg")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("done in", r.stdout)
        self.assertNotIn(self.re, r.stdout)
        self.assertIn("-readOnly", self.call_log())
        self.assertNotEqual(self.sh("run.sh", "--re", self.re, "--rw", "X.java").returncode, 0)
        self.assertNotEqual(self.import_("--force").returncode, 0)

    def test_function_on_the_fly(self):
        self.import_()
        p = subprocess.run([sys.executable, "-I", "-B", "-c",
                            "import sys,argparse;sys.path.insert(0,sys.argv[1]);import function\n"
                            "p=argparse.ArgumentParser();function.configure(p)\n"
                            "sys.exit(function.run(p.parse_args(sys.argv[2:])))",
                            os.path.join(ROOT, "tools", "macky_cli"), "0x401002", "--re", self.re],
                           env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("alive", p.stdout)
        self.assertIn("contains 0x00401002", p.stdout)

    def test_rejections(self):
        self.assertNotEqual(self.sh("import.sh", self.exe, "--re", os.path.join(self.tmp, ".hidden", "re")).returncode, 0)
        r = self.sh("import.sh", self.exe, "--re", self.re, GHIDRA_HOME=os.path.join(self.tmp, "nothing"))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no Ghidra", r.stderr)
        self.assertNotEqual(self.import_("--noexec-from", "zz").returncode, 0)
        self.assertNotEqual(self.import_("--noexec-desde", "zz").returncode, 0)  # old alias, same check

    def test_externals_and_existing_gitignore(self):
        ext = os.path.join(self.tmp, "ext")
        os.makedirs(ext)
        os.rename(os.path.join(self.tmp, "ghidra_X"), os.path.join(ext, "ghidra"))
        os.makedirs(self.re)
        with open(os.path.join(self.re, ".gitignore"), "w") as fh:
            fh.write("*.c")
        r = self.import_(GHIDRA_HOME="", MACKY_EXTERNAS=ext)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(os.path.join(self.re, ".gitignore")) as fh:
            self.assertEqual(fh.read(), "*.c\n*\n")


if __name__ == "__main__":
    unittest.main()
