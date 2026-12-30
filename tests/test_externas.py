#!/usr/bin/env python3
"""Test of tools/prepare.sh with fake folders and a local file:// server (no network, no real Ghidra).

Usage: python3 -I tests/test_externas.py
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(ROOT, "tools", "prepare.sh")
REAL_LOCK = os.path.join(ROOT, "tools", "externas.lock")
VERSION = "9.9.9"
failures = []


def check(cond, msg):
    print(("ok    " if cond else "FAIL  ") + msg)
    if not cond:
        failures.append(msg)


def run(args, tmp, lock, ext):
    env = dict(os.environ, MACKY_LOCK=lock, MACKY_EXTERNAS=ext)
    return subprocess.run(["bash", SCRIPT] + args, env=env, cwd=tmp,
                          capture_output=True, text=True)


def fake_ghidra(dest):
    os.makedirs(os.path.join(dest, "Ghidra"))
    with open(os.path.join(dest, "Ghidra", "application.properties"), "w") as f:
        f.write("application.name=Ghidra\napplication.version=%s\n" % VERSION)
    with open(os.path.join(dest, "ghidraRun"), "w") as f:
        f.write("#!/bin/sh\n")


def write_lock(path, url, sha):
    with open(path, "w") as f:
        f.write("ghidra_version=%s\nghidra_url=%s\nghidra_sha256=%s\njava_minimo=21\n"
                "obligatorias_xcode=clang\nobligatorias_brew=\nopcionales_brew=\n" % (VERSION, url, sha))


def main():
    # The real lock must carry a plausible SHA-256 and the official URL.
    real = open(REAL_LOCK).read()
    check(re.search(r"^ghidra_sha256=[0-9a-f]{64}$", real, re.M) is not None, "externas.lock has a 64-hex SHA-256")
    check(re.search(r"^ghidra_url=https://github.com/NationalSecurityAgency/ghidra/releases/download/", real, re.M)
          is not None, "externas.lock points at the official GitHub release")
    check(re.search(r"^ghidra_version=12\.1\.4$", real, re.M) is not None, "externas.lock pins Ghidra 12.1.4")

    with tempfile.TemporaryDirectory() as tmp:
        source = os.path.join(tmp, "source", "ghidra_%s_PUBLIC" % VERSION)
        fake_ghidra(source)
        zpath = os.path.join(tmp, "ghidra.zip")
        with zipfile.ZipFile(zpath, "w") as z:
            for d, _, fs in os.walk(source):
                for fn in fs:
                    p = os.path.join(d, fn)
                    z.write(p, os.path.relpath(p, os.path.dirname(source)))
        sha = hashlib.sha256(open(zpath, "rb").read()).hexdigest()
        url = "file://" + zpath

        # 1) --check changes nothing and reports the missing Ghidra.
        lock = os.path.join(tmp, "ok.lock")
        write_lock(lock, url, sha)
        ext = os.path.join(tmp, "ext")
        r = run(["--check"], tmp, lock, ext)
        check(r.returncode == 1 and "ghidra" in r.stdout and "MISSING" in r.stdout, "--check without Ghidra exits 1 and says so")
        check(not os.path.exists(ext), "--check does not create the external tools folder")
        r = run([], tmp, lock, ext)
        check(not os.path.exists(ext) and "tool check" in r.stdout, "no arguments means --check")
        r = run(["--revisar"], tmp, lock, ext)
        check(r.returncode == 1 and "tool check" in r.stdout, "old alias --revisar still works")

        # 2) a bad hash is rejected and installs nothing.
        bad = os.path.join(tmp, "bad.lock")
        write_lock(bad, url, "0" * 64)
        ext_bad = os.path.join(tmp, "ext_bad")
        r = run(["--install"], tmp, bad, ext_bad)
        check(r.returncode == 1 and "SHA-256 mismatch" in r.stderr, "bad hash is rejected")
        check(not os.path.exists(os.path.join(ext_bad, "ghidra-" + VERSION)), "bad hash leaves no install")
        check(not [x for x in os.listdir(ext_bad) if x.startswith(".tmp")], "bad hash leaves no temporary files")

        # 3) install by file:// download, verified.
        r = run(["--install"], tmp, lock, ext)
        dest = os.path.join(ext, "ghidra-" + VERSION)
        check(os.path.isfile(os.path.join(dest, "Ghidra", "application.properties")), "file:// download installs Ghidra")
        link = os.path.join(ext, "ghidra")
        check(os.path.islink(link) and os.readlink(link) == "ghidra-" + VERSION, "link ghidra -> ghidra-<version>")
        check("SHA-256 verified" in r.stdout, "says it verified the SHA-256")

        # 4) idempotence (also through the old --instalar alias).
        mark = os.path.join(dest, "mark")
        open(mark, "w").write("x")
        r = run(["--instalar"], tmp, lock, ext)
        check("already" in r.stdout and os.path.exists(mark), "second run does nothing")

        # 5) --ghidra-from copies (and does not need the URL).
        offline = os.path.join(tmp, "offline.lock")
        write_lock(offline, "file:///does/not/exist.zip", sha)
        ext2 = os.path.join(tmp, "ext2")
        run(["--install", "--ghidra-from", source], tmp, offline, ext2)
        check(os.path.isfile(os.path.join(ext2, "ghidra-" + VERSION, "Ghidra", "application.properties")),
              "--ghidra-from copies the install")
        other = os.path.join(tmp, "other")
        fake_ghidra(other)
        open(os.path.join(other, "Ghidra", "application.properties"), "w").write("application.version=1.0.0\n")
        ext3 = os.path.join(tmp, "ext3")
        r = run(["--install", "--ghidra-desde", other], tmp, offline, ext3)
        check(r.returncode == 1 and "is not an install" in r.stderr
              and not os.path.exists(os.path.join(ext3, "ghidra-" + VERSION)), "--ghidra-from (old alias) rejects another version")

        # 6) --check warns about a decompiler that is not arm64 (real x86_64 binary).
        if shutil.which("clang"):
            dec_dir = os.path.join(dest, "Ghidra", "Features", "Decompiler", "os", "mac_arm_64")
            os.makedirs(dec_dir, exist_ok=True)
            c = os.path.join(tmp, "d.c")
            open(c, "w").write("int main(void){return 0;}\n")
            for arch, expected in (("x86_64", "WARNING"), ("arm64", "ok")):
                subprocess.run(["clang", "-arch", arch, c, "-o", os.path.join(dec_dir, "decompile")], check=True)
                r = run(["--check"], tmp, lock, ext)
                line = [l for l in r.stdout.splitlines() if l.strip().startswith("decompiler")]
                check(bool(line) and expected in line[0], "decompiler %s -> %s" % (arch, expected))

    if failures:
        print("\n%d failures" % len(failures))
        sys.exit(1)
    print("\nall good")


main()
