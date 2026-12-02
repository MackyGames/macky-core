"""tools/ghidra y macky funcion, con datos sintéticos y un Ghidra falso (no necesita Ghidra ni Java).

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
RAIZ = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
HERR = os.path.join(RAIZ, "tools", "ghidra")


def cargar(nombre, ruta):
    spec = importlib.util.spec_from_file_location(nombre, ruta)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


funcion = cargar("funcion", os.path.join(RAIZ, "tools", "macky_cli", "funcion.py"))
build_xrefs = cargar("build_xrefs", os.path.join(HERR, "build_xrefs.py"))

TSV = {
    # 00401100 tiene el cuerpo partido: 0x401100-0x40110f y 0x401300-0x40130f.
    "functions": ["00401000\tFUN_00401000\t\t32\t0", "00401100\tmain\tns\t32\t0", "00401200\tFUN_00401200\t\t16\t1"],
    "ranges": ["00401000\t00401000\t0040101f", "00401100\t00401100\t0040110f", "00401100\t00401300\t0040130f",
               "00401200\t00401200\t0040120f"],
    "calls": ["00401000\t00401100\t00401005", "00401000\t00401100\t0040100a", "00401100\t00401200\t00401105"],
    "strings": ["00402000\ta\thola \\n ñ"],
    "string_refs": ["00402000\t00401100\t00401102"],
    "import_refs": ["Sleep\t00401100\t00401108", "Sleep\t00401100\t00401108", "Beep\t00401100\t0040110a"],
    "vtables": ["vt_1\t00403000\t%d\t00401100\tmain" % i for i in range(3)] + ["vt_2\t00404000\t0\t00401000\tx"],
}


def crear_re(base, con_rangos=True):
    tsv = os.path.join(base, "tsv")
    os.mkdir(tsv)
    for t, filas in TSV.items():
        with open(os.path.join(tsv, t + ".tsv"), "w", encoding="utf-8") as fh:
            fh.writelines(f + "\n" for f in filas)
    with contextlib.redirect_stdout(io.StringIO()):
        build_xrefs.main(tsv, os.path.join(base, "xrefs.sqlite"))
    shutil.rmtree(tsv)
    if not con_rangos:
        import sqlite3
        db = sqlite3.connect(os.path.join(base, "xrefs.sqlite"))
        db.execute("DROP TABLE ranges")
        db.commit()
        db.close()
    with open(os.path.join(base, "juego-decomp-full.c"), "w") as fh:
        fh.write("// ==== 00401000 FUN_00401000\n\nvoid a(void)\n{\n}\n\n")
        fh.write("// ==== 00401100 main\n\nint main(void)\n{\n" + "".join("  x%d();\n" % i for i in range(200)) + "}\n\n")
        fh.write("// ==== 00401200 FUN_00401200\n\nvoid c(void)\n{\n}\n")


def correr(*argv):
    p = argparse.ArgumentParser()
    funcion.configurar(p)
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        rc = funcion.ejecutar(p.parse_args(list(argv)))
    return rc, out.getvalue(), err.getvalue()


class Base(unittest.TestCase):
    def setUp(self):
        # Sin carpetas con punto en la ruta: Ghidra no las acepta y los scripts las rechazan.
        self.tmp = os.path.realpath(tempfile.mkdtemp(prefix="macky ghidra "))
        self.addCleanup(shutil.rmtree, self.tmp, True)


class Funcion(Base):
    def test_ficha(self):
        crear_re(self.tmp)
        rc, out, _ = correr("0x401100", "--re", self.tmp, "--json", "--sin-ghidra")
        self.assertEqual(rc, 0)
        d = json.loads(out)
        self.assertEqual((d["nombre"], d["espacio"], d["bytes"]), ("main", "ns", 32))
        self.assertEqual([(v["dir"], v["veces"]) for v in d["llamadores"]], [("00401000", 2)])
        self.assertEqual([v["dir"] for v in d["llama_a"]], ["00401200"])
        self.assertEqual(d["strings"][0]["texto"], "hola \\n ñ")
        self.assertEqual(d["imports"], [{"nombre": "Beep", "veces": 1}, {"nombre": "Sleep", "veces": 1}])
        self.assertEqual(len(d["vtables"]), 3)
        self.assertIn("x199();", d["codigo"])
        self.assertNotIn("void c", d["codigo"])
        self.assertEqual(d["avisos"], [])

    def test_corto_y_completo(self):
        crear_re(self.tmp)
        _, out, _ = correr("401100", "--re", self.tmp, "--sin-ghidra")
        self.assertLessEqual(len(out.splitlines()), funcion.MAX_LINEAS)
        self.assertIn("--completo", out)
        _, out, _ = correr("FUN_00401100", "--re", self.tmp, "--sin-ghidra", "--completo")
        self.assertIn("x199();", out)

    def test_direccion_en_medio(self):
        crear_re(self.tmp)
        for d, entrada in (("0x401001", "00401000"), ("0x401305", "00401100"), ("0x40120f", "00401200")):
            rc, out, _ = correr(d, "--re", self.tmp, "--json", "--sin-ghidra")
            self.assertEqual(rc, 0)
            self.assertEqual(json.loads(out)["dir"], entrada)
        # El hueco del cuerpo partido no es de nadie, aunque caiga dentro de entrada+tamaño.
        self.assertEqual(correr("0x401115", "--re", self.tmp, "--sin-ghidra")[0], 1)
        self.assertEqual(correr("0x500000", "--re", self.tmp, "--sin-ghidra")[0], 1)

    def test_sqlite_viejo_sin_rangos(self):
        crear_re(self.tmp, con_rangos=False)
        d = json.loads(correr("0x401003", "--re", self.tmp, "--json", "--sin-ghidra")[1])
        self.assertEqual(d["dir"], "00401000")
        self.assertTrue(any("deducida" in a for a in d["avisos"]))
        # Un sitio de llamada conocido sí es exacto.
        d = json.loads(correr("0x401005", "--re", self.tmp, "--json", "--sin-ghidra")[1])
        self.assertEqual((d["dir"], d["avisos"]), ("00401000", []))

    def test_no_escribe_en_re(self):
        crear_re(self.tmp)
        antes = {f: os.stat(os.path.join(self.tmp, f)).st_mtime_ns for f in os.listdir(self.tmp)}
        correr("0x401100", "--re", self.tmp, "--sin-ghidra")
        self.assertEqual(antes, {f: os.stat(os.path.join(self.tmp, f)).st_mtime_ns for f in os.listdir(self.tmp)})

    def test_faltantes_y_errores(self):
        crear_re(self.tmp)
        os.remove(os.path.join(self.tmp, "xrefs.sqlite"))
        rc, out, _ = correr("0x401200", "--re", self.tmp, "--sin-ghidra")
        self.assertEqual(rc, 0)
        self.assertIn("sin xrefs.sqlite", out)
        os.remove(os.path.join(self.tmp, "juego-decomp-full.c"))
        rc, _, err = correr("0x401200", "--re", self.tmp)
        self.assertEqual(rc, 2)
        self.assertIn("importar.sh", err)
        self.assertEqual(correr("zz", "--re", self.tmp)[0], 2)
        self.assertEqual(correr("0x1", "--re", os.path.join(self.tmp, "nada"))[0], 2)

    def test_export_desordenado(self):
        ruta = os.path.join(self.tmp, "x-decomp-full.c")
        with open(ruta, "w") as fh:
            for a in ("00409000", "00401000", "00405000", "00403000"):
                fh.write("// ==== %s F\n\nvoid f_%s(void)\n" % (a, a))
        for a in ("00409000", "00401000", "00405000", "00403000"):
            self.assertIn("f_" + a, funcion.leer_del_export(ruta, int(a, 16)))
        self.assertIsNone(funcion.leer_del_export(ruta, 0x402000))

    def test_biseccion_cada_funcion(self):
        ruta = os.path.join(self.tmp, "x-decomp-full.c")
        with open(ruta, "w") as fh:
            for i in range(257):
                fh.write("// ==== %08x F\n\nf_%d;\n%s" % (0x401000 + i * 16, i, "y;\n" * (i % 7)))
        for i in range(257):
            self.assertTrue(funcion.leer_del_export(ruta, 0x401000 + i * 16).lstrip().startswith("f_%d;" % i))
        for i in (0, 100, 256):
            self.assertIsNone(funcion.leer_del_export(ruta, 0x401001 + i * 16))

    def test_tsv_de_ghidra(self):
        ficha, cod = funcion.leer_tsv("func\t00401000\tf\t\t5\t0\ncaller\t00402000\tg\t00402001\n"
                                      "import\tSleep\t00401001\nimport\tSleep\t00401001\n@@C\nvoid f(void)\n")
        self.assertEqual(ficha["imports"], [{"nombre": "Sleep", "veces": 1}])
        self.assertEqual(ficha["llamadores"][0]["nombre"], "g")
        self.assertEqual(cod, "void f(void)")
        self.assertEqual(funcion.leer_tsv(""), (None, None))


FALSO = r"""#!/bin/bash
# analyzeHeadless falso: crea el proyecto al importar y simula los scripts.
echo "$@" >> "$REGISTRO"
[ -z "${FALLA:-}" ] || { echo "ERROR REPORT: Import failed"; exit 0; }
P=$1; N=$2; shift 2
while [ $# -gt 0 ]; do
  case "$1" in
    -import) mkdir -p "$P/$N.rep"; : > "$P/$N.gpr"; echo nuevo > "$P/$N.rep/dato"; echo "INFO  REPORT: Import succeeded" ;;
    -postScript) echo "INFO  $2> hecho en $P (GhidraScript)  "
       case "$2" in
         ExportFull.java) echo "// ==== 00401000 F" > "$3" ;;
         Coverage.java) echo x > "$3" ;;
         ExportXrefs.java) for t in functions calls strings string_refs import_refs vtables ranges; do : > "$3/$t.tsv"; done ;;
         Funcion.java) printf 'func\t00401000\tviva\t\t5\t0\n@@C\nvoid viva(void)\n' > "$3" ;;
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
        ruta = os.path.join(self.ghidra, "analyzeHeadless")
        with open(ruta, "w") as fh:
            fh.write(FALSO)
        os.chmod(ruta, 0o755)
        self.reg = os.path.join(self.tmp, "registro")
        self.exe = os.path.join(self.tmp, "Mi Juego.exe")
        with open(self.exe, "wb") as fh:
            fh.write(b"MZ")
        self.re = os.path.join(self.tmp, "juego", "re")
        self.env = dict(os.environ, GHIDRA_HOME=self.tmp, JAVA_HOME="/", REGISTRO=self.reg)

    def sh(self, script, *args, **env):
        return subprocess.run([os.path.join(HERR, script)] + list(args), env=dict(self.env, **env),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def registro(self):
        with open(self.reg) as fh:
            return fh.read()

    def importar(self, *extra, **env):
        return self.sh("importar.sh", self.exe, "--re", self.re, *extra, **env)

    def test_flujo(self):
        r = self.importar("--noexec-desde", "0x14c8000", "--noexec-secciones", ".a,.b", "--completar")
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(os.path.join(self.re, ".gitignore")) as fh:
            self.assertEqual(fh.read(), "*\n")
        self.assertIn("-preScript SetNoExec.java desde=0x14c8000 secciones=.a,.b", self.registro())
        for f in ("ghidra-proj/Mi_Juego.gpr", "ghidra-full/Mi_Juego.gpr", "mi_juego-decomp-full.c", "xrefs.sqlite", "proyecto.conf"):
            self.assertTrue(os.path.exists(os.path.join(self.re, f)), f)
        self.assertEqual([f for f in os.listdir(self.re) if "nuev" in f or "viejo" in f], [])
        # Repetir sin --forzar no toca nada.
        self.assertNotEqual(self.importar().returncode, 0)
        self.assertNotEqual(self.sh("completar.sh", "--re", self.re).returncode, 0)
        self.assertEqual(self.sh("completar.sh", "--re", self.re, "--solo-exportar").returncode, 0)
        self.assertEqual(self.sh("completar.sh", "--re", self.re, "--forzar").returncode, 0)

    def test_import_fallido_conserva_el_viejo(self):
        self.assertEqual(self.importar().returncode, 0)
        dato = os.path.join(self.re, "ghidra-proj", "Mi_Juego.rep", "dato")
        with open(dato, "w") as fh:
            fh.write("viejo")
        self.assertNotEqual(self.importar("--forzar", FALLA="1").returncode, 0)
        with open(dato) as fh:
            self.assertEqual(fh.read(), "viejo")
        self.assertEqual(self.importar("--forzar").returncode, 0)
        with open(dato) as fh:
            self.assertEqual(fh.read(), "nuevo\n")

    def test_lectura_en_clon_y_bloqueo(self):
        self.importar()
        proy = os.path.join(self.re, "ghidra-proj")
        open(os.path.join(proy, "Mi_Juego.lock"), "w").close()
        r = self.sh("ejecutar.sh", "--re", self.re, "X.java", "arg")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("hecho en", r.stdout)
        self.assertNotIn(self.re, r.stdout)
        self.assertIn("-readOnly", self.registro())
        self.assertNotEqual(self.sh("ejecutar.sh", "--re", self.re, "--rw", "X.java").returncode, 0)
        self.assertNotEqual(self.importar("--forzar").returncode, 0)

    def test_funcion_al_vuelo(self):
        self.importar()
        p = subprocess.run([sys.executable, "-I", "-B", "-c",
                            "import sys,argparse;sys.path.insert(0,sys.argv[1]);import funcion\n"
                            "p=argparse.ArgumentParser();funcion.configurar(p)\n"
                            "sys.exit(funcion.ejecutar(p.parse_args(sys.argv[2:])))",
                            os.path.join(RAIZ, "tools", "macky_cli"), "0x401002", "--re", self.re],
                           env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("viva", p.stdout)
        self.assertIn("contiene 0x00401002", p.stdout)

    def test_rechazos(self):
        self.assertNotEqual(self.sh("importar.sh", self.exe, "--re", os.path.join(self.tmp, ".oculta", "re")).returncode, 0)
        r = self.sh("importar.sh", self.exe, "--re", self.re, GHIDRA_HOME=os.path.join(self.tmp, "nada"))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no hay Ghidra", r.stderr)
        self.assertNotEqual(self.importar("--noexec-desde", "zz").returncode, 0)

    def test_externas_y_gitignore_previo(self):
        ext = os.path.join(self.tmp, "ext")
        os.makedirs(ext)
        os.rename(os.path.join(self.tmp, "ghidra_X"), os.path.join(ext, "ghidra"))
        os.makedirs(self.re)
        with open(os.path.join(self.re, ".gitignore"), "w") as fh:
            fh.write("*.c")
        r = self.importar(GHIDRA_HOME="", MACKY_EXTERNAS=ext)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(os.path.join(self.re, ".gitignore")) as fh:
            self.assertEqual(fh.read(), "*.c\n*\n")


if __name__ == "__main__":
    unittest.main()
