"""macky sweep: translates a folder of shaders a game has already used and compares two sweeps.

Runs `macky_formats shaders d3d9|dxil <folder>` (macky-core's D3D9 translator, or metal-shaderconverter
for DXIL/DXBC/.hlslc) and keeps one TSV per sweep OUTSIDE the repo, by default in
~/Library/Application Support/MackyGames/barridos/<game>/<label>.tsv. Metadata only: input hash, status,
reason, output hash (MSL or metallib) and ms; not a single byte of the game.
"""
import datetime
import os
import re
import subprocess
import sys

from . import common

HELP = "Shader sweep: translates a folder (D3D9 or DXIL) and compares two sweeps to spot regressions."
ALIASES = ("barrido",)
FLAG_ALIASES = {"--juego": "--game", "--etiqueta": "--label", "--destino": "--dest"}
SUBCOMMAND_ALIASES = {"correr": "run", "resumen": "summary", "comparar": "compare"}

# Header written by macky_formats (--tsv). The old one is still read so earlier sweeps stay comparable.
HEADERS = ("# macky-sweep 1", "# macky-barrido 1")
COLUMNS = ["hash", "name", "stage", "profile", "status", "reason", "out_hash", "ms"]
LIST_LIMIT = 10
# On-disk layout (unchanged on purpose: earlier sweeps live there).
SWEEPS_DIR = "~/Library/Application Support/MackyGames/barridos"
NO_GAME = "sin-juego"


def configure(p):
    sub = p.add_subparsers(dest="action", metavar="<action>")

    c = sub.add_parser("run", help="translate a folder of shaders and save the sweep")
    c.add_argument("kind", choices=["d3d9", "dxil"], help="d3d9: SM1-3 bytecode or asm; dxil: DXBC/DXIL or .hlslc")
    c.add_argument("folder", help="folder with the shaders (read-only); e.g. <cache>/bytecode of a D3D9 game")
    c.add_argument("--game", default="", help="game name: folder of sweeps (default '%s')" % NO_GAME)
    c.add_argument("--label", default="", help="sweep name (default UTC date and time)")
    c.add_argument("--dest", default="", help="folder of sweeps (default %s/<game>)" % SWEEPS_DIR)
    c.add_argument("--msl-dir", default="", help="also keep each shader's MSL / metallib (outside the repo)")
    c.add_argument("--metal", action="store_true", help="d3d9: also compile each MSL with Metal (slower)")
    c.add_argument("--msc", default="", help="dxil: path of metal-shaderconverter (else $MACKY_MSC_BIN, PATH, /usr/local/bin)")
    c.add_argument("--bin", default="", help="macky_formats (else $MACKY_FORMATOS_BIN or build/macky_formats)")
    common.add_output_flags(c)

    r = sub.add_parser("summary", help="count a sweep by status and reason")
    r.add_argument("sweep", help=".tsv file, or label inside --game / --dest")
    r.add_argument("--game", default="")
    r.add_argument("--dest", default="")
    common.add_output_flags(r)

    k = sub.add_parser("compare", help="compare two sweeps; exits with 1 if there are regressions")
    k.add_argument("sweeps", nargs="*", help="BEFORE AFTER (files or labels); with no arguments, the two newest of --game")
    k.add_argument("--game", default="")
    k.add_argument("--dest", default="")
    common.add_output_flags(k)


# ---- Paths ------------------------------------------------------------------------------------

def sweeps_folder(game="", dest=""):
    if dest:
        return common.expand(dest)
    return os.path.join(os.path.expanduser(SWEEPS_DIR), game or NO_GAME)


def inside_repo(path):
    root = os.path.realpath(common.repo_root())
    real = os.path.realpath(path)
    return real == root or real.startswith(root + os.sep)


def resolve_sweep(ref, game="", dest=""):
    """An existing .tsv file, or <sweeps folder>/<ref>[.tsv]."""
    cand = [common.expand(ref)]
    base = sweeps_folder(game, dest)
    cand += [os.path.join(base, ref), os.path.join(base, ref + ".tsv")]
    for c in cand:
        if os.path.isfile(c):
            return c
    raise FileNotFoundError("cannot find the sweep '%s' (looked in %s)" % (ref, base))


def find_formats(explicit=""):
    candidates = [explicit, os.environ.get("MACKY_FORMATOS_BIN", ""), os.path.join(common.repo_root(), "build", "macky_formats")]
    for p in candidates:
        if p and os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return ""


# ---- Reading and analysis ---------------------------------------------------------------------

def read_sweep(path):
    """(meta, rows): meta = {'kind', 'tool', 'os'}; rows = list of dicts with COLUMNS (ms as float)."""
    meta, rows = {}, []
    with open(path, encoding="utf-8") as f:
        first = f.readline().rstrip("\n")
        if first not in HEADERS:
            raise ValueError("%s is not a macky sweep (missing '%s')" % (path, HEADERS[0]))
        for line in f:
            line = line.rstrip("\n")
            if not line:
                continue
            if line.startswith("# "):
                k, _, v = line[2:].partition(" ")
                meta[k] = v
                continue
            cells = line.split("\t")
            if cells == COLUMNS:
                continue
            if len(cells) != len(COLUMNS):
                raise ValueError("%s: row with %d columns (expected %d): %.60s" % (path, len(cells), len(COLUMNS), line))
            row = dict(zip(COLUMNS, cells))
            try:
                row["ms"] = float(row["ms"])
            except ValueError:
                row["ms"] = 0.0
            rows.append(row)
    return meta, rows


def normalize_reason(reason):
    m = re.sub(r"0x[0-9a-fA-F]+", "<hex>", reason)
    m = re.sub(r"\b[0-9a-fA-F]{12,}\b", "<hex>", m)
    m = re.sub(r"\d+", "<n>", m)
    return m


def summarize(meta, rows):
    by_status, reasons = {}, {}
    for f in rows:
        by_status[f["status"]] = by_status.get(f["status"], 0) + 1
        if f["status"] != "ok":
            k = (f["status"], normalize_reason(f["reason"]))
            m = reasons.setdefault(k, {"status": f["status"], "reason": k[1], "count": 0, "sample": f["name"]})
            m["count"] += 1
    ordered = sorted(reasons.values(), key=lambda m: (-m["count"], m["reason"]))
    return {"meta": meta, "total": len(rows), "by_status": by_status, "reasons": ordered,
            "ms_total": round(sum(f["ms"] for f in rows), 2)}


def compare_rows(a, b):
    """Classifies by input hash (the same shader in both sweeps)."""
    ia = {f["hash"]: f for f in a}
    ib = {f["hash"]: f for f in b}
    r = {k: [] for k in ("regressions", "fixed", "new_failures", "msl_changed", "reason_changed",
                         "newly_skipped", "new_ok", "gone", "same")}
    for h, fb in ib.items():
        fa = ia.get(h)
        if fa is None:
            if fb["status"] == "failed":
                r["new_failures"].append(fb)
            elif fb["status"] == "ok":
                r["new_ok"].append(fb)
            continue
        sa, sb = fa["status"], fb["status"]
        if sa == "ok" and sb == "failed":
            r["regressions"].append({"before": fa, "after": fb})
        elif sa == "failed" and sb == "ok":
            r["fixed"].append({"before": fa, "after": fb})
        elif sa == "ok" and sb == "skipped":
            r["newly_skipped"].append({"before": fa, "after": fb})
        elif sa == "ok" and sb == "ok" and fa["out_hash"] != fb["out_hash"]:
            r["msl_changed"].append({"before": fa, "after": fb})
        elif sa == "failed" and sb == "failed" and fa["reason"] != fb["reason"]:
            r["reason_changed"].append({"before": fa, "after": fb})
        else:
            r["same"].append(fb)
    for h, fa in ia.items():
        if h not in ib:
            r["gone"].append(fa)
    for k in r:
        r[k].sort(key=lambda x: (x.get("after", x)["name"], x.get("after", x)["hash"]))
    return r


# ---- Actions ----------------------------------------------------------------------------------

def summary_lines(res, title):
    L = ["%s: %d shaders, tool %s, os %s" % (title, res["total"], res["meta"].get("tool", "?"), res["meta"].get("os", "?"))]
    L.append("  " + ", ".join("%s %d" % (k, res["by_status"][k]) for k in sorted(res["by_status"])) + ("  (%.0f ms in total)" % res["ms_total"]))
    for m in res["reasons"]:
        L.append("  %4d %-8s %s   (e.g. %s)" % (m["count"], m["status"], m["reason"], m["sample"]))
    return L


def action_run(args):
    folder = common.expand(args.folder)
    if not os.path.isdir(folder):
        sys.stderr.write("macky sweep: not a folder: %s\n" % folder)
        return 2
    dest = sweeps_folder(args.game, args.dest)
    if inside_repo(dest) or (args.msl_dir and inside_repo(common.expand(args.msl_dir))):
        sys.stderr.write("macky sweep: sweeps and their outputs go outside the repo (use another --dest / --msl-dir)\n")
        return 2
    binary = find_formats(args.bin)
    if not binary:
        sys.stderr.write("macky sweep: macky_formats is missing: cmake --build build --target macky_formats (or --bin / $MACKY_FORMATOS_BIN)\n")
        return 2
    label = args.label or datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S")
    if not re.fullmatch(r"[A-Za-z0-9._-]+", label):
        sys.stderr.write("macky sweep: the label only allows letters, digits, . _ -\n")
        return 2
    os.makedirs(dest, exist_ok=True)
    path = os.path.join(dest, label + ".tsv")
    cmd = [binary, "shaders", args.kind, folder, "--tsv", path]
    if args.msl_dir:
        cmd += ["--msl-dir", common.expand(args.msl_dir)]
    if args.metal and args.kind == "d3d9":
        cmd.append("--metal")
    if args.msc and args.kind == "dxil":
        cmd += ["--msc", common.expand(args.msc)]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if p.returncode != 0:
        sys.stderr.write("macky sweep: macky_formats failed (%d): %s\n" % (p.returncode, p.stderr.strip()[-400:]))
        return 2
    meta, rows = read_sweep(path)
    res = summarize(meta, rows)
    L = summary_lines(res, label)
    L.append("Sweep saved to %s" % path)
    common.emit(args, L, L, dict(res, file=path))
    return 0


def action_summary(args):
    try:
        path = resolve_sweep(args.sweep, args.game, args.dest)
        meta, rows = read_sweep(path)
    except (OSError, ValueError) as e:
        sys.stderr.write("macky sweep: %s\n" % e)
        return 2
    res = summarize(meta, rows)
    L = summary_lines(res, os.path.basename(path))
    common.emit(args, L, L, dict(res, file=path))
    return 0


def section(title, items, formatter, full):
    if not items:
        return []
    L = ["%s (%d)" % (title, len(items))]
    for it in (items if full else items[:LIST_LIMIT]):
        L.append("  " + formatter(it))
    if not full and len(items) > LIST_LIMIT:
        L.append("  ... %d more (--full)" % (len(items) - LIST_LIMIT))
    return L


def action_compare(args):
    try:
        if len(args.sweeps) == 2:
            paths = [resolve_sweep(x, args.game, args.dest) for x in args.sweeps]
        elif not args.sweeps:
            base = sweeps_folder(args.game, args.dest)
            every = sorted(f for f in os.listdir(base) if f.endswith(".tsv")) if os.path.isdir(base) else []
            if len(every) < 2:
                raise FileNotFoundError("two sweeps are needed in %s (there are %d)" % (base, len(every)))
            paths = [os.path.join(base, f) for f in sorted(every, key=lambda f: os.path.getmtime(os.path.join(base, f)))[-2:]]
        else:
            raise ValueError("pass two sweeps (BEFORE AFTER) or none")
        ma, a = read_sweep(paths[0])
        mb, b = read_sweep(paths[1])
    except (OSError, ValueError) as e:
        sys.stderr.write("macky sweep: %s\n" % e)
        return 2
    if ma.get("kind") != mb.get("kind"):
        sys.stderr.write("macky sweep: they are of different kinds (%s and %s)\n" % (ma.get("kind"), mb.get("kind")))
        return 2
    c = compare_rows(a, b)
    name = lambda it: (it.get("after", it))["name"]
    f_row = lambda it: "%s  %s" % (name(it), (it.get("after", it))["reason"])
    f_change = lambda it: "%s  %s -> %s" % (name(it), it["before"]["out_hash"][:12], it["after"]["out_hash"][:12])
    f_reason = lambda it: "%s  «%s» -> «%s»" % (name(it), it["before"]["reason"], it["after"]["reason"])
    f_simple = lambda it: "%s  %s" % (name(it), (it.get("after", it))["status"])
    full = args.full
    L = ["BEFORE %s  (tool %s, os %s, %d shaders)" % (os.path.basename(paths[0]), ma.get("tool", "?"), ma.get("os", "?"), len(a)),
         "AFTER  %s  (tool %s, os %s, %d shaders)" % (os.path.basename(paths[1]), mb.get("tool", "?"), mb.get("os", "?"), len(b))]
    if ma.get("tool") == mb.get("tool"):
        L.append("Same translator / converter: an output change with the same identity deserves a look.")
    L.append("regressions %d, fixed %d, new failures %d, MSL changed %d, same %d" % (
        len(c["regressions"]), len(c["fixed"]), len(c["new_failures"]), len(c["msl_changed"]), len(c["same"])))
    L += section("REGRESSIONS (translated, now fails)", c["regressions"], lambda it: "%s  %s" % (name(it), it["after"]["reason"]), full)
    L += section("New failures (not in BEFORE)", c["new_failures"], f_row, full)
    L += section("Fixed (failed, now translates)", c["fixed"], lambda it: "%s  before: %s" % (name(it), it["before"]["reason"]), full)
    L += section("Output changed (translates in both, different MSL/metallib)", c["msl_changed"], f_change, full)
    L += section("Failure reason changed", c["reason_changed"], f_reason, full)
    L += section("Skipped now (translated before)", c["newly_skipped"], f_simple, full)
    L += section("Only in AFTER and they translate", c["new_ok"], f_simple, full)
    L += section("Only in BEFORE", c["gone"], f_simple, full)
    data = {"before": paths[0], "after": paths[1], "meta_before": ma, "meta_after": mb,
            "counts": {k: len(v) for k, v in c.items()}, "detail": c}
    common.emit(args, L, L, data)
    return 1 if c["regressions"] else 0


def run(args):
    actions = {"run": action_run, "summary": action_summary, "compare": action_compare}
    if args.action not in actions:
        sys.stderr.write("macky sweep: choose an action: run, summary or compare\n")
        return 2
    return actions[args.action](args)
