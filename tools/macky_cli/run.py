"""macky run: launches a game, waits in a single call and returns a short summary.

Replaces the "launch in the background, pgrep, sleep, tail the log" loop that costs the agent one round trip
per look. Ends at whichever comes first: the process exits (or crashes), the log shows --until (success) or
--fail, the log stays still for --idle seconds (hang) or --max is reached.
"""
import glob
import json
import os
import re
import signal
import subprocess
import time

from . import common
from . import log as mlog
from .test import take_lock

HELP = "Runs a game (.app or executable) until a log pattern, a crash, a hang or a time cap; summarizes log and crash."
ALIASES = ("correr",)
FLAG_ALIASES = {"--hasta": "--until", "--fallo": "--fail", "--quieto": "--idle", "--dejar-corriendo": "--keep-running",
                "--sin-candado": "--no-lock", "--espera": "--wait", "--cola": "--tail"}

REPORTS = os.path.expanduser("~/Library/Logs/DiagnosticReports")
SIGNALS = {getattr(signal, n): n for n in dir(signal) if n.startswith("SIG") and not n.startswith("SIG_")}

# MACKY_GUION lines (macky/guion.hpp, docs/guion.md). src/ may print them in Spanish or in English.
GUION_STEP_RUNNING = re.compile(r"MACKY_GUION (?:paso|step) \d+ (?:va|running) ")
GUION_END = re.compile(r"MACKY_GUION (?:fin|end)\b")


def configure(p):
    p.add_argument("target", help="the .app or the executable")
    p.add_argument("game_args", nargs="*", metavar="args", help="game arguments (after --)")
    p.add_argument("--env", action="append", default=[], metavar="KEY=VALUE", help="environment variable (repeatable)")
    p.add_argument("--log", metavar="PATH", help="where to save stdout+stderr (default /tmp/macky_run/<name>.log)")
    p.add_argument("--until", metavar="REGEX", help="ends with success when a log line matches")
    p.add_argument("--fail", metavar="REGEX", help="ends as a failure when a log line matches")
    p.add_argument("--max", type=float, default=120, metavar="SEC", help="time cap (120)")
    p.add_argument("--idle", type=float, default=0, metavar="SEC", help="hang if the log does not grow in SEC seconds (0 = do not watch)")
    p.add_argument("--keep-running", action="store_true", help="with --until: do not close the game on a match (prints the pid)")
    p.add_argument("--no-lock", action="store_true", help="do not take the shared turn (/tmp/macky_bench.lock)")
    p.add_argument("--wait", type=float, default=600, help="seconds to wait for another session's turn (600)")
    p.add_argument("--tail", type=int, default=6, help="last log lines to show (6)")
    common.add_output_flags(p)


def resolve(target):
    """.app -> Contents/MacOS/<CFBundleExecutable>; otherwise the executable as given."""
    path = common.expand(target)
    if path.endswith(".app") or os.path.isdir(path):
        info = os.path.join(path, "Contents", "Info.plist")
        name = None
        try:
            import plistlib
            with open(info, "rb") as f:
                name = plistlib.load(f).get("CFBundleExecutable")
        except (OSError, ValueError):
            pass
        if not name:
            exes = sorted(glob.glob(os.path.join(path, "Contents", "MacOS", "*")))
            name = os.path.basename(exes[0]) if exes else None
        return os.path.join(path, "Contents", "MacOS", name) if name else None
    return path


def crash_report(name, since):
    """The newest .ips of this process created after `since`: (path, [short lines]) or (None, [])."""
    cand = [p for p in glob.glob(os.path.join(REPORTS, name + "*.ips")) if os.path.getmtime(p) >= since - 1]
    if not cand:
        return None, []
    path = max(cand, key=os.path.getmtime)
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            f.readline()  # one-line JSON header
            body = json.loads(f.read())
    except (OSError, ValueError):
        return path, ["(could not read the report)"]
    exc = body.get("exception", {})
    L = ["exception: %s %s" % (exc.get("type", "?"), exc.get("signal", "")) + (" — %s" % exc["subtype"] if exc.get("subtype") else "")]
    images = [i.get("name") or os.path.basename(i.get("path", "?")) for i in body.get("usedImages", [])]
    threads = body.get("threads", [])
    fi = body.get("faultingThread", 0)
    if 0 <= fi < len(threads):
        for fr in threads[fi].get("frames", [])[:6]:
            img = images[fr["imageIndex"]] if 0 <= fr.get("imageIndex", -1) < len(images) else "?"
            L.append("  %s  %s+%s" % (img, fr.get("symbol", "?"), fr.get("symbolLocation", fr.get("imageOffset", "?"))))
    return path, L


def close(proc, grace=5):
    """SIGTERM to the group (the game saves and exits), then SIGKILL if it does not exit."""
    for sig, wait in ((signal.SIGTERM, grace), (signal.SIGKILL, 3)):
        if proc.poll() is not None:
            return
        try:
            os.killpg(proc.pid, sig)
        except (ProcessLookupError, PermissionError):  # already gone (macOS gives EPERM with the zombie leader)
            return
        try:
            proc.wait(wait)
        except subprocess.TimeoutExpired:
            pass


def watch(proc, log_path, until, fail, maximum, idle):
    """Reads the log while streaming as long as the process runs. -> (reason, matching line or None)."""
    t0 = last = time.monotonic()
    pos, rest = 0, b""
    while True:
        try:
            with open(log_path, "rb") as f:
                f.seek(pos)
                new = f.read()
        except OSError:
            new = b""
        if new:
            pos += len(new)
            last = time.monotonic()
            chunks = (rest + new).split(b"\n")
            rest = chunks.pop()
            for raw in chunks:
                txt = raw.decode("utf-8", errors="replace")
                if fail and fail.search(txt):
                    return "fail", txt
                if until and until.search(txt):
                    return "until", txt
        if proc.poll() is not None:
            if rest:
                txt = rest.decode("utf-8", errors="replace")
                if fail and fail.search(txt):
                    return "fail", txt
                if until and until.search(txt):
                    return "until", txt
            return "exited", None
        now = time.monotonic()
        if idle and now - last >= idle:
            return "idle", None
        if now - t0 >= maximum:
            return "cap", None
        time.sleep(0.2)


def tail(path, n):
    try:
        with open(path, "rb") as f:
            f.seek(0, 2)
            f.seek(max(0, f.tell() - 64 * 1024))
            lines = f.read().decode("utf-8", errors="replace").splitlines()
        return [l[:200] for l in lines[-n:]] if n > 0 else []
    except OSError:
        return []


def script_steps(path):
    """MACKY_GUION lines of the log (macky/guion.hpp, docs/guion.md): start, ok/fail of each step and end. Of the
    "running" lines only the last one stays, and only if the script never reached "end" (it says where it stopped)."""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            every = [l.rstrip("\n") for l in f if l.startswith("MACKY_GUION")]
    except OSError:
        return []
    L = [l for l in every if not GUION_STEP_RUNNING.match(l)]
    if every and not any(GUION_END.match(l) for l in every):
        running = [l for l in every if GUION_STEP_RUNNING.match(l)]
        if running:
            L.append(running[-1] + "   <- stopped here")
    return [l[:220] for l in L]


def run(args):
    exe = resolve(args.target)
    if not exe or not os.path.isfile(exe) or not os.access(exe, os.X_OK):
        print("not an executable nor an .app with an executable: %s" % args.target)
        return 2
    env = dict(os.environ)
    for kv in args.env:
        if "=" not in kv:
            print("--env expects KEY=VALUE: %s" % kv)
            return 2
        k, v = kv.split("=", 1)
        env[k] = v
    try:
        until = re.compile(args.until) if args.until else None
        fail = re.compile(args.fail) if args.fail else None
    except re.error as e:
        print("invalid regex: %s" % e)
        return 2
    name = os.path.basename(exe)
    log_path = common.expand(args.log) if args.log else os.path.join("/tmp/macky_run", name + ".log")
    os.makedirs(os.path.dirname(log_path), exist_ok=True)

    lock = None if args.no_lock else os.environ.get("MACKY_BENCH_LOCK", "/tmp/macky_bench.lock")
    if lock and not take_lock(lock, args.wait):
        print("Another session is building or measuring (%s). Nothing was run; try later, use --wait or --no-lock." % lock)
        return 3
    try:
        return _run(args, exe, name, env, log_path, until, fail)
    finally:
        if lock:
            os.rmdir(lock)


def _run(args, exe, name, env, log_path, until, fail):
    start = time.time()
    with open(log_path, "wb") as out:
        proc = subprocess.Popen([exe] + list(args.game_args), stdout=out, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                env=env, cwd=os.path.dirname(exe), start_new_session=True)
    t0 = time.monotonic()
    reason, line = watch(proc, log_path, until, fail, args.max, args.idle)
    dur = time.monotonic() - t0
    still = False
    if reason == "until" and args.keep_running:
        still = True
    elif proc.poll() is None:
        close(proc)
    code = proc.returncode

    crash_path, crash = (None, [])
    if reason == "exited" and code is not None and code != 0:
        time.sleep(1.5)  # ReportCrash writes the .ips a little after the process dies
        crash_path, crash = crash_report(name, start)

    if reason == "exited":
        if code is not None and code < 0:
            status, bad = "CRASHED with %s" % SIGNALS.get(-code, "signal %d" % -code), True
        elif code:
            status, bad = "exited with code %d" % code, True
        else:
            status, bad = "exited normally (code 0)", bool(until)  # it expected to see --until and did not
            if until:
                status += ", without seeing --until"
    elif reason == "until":
        status, bad = "OK: the log showed --until" + ("; still running (pid %d)" % proc.pid if still else "; closed"), False
    elif reason == "fail":
        status, bad = "FAIL: the log showed --fail; closed", True
    elif reason == "idle":
        status, bad = "HUNG: the log did not grow in %gs; closed" % args.idle, True
    else:
        status, bad = "CAP of %gs reached without finishing; closed" % args.max, bool(until)

    groups, total, _ = mlog.group(mlog.read(log_path))
    errors = sorted([g for g in groups if g["error"]], key=lambda g: (-g["count"], g["first"]))
    rows = mlog.load_symptoms(os.path.join(common.repo_root(), "docs", "sintomas.md")) or []
    found = mlog.matches(errors, rows) if rows else []

    steps = script_steps(log_path)

    def build(full):
        L = ["%s — %s in %.1fs" % (name, status, dur)]
        if line:
            L.append("  line: %s" % line.strip()[:200])
        L.append("log: %s (%d lines, %d error patterns)" % (log_path, total, len(errors)))
        for g in (errors if full else errors[:5]):
            L.append(mlog.fmt_group(g, 400 if full else 140))
        if not full and len(errors) > 5:
            L.append("  ... %d more error patterns (tools/macky log %s)" % (len(errors) - 5, log_path))
        for c in found[: (None if full else 3)]:
            L.append("  sintomas.md:%d  %s" % (c["symptoms_line"], c["symptom"][:100]))
        if crash_path:
            L.append("crash: %s" % crash_path)
            L += ["  " + x for x in crash]
        if steps:
            L.append("script:")
            L += ["  " + x for x in (steps if full else steps[-40:])]
        t = tail(log_path, args.tail)
        if t:
            L.append("last lines:")
            L += ["  " + x for x in t]
        return L

    data = {"executable": exe, "reason": reason, "status": status, "seconds": round(dur, 2), "code": code,
            "pid": proc.pid if still else None, "line": line, "log": log_path, "log_lines": total,
            "errors": errors[:50], "symptoms": found, "script": steps, "crash": {"report": crash_path, "summary": crash}}
    common.emit(args, build(False), build(True), data)
    return 1 if bad else 0
