"""macky function: card of one function of the executable (decompiled code, calls, strings, imports).

Reads <re>/*-decomp-full.c and <re>/xrefs.sqlite without modifying them. Whatever is missing is decompiled on the
fly with tools/ghidra/run.sh, which works on a clone of the project.
"""
import glob
import json
import mmap
import os
import re
import sqlite3
import subprocess
import sys
import tempfile
import urllib.parse

HELP = "Shows one function of the executable: code, who calls it, what it calls, strings and imports."
ALIASES = ("funcion",)
FLAG_ALIASES = {"--sin-ghidra": "--no-ghidra"}

RUN_SH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ghidra", "run.sh")
MAX_LINES = 40
HEADER = re.compile(rb"^// ==== ([0-9a-f]{8,16}) ([^\r\n]*)", re.M)


class Error(Exception):
    pass


def configure(parser):
    parser.add_argument("address", help="0x… (may fall in the middle of a function) or FUN_…")
    parser.add_argument("--re", dest="re_dir", default="re", help="the game's re/ folder (defaults to ./re)")
    parser.add_argument("--full", action="store_true", help="no trimming")
    parser.add_argument("--json", action="store_true", help="JSON output with everything")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--ghidra", action="store_true", help="ignores the exports and decompiles with Ghidra")
    group.add_argument("--no-ghidra", action="store_true", help="never opens Ghidra")


def parse_address(text):
    m = re.fullmatch(r"(?:FUN_|thunk_FUN_|LAB_|0[xX])?([0-9a-fA-F]{1,16})", text.strip())
    if not m:
        raise Error("invalid address: %s" % text)
    return int(m.group(1), 16)


def hexa(n):
    return "%08x" % n


# ---------- .c export ----------

def find_export(re_dir):
    """Path of the newest export, or None."""
    paths = glob.glob(os.path.join(glob.escape(re_dir), "*-decomp-full.c"))
    return max(paths, key=os.path.getmtime) if paths else None


def read_from_export(path, entry):
    """C code of the function that starts at `entry`, or None. Bisection over mmap: does not load the file."""
    if os.path.getsize(path) == 0:
        return None
    with open(path, "rb") as fh, mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ) as mm:
        lo, hi = 0, len(mm)
        while lo < hi:
            mid = (lo + hi) // 2
            m = HEADER.search(mm, mid)
            if m is None or m.start() >= hi:
                hi = mid
            elif int(m.group(1), 16) < entry:
                lo = m.end()
            else:
                hi = mid
        m = HEADER.search(mm, lo)
        if m is None or int(m.group(1), 16) != entry:
            # Export not in numeric order: linear search.
            mark = b"// ==== %s " % hexa(entry).encode()
            i = 0 if mm[:len(mark)] == mark else mm.find(b"\n" + mark) + 1
            if i == 0 and mm[:len(mark)] != mark:
                return None
            m = HEADER.search(mm, i)
        nxt = mm.find(b"\n// ==== ", m.end())
        body = mm[m.end():nxt if nxt >= 0 else len(mm)]
    return body.decode("utf-8", "replace").strip("\r\n")


# ---------- xrefs.sqlite ----------

def open_sqlite(re_dir):
    path = os.path.join(os.path.abspath(re_dir), "xrefs.sqlite")
    if not os.path.isfile(path):
        return None
    try:
        db = sqlite3.connect("file:%s?mode=ro" % urllib.parse.quote(path), uri=True)
        db.execute("SELECT addr FROM functions LIMIT 1")
        return db
    except sqlite3.DatabaseError as e:
        print("warning: could not read %s: %s" % (path, e), file=sys.stderr)
        return None


def resolve(db, addr):
    """(entry, certain). With the ranges table it is exact; without it, known sites and the size are used."""
    h = hexa(addr)
    if db.execute("SELECT 1 FROM functions WHERE addr=?", (h,)).fetchone():
        return addr, True
    if db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ranges'").fetchone():
        # Column names (ini, fin) are the on-disk schema written by tools/ghidra/build_xrefs.py.
        f = db.execute("SELECT func, fin FROM ranges WHERE length(ini)=? AND ini<=? ORDER BY ini DESC LIMIT 1",
                       (len(h), h)).fetchone()
        if f and int(f[1], 16) >= addr:
            return int(f[0], 16), True
        return None, True
    for table, col in (("calls", "caller"), ("string_refs", "func"), ("import_refs", "func")):
        f = db.execute("SELECT %s FROM %s WHERE site=? AND %s<>'' LIMIT 1" % (col, table, col), (h,)).fetchone()
        if f:
            return int(f[0], 16), True
    f = db.execute("SELECT addr, size FROM functions WHERE length(addr)=? AND addr<=? ORDER BY addr DESC LIMIT 1",
                   (len(h), h)).fetchone()
    if not f:
        return None, False
    # size adds up bytes: if the body has holes, the range can lie. That is why it is never certain.
    return (int(f[0], 16), False) if addr < int(f[0], 16) + int(f[1]) else (None, False)


def sqlite_data(db, entry):
    h = hexa(entry)
    f = db.execute("SELECT name, namespace, size, thunk FROM functions WHERE addr=?", (h,)).fetchone()
    if f is None:
        return None

    def neighbors(col, other):
        q = ("SELECT c.%s, COALESCE(f.name,''), COUNT(*), MIN(c.site) FROM calls c LEFT JOIN functions f ON f.addr=c.%s "
             "WHERE c.%s=? GROUP BY c.%s ORDER BY COUNT(*) DESC, c.%s" % (other, other, col, other, other))
        return [{"addr": a, "name": n, "count": v, "site": s} for a, n, v, s in db.execute(q, (h,))]

    return {
        "addr": h, "name": f[0], "namespace": f[1], "bytes": int(f[2] or 0), "thunk": bool(int(f[3] or 0)),
        "callers": neighbors("callee", "caller"), "calls": neighbors("caller", "callee"),
        "strings": [{"addr": a, "text": t or "", "site": s} for a, t, s in db.execute(
            "SELECT r.str_addr, s.str, MIN(r.site) FROM string_refs r LEFT JOIN strings s ON s.addr=r.str_addr "
            "WHERE r.func=? GROUP BY r.str_addr ORDER BY MIN(r.site)", (h,))],
        "imports": [{"name": i, "count": v} for i, v in db.execute(
            "SELECT import, COUNT(DISTINCT site) FROM import_refs WHERE func=? GROUP BY import ORDER BY import", (h,))],
        "vtables": [{"class": c, "addr": v, "slot": s} for c, v, s in db.execute(
            "SELECT class, vtable, slot FROM vtables WHERE func=? ORDER BY vtable, slot", (h,))],
    }


# ---------- Ghidra ----------

def has_project(re_dir):
    return any(os.path.isdir(os.path.join(re_dir, p)) for p in ("ghidra-full", "ghidra-proj"))


def from_ghidra(re_dir, addr):
    """Card and code from Ghidra, or (None, None) if no function contains the address."""
    if not has_project(re_dir):
        raise Error("no Ghidra project in %s: run tools/ghidra/import.sh" % re_dir)
    print("decompiling with Ghidra…", file=sys.stderr)
    with tempfile.TemporaryDirectory(prefix="macky-function.") as tmp:
        out = os.path.join(tmp, "f.tsv")
        p = subprocess.run([RUN_SH, "--re", re_dir, "DumpFunction.java", out, hexa(addr)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, errors="replace")
        if p.returncode != 0 or not os.path.isfile(out):
            raise Error("Ghidra failed: %s" % (p.stderr.strip() or "no detail"))
        with open(out, encoding="utf-8", errors="replace") as fh:
            return read_tsv(fh.read())


def read_tsv(text):
    head, _, code = text.partition("@@C\n")
    d, neighbors, strs, imps = None, {"caller": {}, "callee": {}}, {}, {}
    for line in head.splitlines():
        c = line.split("\t")
        if c[0] == "func":
            d = {"addr": c[1], "name": c[2], "namespace": c[3], "bytes": int(c[4]), "thunk": c[5] == "1"}
        elif c[0] in neighbors:
            v = neighbors[c[0]].setdefault(c[1], {"addr": c[1], "name": c[2], "count": 0, "site": c[3]})
            v["count"] += 1
        elif c[0] == "string":
            strs.setdefault(c[1], {"addr": c[1], "text": c[2], "site": c[3]})
        elif c[0] == "import":
            imps.setdefault(c[1], set()).add(c[2])
    if d is None:
        return None, None

    def ordered(v):
        return sorted(v.values(), key=lambda x: (-x["count"], x["addr"]))

    d.update(callers=ordered(neighbors["caller"]), calls=ordered(neighbors["callee"]), strings=list(strs.values()),
             imports=[{"name": n, "count": len(s)} for n, s in sorted(imps.items())], vtables=[])
    return d, code.strip("\r\n")


# ---------- query and output ----------

def query(re_dir, addr, force_ghidra=False, no_ghidra=False):
    if not os.path.isdir(re_dir):
        raise Error("%s does not exist (use --re <game>/re)" % re_dir)
    card = code = None
    warnings = []
    if not force_ghidra:
        db = open_sqlite(re_dir)
        export = find_export(re_dir)
        entry, certain = addr, True
        if db is not None:
            try:
                entry, certain = resolve(db, addr)
                if entry is not None:
                    card = sqlite_data(db, entry)
            except sqlite3.DatabaseError as e:
                warnings.append("xrefs.sqlite could not be queried: %s" % e)
                entry, certain, card = addr, True, None
            finally:
                db.close()
        if export and entry is not None:
            code = read_from_export(export, entry)
        if card and not certain:
            warnings.append("function inferred from its size (xrefs.sqlite has no ranges table); confirm with --ghidra")
        # With an exact xrefs that says "no function", Ghidra would say the same.
        if card is None and entry is None and certain:
            return None
    if (card is None or code is None) and not no_ghidra:
        reason = None
        try:
            f2, c2 = from_ghidra(re_dir, addr)
        except Error as e:
            if card is None and code is None:
                raise
            f2 = c2 = None
            reason = str(e)
        if f2 is not None:
            # Ghidra's card wins if the sqlite one belongs to another function.
            if card is None or card["addr"] != f2["addr"]:
                card, warnings = f2, []
            code = c2
        elif reason:
            warnings.append(reason.splitlines()[0])
    if card is None and code is None:
        return None
    if card is None:
        warnings.append("no xrefs.sqlite: no calls, strings or imports")
        card = {"addr": hexa(addr), "name": "FUN_" + hexa(addr), "namespace": "", "bytes": 0, "thunk": False,
                "callers": [], "calls": [], "strings": [], "imports": [], "vtables": []}
    if code is None:
        warnings.append("no decompiled code")
    card.update(query=hexa(addr), code=code, warnings=warnings)
    return card


def render(f, full=False):
    name = (f["namespace"] + "::" if f["namespace"] else "") + f["name"]
    lines = ["0x%s %s%s%s" % (f["addr"], name, " · %d bytes" % f["bytes"] if f["bytes"] else "",
                              " · thunk" if f["thunk"] else "")]
    if f["query"] != f["addr"]:
        lines[0] += " (contains 0x%s)" % f["query"]
    lines += ["warning: " + a for a in f["warnings"]]

    def section(title, rows, cap):
        if not rows:
            return
        n = len(rows) if full else cap
        lines.append("%s (%d):" % (title, len(rows)))
        lines.extend("  " + x for x in rows[:n])
        if len(rows) > n:
            lines.append("  … %d more" % (len(rows) - n))

    def neighbor(v):
        return "0x%s %s%s" % (v["addr"], v["name"], " ×%d" % v["count"] if v["count"] > 1 else "")

    def short(s):
        s = json.dumps(s, ensure_ascii=False)
        return s if full or len(s) <= 90 else s[:89] + "…"

    section("called by", [neighbor(v) for v in f["callers"]], 5)
    section("calls", [neighbor(v) for v in f["calls"]], 5)
    section("strings", ["0x%s %s" % (s["addr"], short(s["text"])) for s in f["strings"]], 4)
    if f["imports"]:
        names = [i["name"] for i in f["imports"]]
        n = len(names) if full else 8
        lines.append("imports (%d): %s%s" % (len(names), ", ".join(names[:n]), ", …" if len(names) > n else ""))
    section("vtables", ["%s slot %s" % (v["class"], v["slot"]) for v in f["vtables"]], 2)
    if f["code"]:
        cod = [x for x in f["code"].split("\n") if x.strip()]
        lines.append("code (%d lines):" % len(cod))
        room = MAX_LINES - len(lines) - 1
        if full or len(cod) <= room:
            lines += cod
        else:
            lines += cod[:max(room, 0)] + ["… %d more lines: use --full" % (len(cod) - max(room, 0))]
    return "\n".join(lines)


def run(args):
    try:
        f = query(args.re_dir, parse_address(args.address), args.ghidra, args.no_ghidra)
    except Error as e:
        print("macky function: %s" % e, file=sys.stderr)
        return 2
    if f is None:
        print("macky function: no function contains %s" % args.address, file=sys.stderr)
        return 1
    print(json.dumps(f, ensure_ascii=False, indent=2) if args.json else render(f, args.full))
    return 0
