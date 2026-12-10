"""macky test: builds build/ and runs ctest in three modes; shows only the failures."""
import os
import re
import subprocess
import tempfile
import time

from . import common

HELP = "Builds build/ and runs ctest in normal mode, MTL_DEBUG_LAYER=1 and MACKY_GPU_LEGACY=1; shows only the failures."
ALIASES = ("probar",)
FLAG_ALIASES = {"--modo": "--mode", "--sin-build": "--no-build", "--espera": "--wait", "--lineas": "--lines"}

MODES = {
    "normal": {},
    "mtl": {"MTL_DEBUG_LAYER": "1"},
    "legacy": {"MACKY_GPU_LEGACY": "1"},
}
OLD_MODE_VALUES = {"todos": "all"}
RE_HEAD = re.compile(r"^\s*\d+/\d+ Test\s+#\d+: (\S+) \.+\s*(.*)$")
RE_SUMMARY = re.compile(r"(\d+)% tests passed(?:, (\d+) tests? failed)? out of (\d+)")


def mode_value(v):
    return OLD_MODE_VALUES.get(v, v)


def configure(p):
    p.add_argument("--build-dir", default="build", help="CMake folder (build)")
    p.add_argument("--mode", action="append", type=mode_value, choices=list(MODES) + ["all"],
                   help="normal, mtl (MTL_DEBUG_LAYER=1), legacy (MACKY_GPU_LEGACY=1); repeatable; all by default")
    p.add_argument("-R", dest="regex", metavar="REGEX", help="only the tests that match (like ctest -R)")
    p.add_argument("--no-build", action="store_true", help="do not build, only run ctest")
    p.add_argument("--wait", type=float, default=900, help="seconds to wait for another session's turn (900)")
    p.add_argument("--lines", type=int, default=6, help="output lines per failed test (6)")
    common.add_output_flags(p)


def run_cmd(cmd, env=None, cwd=None):
    """Runs and returns (code, text), streaming into a temporary file (nothing piles up in memory)."""
    with tempfile.TemporaryFile("w+b") as t:
        try:
            r = subprocess.run(cmd, stdout=t, stderr=subprocess.STDOUT, env=env, cwd=cwd)
            code = r.returncode
        except FileNotFoundError:
            return 127, "command not found: %s" % cmd[0]
        t.seek(0)
        return code, t.read().decode("utf-8", errors="replace")


def parse_ctest(text):
    """-> (summary(passed, failed, total)|None, failures[{name, status, output:[...]}])"""
    failures, current, summary = [], None, None
    for l in text.splitlines():
        m = RE_HEAD.match(l)
        if m:
            name, rest = m.group(1), m.group(2)
            current = None
            if not re.match(r"\s*Passed\b|\*+Skipped|Skipped|\*\*\*Not Run \(Disabled\)", rest):
                current = {"name": name, "status": re.sub(r"\s+[\d.]+ sec$", "", rest.replace("*", "").strip()), "output": []}
                failures.append(current)
            continue
        r = RE_SUMMARY.search(l)
        if r:
            total, failed = int(r.group(3)), int(r.group(2) or 0)
            summary = (total - failed, failed, total)
            current = None
            continue
        if l.startswith("The following tests FAILED"):
            current = None
            continue
        if current is not None and l.strip():
            current["output"].append(l.rstrip())
    return summary, failures


def last_lines(output, n):
    # prefer the lines that look like the cause; otherwise the last ones
    key = [l for l in output if re.search(r"fail|error|assert|expected|mismatch|invalid|\bFAIL\b|segfault|abort", l, re.I)]
    sel = (key[-n:] if key else output[-n:])
    return [l[:200] for l in sel]


def take_lock(path, wait):
    """Lock shared between sessions (mkdir is atomic). True if taken; never removes someone else's."""
    end = time.monotonic() + wait
    while True:
        try:
            os.mkdir(path)
            return True
        except FileExistsError:
            if time.monotonic() >= end:
                return False
            time.sleep(min(2, max(0.05, end - time.monotonic())))


def run(args):
    lock = os.environ.get("MACKY_BENCH_LOCK", "/tmp/macky_bench.lock")
    if not take_lock(lock, args.wait):
        print("Another session is building or measuring (%s). Nothing was run; try later or use --wait." % lock)
        return 3
    try:
        return _run(args)
    finally:
        os.rmdir(lock)


def _run(args):
    modes = args.mode or ["all"]
    if "all" in modes:
        modes = list(MODES)
    root = common.repo_root()
    bd = args.build_dir if os.path.isabs(args.build_dir) else os.path.join(root, args.build_dir)
    L, data, bad = [], {"build": None, "modes": {}}, 0
    if not args.no_build:
        code, out = 0, ""
        if not os.path.exists(os.path.join(bd, "CMakeCache.txt")):  # fresh clone
            code, out = run_cmd(["cmake", "-S", root, "-B", bd, "-G", "Ninja"], cwd=root)
        if code == 0:
            code, out = run_cmd(["cmake", "--build", bd, "-j"], cwd=root)
        data["build"] = {"code": code}
        if code != 0:
            err = [l for l in out.splitlines() if re.search(r"error|Error|undefined|fatal", l)] or out.splitlines()
            L.append("BUILD FAILED (code %d). Last lines with errors:" % code)
            L += ["  " + l[:220] for l in err[-12:]]
            data["build"]["errors"] = err[-50:]
            common.emit(args, L, L, data)
            return 2
        L.append("build OK")
    for mode in modes:
        env = dict(os.environ)
        for others in MODES.values():  # a mode does not inherit another mode's variables
            for k in others:
                env.pop(k, None)
        env.update(MODES[mode])
        cmd = ["ctest", "--test-dir", bd, "--output-on-failure"] + (["-R", args.regex] if args.regex else [])
        code, out = run_cmd(cmd, env=env, cwd=root)
        summary, failures = parse_ctest(out)
        data["modes"][mode] = {"code": code, "summary": summary, "failures": failures}
        if summary is None:
            L.append("[%s] ctest gave no summary (code %d): %s" % (mode, code, " | ".join(out.strip().splitlines()[-2:])[:200]))
            bad = max(bad, 2)
            continue
        L.append("[%s] %d/%d passed, %d failed%s" % (mode, summary[0], summary[2], summary[1],
                                                     " (MTL_DEBUG_LAYER=1)" if mode == "mtl" else " (MACKY_GPU_LEGACY=1)" if mode == "legacy" else ""))
        if code != 0 and not failures and summary[1] == 0:
            L.append("  ctest exited with code %d and no failed tests (does no test match?)" % code)
            bad = max(bad, 1)
        for f in failures:
            bad = max(bad, 1)
            L.append("  FAILED %s (%s)" % (f["name"], f["status"] or "?"))
            for l in last_lines(f["output"], args.lines):
                L.append("    " + l)
        if code != 0:
            bad = max(bad, 1)
    L.append("RESULT: %s" % ("all green" if bad == 0 else "there are failures"))
    common.emit(args, L, L, data)
    return bad
