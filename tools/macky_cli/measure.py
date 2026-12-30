"""macky measure: runs variants of a command several times, interleaved, and compares medians in a single call.

Replaces the "for i in 1 2 3 4 5; do ...; done | grep BENCH" plus the by-hand math of docs/medicion.md. Inspired by
daisy's speed.py (same mechanism, our own code): interleaved runs, median and mandatory identical output.

Each variant is NAME=COMMAND; the command may start with VAR=value for the environment. Every key=number field
of the output is taken (the BENCH lines of d3d9_bench, for example), plus always the wall time (wall_s).
"""
import os
import re
import shlex
import statistics
import subprocess
import time

from . import common
from .test import take_lock

HELP = "Runs variants of a command N times interleaved and compares medians per field (noise vs change)."
ALIASES = ("medir",)
FLAG_ALIASES = {"--veces": "--runs", "--calentar": "--warmup", "--campo": "--field", "--lineas": "--lines",
                "--igual": "--same", "--umbral": "--threshold", "--sin-candado": "--no-lock", "--espera": "--wait"}

FIELD = re.compile(r"(?<![\w.])([A-Za-z_][\w.]*)=(-?\d+(?:\.\d+)?)(?![\w.])")
ENV = re.compile(r"^[A-Za-z_]\w*=")
WALL = "wall_s"


def configure(p):
    p.add_argument("variants", nargs="+", metavar="NAME=COMMAND",
                   help='e.g. before="../old/build/d3d9_bench --pv" after="MACKY_GPU_LEGACY=1 build/d3d9_bench --pv"')
    p.add_argument("--runs", type=int, default=5, help="measured runs per variant (5; the median is reported)")
    p.add_argument("--warmup", type=int, default=0, help="runs per variant that do not count (0)")
    p.add_argument("--field", action="append", default=[], metavar="REGEX",
                   help="only the fields whose name matches (repeatable); all by default")
    p.add_argument("--lines", metavar="REGEX", help="only take fields from the lines that match (e.g. ^BENCH)")
    p.add_argument("--same", metavar="REGEX",
                   help="the lines that match must be identical in every run and variant (otherwise it fails)")
    p.add_argument("--threshold", type=float, default=3.0, help="%% median difference that stops being noise (3)")
    p.add_argument("--max", type=float, default=600, metavar="SEC", help="cap per run (600)")
    p.add_argument("--no-lock", action="store_true", help="do not take the shared turn (/tmp/macky_bench.lock)")
    p.add_argument("--wait", type=float, default=600, help="seconds to wait for another session's turn (600)")
    common.add_output_flags(p)


def split_variant(text):
    name, sep, cmd = text.partition("=")
    if not sep or not name or not re.fullmatch(r"[\w.-]+", name) or not cmd.strip():
        raise ValueError("variant is not NAME=COMMAND: %r" % text)
    parts = shlex.split(cmd)
    env = {}
    while parts and ENV.match(parts[0]):
        k, _, v = parts.pop(0).partition("=")
        env[k] = v
    if not parts:
        raise ValueError("variant %s has no command" % name)
    return name, parts, env


def fields(output, lines_rx, field_rx):
    out = {}
    for line in output.splitlines():
        if lines_rx and not lines_rx.search(line):
            continue
        for k, v in FIELD.findall(line):
            if field_rx and not any(r.search(k) for r in field_rx):
                continue
            out.setdefault(k, float(v))  # the first value of each field per run
    return out


def one_run(parts, env, cap):
    t0 = time.monotonic()
    try:
        r = subprocess.run(parts, capture_output=True, text=True, errors="replace", timeout=cap,
                           env=dict(os.environ, **env))
        code, output = r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired as e:
        code, output = "cap", (e.stdout or "") if isinstance(e.stdout, str) else ""
    except OSError as e:
        code, output = "did not start", str(e)
    return code, output, time.monotonic() - t0


def fmt(x):
    return ("%.4g" % x) if abs(x) < 1e6 else ("%.0f" % x)


def run(args):
    try:
        variants = [split_variant(v) for v in args.variants]
    except ValueError as e:
        print("Error: %s" % e)
        return 64
    if len({n for n, _, _ in variants}) != len(variants):
        print("Error: repeated variant names")
        return 64
    if args.no_lock:
        return _run(args, variants)
    lock = os.environ.get("MACKY_BENCH_LOCK", "/tmp/macky_bench.lock")
    if not take_lock(lock, args.wait):
        print("Another session is building or measuring (%s). Nothing was measured; try later or use --wait." % lock)
        return 3
    try:
        return _run(args, variants)
    finally:
        os.rmdir(lock)


def _run(args, variants):
    lines_rx = re.compile(args.lines) if args.lines else None
    field_rx = [re.compile(c) for c in args.field]
    same_rx = re.compile(args.same, re.M) if args.same else None
    values = {n: {} for n, _, _ in variants}
    failures, signatures = [], {}
    load = os.getloadavg()[0]
    for rnd in range(args.warmup + args.runs):
        for name, parts, env in variants:  # interleaved: heat and load do not favor one variant
            code, output, wall = one_run(parts, env, args.max)
            if code != 0:
                tail = [l for l in output.splitlines() if l.strip()][-3:]
                failures.append("%s run %d: exit %s%s" % (name, rnd + 1, code, (" | " + " | ".join(tail))[:300] if tail else ""))
                continue
            if same_rx:
                signatures.setdefault("\n".join(m.group(0) for m in same_rx.finditer(output)), []).append("%s#%d" % (name, rnd + 1))
            if rnd < args.warmup:
                continue
            f = fields(output, lines_rx, field_rx)
            f[WALL] = wall
            for k, v in f.items():
                values[name].setdefault(k, []).append(v)

    base = variants[0][0]
    table, rows = [], []
    keys = sorted({k for d in values.values() for k in d}, key=lambda k: (k == WALL, k))
    for k in keys:
        mb = statistics.median(values[base][k]) if values[base].get(k) else None
        for name, _, _ in variants:
            xs = values[name].get(k)
            if not xs:
                continue
            med = statistics.median(xs)
            diff = None if mb in (None, 0) or name == base else (med - mb) / abs(mb) * 100
            verdict = "" if diff is None else ("noise" if abs(diff) < args.threshold else "CHANGE")
            rows.append({"field": k, "variant": name, "median": med, "min": min(xs), "max": max(xs), "n": len(xs),
                         "diff_pct": diff, "verdict": verdict})
            table.append("  %-28s %-10s %10s  [%s–%s] n=%d%s" % (
                k[:28], name[:10], fmt(med), fmt(min(xs)), fmt(max(xs)), len(xs),
                "" if diff is None else "  %+.1f%% %s" % (diff, verdict)))

    differs = len(signatures) > 1
    changes = [f for f in rows if f["verdict"] == "CHANGE" and f["field"] != WALL]
    head = ["measure: %d variant(s) × %d runs (+%d warmup), interleaved; load at start %.2f; base = %s"
            % (len(variants), args.runs, args.warmup, load, base)]
    if failures:
        head.append("%d run(s) FAILED:" % len(failures))
        head += ["  " + f for f in failures[:5]]
    if differs:
        head.append("OUTPUT DIFFERS between runs (--same): %d versions" % len(signatures))
        for sig, who in list(signatures.items())[:3]:
            head.append("  %s → %s" % (", ".join(who[:4]), (sig.splitlines() or ["(empty)"])[0][:120]))
    if len(variants) > 1:
        head.append("%d field(s) change ≥ %.1f%% (not counting %s): %s" % (
            len(changes), args.threshold, WALL,
            ", ".join(sorted({"%s(%s %+.1f%%)" % (c["field"], c["variant"], c["diff_pct"]) for c in changes}))[:300] or "none"))
    if args.runs < 5:
        head.append("Warning: with fewer than 5 runs the median is not a valid measurement (docs/medicion.md).")
    short = head + ["field / variant / median [min–max]:"] + table
    common.emit(args, short, short, {"variants": [n for n, _, _ in variants], "load": load, "rows": rows,
                                     "failures": failures, "output_differs": differs})
    return 1 if failures or differs else 0
