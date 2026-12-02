#!/usr/bin/env python3
"""Prueba de tools/preparar.sh con carpetas falsas y un servidor file:// local (sin red, sin Ghidra real).

Uso: python3 -I tests/test_externas.py
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

RAIZ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(RAIZ, "tools", "preparar.sh")
LOCK_REAL = os.path.join(RAIZ, "tools", "externas.lock")
VERSION = "9.9.9"
fallos = []


def check(cond, msg):
    print(("ok    " if cond else "FALLA ") + msg)
    if not cond:
        fallos.append(msg)


def correr(args, tmp, lock, ext):
    env = dict(os.environ, MACKY_LOCK=lock, MACKY_EXTERNAS=ext)
    return subprocess.run(["bash", SCRIPT] + args, env=env, cwd=tmp,
                          capture_output=True, text=True)


def ghidra_falsa(destino):
    os.makedirs(os.path.join(destino, "Ghidra"))
    with open(os.path.join(destino, "Ghidra", "application.properties"), "w") as f:
        f.write("application.name=Ghidra\napplication.version=%s\n" % VERSION)
    with open(os.path.join(destino, "ghidraRun"), "w") as f:
        f.write("#!/bin/sh\n")


def escribir_lock(ruta, url, sha):
    with open(ruta, "w") as f:
        f.write("ghidra_version=%s\nghidra_url=%s\nghidra_sha256=%s\njava_minimo=21\n"
                "obligatorias_xcode=clang\nobligatorias_brew=\nopcionales_brew=\n" % (VERSION, url, sha))


def main():
    # El lock real debe tener un SHA-256 plausible y la URL oficial.
    real = open(LOCK_REAL).read()
    check(re.search(r"^ghidra_sha256=[0-9a-f]{64}$", real, re.M) is not None, "externas.lock trae un SHA-256 de 64 hex")
    check(re.search(r"^ghidra_url=https://github.com/NationalSecurityAgency/ghidra/releases/download/", real, re.M)
          is not None, "externas.lock apunta al release oficial de GitHub")
    check(re.search(r"^ghidra_version=12\.1\.4$", real, re.M) is not None, "externas.lock fija Ghidra 12.1.4")

    with tempfile.TemporaryDirectory() as tmp:
        fuente = os.path.join(tmp, "fuente", "ghidra_%s_PUBLIC" % VERSION)
        ghidra_falsa(fuente)
        zpath = os.path.join(tmp, "ghidra.zip")
        with zipfile.ZipFile(zpath, "w") as z:
            for d, _, fs in os.walk(fuente):
                for fn in fs:
                    p = os.path.join(d, fn)
                    z.write(p, os.path.relpath(p, os.path.dirname(fuente)))
        sha = hashlib.sha256(open(zpath, "rb").read()).hexdigest()
        url = "file://" + zpath

        # 1) --revisar no cambia nada y avisa que falta Ghidra.
        lock = os.path.join(tmp, "ok.lock")
        escribir_lock(lock, url, sha)
        ext = os.path.join(tmp, "ext")
        r = correr(["--revisar"], tmp, lock, ext)
        check(r.returncode == 1 and "ghidra" in r.stdout and "FALTA" in r.stdout, "--revisar sin Ghidra sale 1 y lo dice")
        check(not os.path.exists(ext), "--revisar no crea la carpeta de externas")
        r = correr([], tmp, lock, ext)
        check(not os.path.exists(ext) and "revisión" in r.stdout, "sin argumentos equivale a --revisar")

        # 2) hash malo se rechaza y no instala nada.
        malo = os.path.join(tmp, "malo.lock")
        escribir_lock(malo, url, "0" * 64)
        ext_malo = os.path.join(tmp, "ext_malo")
        r = correr(["--instalar"], tmp, malo, ext_malo)
        check(r.returncode == 1 and "SHA-256 no coincide" in r.stderr, "hash malo se rechaza")
        check(not os.path.exists(os.path.join(ext_malo, "ghidra-" + VERSION)), "hash malo no deja instalación")
        check(not [x for x in os.listdir(ext_malo) if x.startswith(".tmp")], "hash malo no deja temporales")

        # 3) instalación por descarga file://, con verificación.
        r = correr(["--instalar"], tmp, lock, ext)
        destino = os.path.join(ext, "ghidra-" + VERSION)
        check(os.path.isfile(os.path.join(destino, "Ghidra", "application.properties")), "descarga file:// instala Ghidra")
        enlace = os.path.join(ext, "ghidra")
        check(os.path.islink(enlace) and os.readlink(enlace) == "ghidra-" + VERSION, "enlace ghidra -> ghidra-<versión>")
        check("SHA-256 verificado" in r.stdout, "dice que verificó el SHA-256")

        # 4) idempotencia.
        marca = os.path.join(destino, "marca")
        open(marca, "w").write("x")
        r = correr(["--instalar"], tmp, lock, ext)
        check("ya está" in r.stdout and os.path.exists(marca), "segunda corrida no hace nada")

        # 5) --ghidra-desde copia (y no necesita la URL).
        sin_red = os.path.join(tmp, "sinred.lock")
        escribir_lock(sin_red, "file:///no/existe.zip", sha)
        ext2 = os.path.join(tmp, "ext2")
        correr(["--instalar", "--ghidra-desde", fuente], tmp, sin_red, ext2)
        check(os.path.isfile(os.path.join(ext2, "ghidra-" + VERSION, "Ghidra", "application.properties")),
              "--ghidra-desde copia la instalación")
        otra = os.path.join(tmp, "otra")
        ghidra_falsa(otra)
        open(os.path.join(otra, "Ghidra", "application.properties"), "w").write("application.version=1.0.0\n")
        ext3 = os.path.join(tmp, "ext3")
        r = correr(["--instalar", "--ghidra-desde", otra], tmp, sin_red, ext3)
        check(r.returncode == 1 and "no es una instalación" in r.stderr
              and not os.path.exists(os.path.join(ext3, "ghidra-" + VERSION)), "--ghidra-desde rechaza otra versión")

        # 6) --revisar avisa del decompilador que no es arm64 (binario x86_64 real).
        if shutil.which("clang"):
            dec_dir = os.path.join(destino, "Ghidra", "Features", "Decompiler", "os", "mac_arm_64")
            os.makedirs(dec_dir, exist_ok=True)
            c = os.path.join(tmp, "d.c")
            open(c, "w").write("int main(void){return 0;}\n")
            for arq, esperado in (("x86_64", "AVISO"), ("arm64", "ok")):
                subprocess.run(["clang", "-arch", arq, c, "-o", os.path.join(dec_dir, "decompile")], check=True)
                r = correr(["--revisar"], tmp, lock, ext)
                linea = [l for l in r.stdout.splitlines() if l.strip().startswith("decompilador")]
                check(bool(linea) and esperado in linea[0], "decompilador %s -> %s" % (arq, esperado))

    if fallos:
        print("\n%d fallos" % len(fallos))
        sys.exit(1)
    print("\ntodo bien")


main()
