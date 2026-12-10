"""macky gaps: the .exe imports against what macky-core implements (read from src/)."""
import os

from . import catalog, common, pe, shims

HELP = "Compares an .exe's imports with macky-core's real shims: implemented, partial/stub or missing."
ALIASES = ("brechas",)
FLAG_ALIASES = {"--raiz": "--root"}

ORDER = ("missing", "stub", "partial", "implemented")
COM_DX = ("d3d8", "d3d9", "d3d10", "d3d11", "d3d12", "ddraw", "dsound", "dinput", "dinput8", "dxgi", "xaudio2", "xinput")


def configure(p):
    p.add_argument("exe", help="path of the .exe (read-only)")
    p.add_argument("--root", metavar="FOLDER", help="macky-core to read (defaults to this repo)")
    common.add_output_flags(p)


def classify_imports(img, res, ordinals):
    arch = "x64" if img.is64 else "x86"
    rows = []
    for i in img.imports:
        dll, fn, ordn = i["dll"], i["name"], i["ordinal"]
        name = fn
        if fn is None:
            if arch == "x86":
                name = (ordinals.get(dll) or {}).get(ordn)
            else:
                name = "#%d" % ordn if shims.lookup(res, "x64", dll, "#%d" % ordn) else None
        row = {"dll": dll, "function": fn or "#%d" % ordn, "delayed": i["delayed"], "ordinal": ordn}
        if not catalog.is_system(dll):
            row.update(status="foreign", reason="not a Windows DLL (the game's own or third-party; the loader loads it or another module covers it)")
        else:
            info = shims.lookup(res, arch, dll, name) if name else None
            if info is None:
                row.update(status="missing", reason="no registered handler" if name else "import by ordinal with no known name")
            else:
                row.update(status=info["status"], where="%s:%d" % (info["file"], info["line"]))
                if info.get("note"):
                    row["note"] = info["note"]
            if i["delayed"] and arch == "x86":
                row["shim_status"] = row["status"]
                row.update(status="missing", reason="delay-load: the x86 loader (pe_loader.cpp) does not read that directory")
        rows.append(row)
    return rows


def _group(rows, status):
    by = {}
    for r in rows:
        if r["status"] == status:
            by.setdefault(r["dll"], []).append(r["function"])
    return by


def _group_lines(by, max_dll, max_fn):
    L = []
    dlls = sorted(by, key=lambda d: (-len(by[d]), d))
    for d in dlls[:max_dll]:
        n = sorted(by[d])
        L.append("  %s (%d): %s%s" % (d, len(n), ", ".join(n[:max_fn]), " +%d" % (len(n) - max_fn) if len(n) > max_fn else ""))
    if len(dlls) > max_dll:
        L.append("  ... %d more DLLs" % (len(dlls) - max_dll))
    return L


def report(img, name, rows, res):
    count = {}
    for r in rows:
        count[r["status"]] = count.get(r["status"], 0) + 1
    arch = "x64" if img.is64 else "x86"
    total = len(rows)
    hdr = "%s (%s): %d imports  implemented %d | stub %d | partial %d | missing %d | foreign DLL %d" % (
        name, arch, total, count.get("implemented", 0), count.get("stub", 0), count.get("partial", 0),
        count.get("missing", 0), count.get("foreign", 0))
    base = ["Source: %d %s handlers read from src/ (%d registrations; %d unresolved). Matched by name%s." % (
        len(res[arch]), arch, res["registrations"], len(res["unresolved"]), "" if arch == "x64" else " of function, without telling DLLs apart")]

    def block(full):
        L = [hdr] + base
        tf, tn = (10 ** 6, 10 ** 6) if full else (7, 8)
        missing = _group(rows, "missing")
        if missing:
            L.append("MISSING (%d):" % count["missing"])
            L += _group_lines(missing, tf, tn)
            delay = sorted({r["function"] for r in rows if r.get("reason", "").startswith("delay-load")})
            if delay:
                L.append("  of them, delay-load on x86 (the loader does not read them, even with a handler): %d" % len(delay))
        for st, tag in (("stub", "STUB (the handler only returns a constant; that can be correct)"), ("partial", "PARTIAL (the handler declares something unsupported)")):
            g = _group(rows, st)
            if g:
                L.append("%s (%d):" % (tag, count[st]))
                L += _group_lines(g, tf if full else 3, tn if full else 6)
        foreign = _group(rows, "foreign")
        if foreign:
            L.append("Foreign DLL (%d imports, not counted as missing):" % count["foreign"])
            L += _group_lines(foreign, tf, 4 if not full else tn)
        dx = sorted({r["dll"] for r in rows if any(r["dll"].startswith(c) for c in COM_DX)})
        if dx:
            L.append("DirectX/COM (%s): the imports only show the entry function; calls to COM methods (IDirect3DDevice9::..., vtables) do NOT appear in the import table and are not measured here." % ", ".join(dx))
        L.append("Limits: LoadLibrary/GetProcAddress at run time are not seen; 'implemented' = there is a handler, not that it is faithful to the original.")
        if full:
            L.append("Detail (status function @ source):")
            for r in sorted(rows, key=lambda r: (ORDER.index(r["status"]) if r["status"] in ORDER else 9, r["dll"], r["function"])):
                L.append("  %-12s %s!%s %s" % (r["status"], r["dll"], r["function"], r.get("where") or r.get("reason", "")))
        return L
    return block(False), block(True), count


def run(args):
    path = common.expand(args.exe)
    try:
        f, img = pe.open_pe(path)
    except OSError as e:
        print("could not read %s: %s" % (path, e))
        return 2
    except pe.PeError as e:
        print("%s: %s" % (path, e))
        return 2
    with f:
        if img.machine not in (0x14C, 0x8664):
            print("%s: architecture %s; macky-core only translates x86 and x64" % (path, img.arch))
            return 2
        root = common.expand(args.root) if args.root else common.repo_root()
        res = shims.extract(root)
        rows = classify_imports(img, res, shims.x86_ordinals(root))
        short, full, count = report(img, os.path.basename(path), rows, res)
        data = {"file": path, "architecture": img.arch, "summary": count, "imports": rows,
                "source": {"handlers": len(res["x64" if img.is64 else "x86"]), "registrations": res["registrations"],
                           "unresolved": res["unresolved"]}, "warnings": img.warnings}
    common.emit(args, short, full, data)
    return 0
