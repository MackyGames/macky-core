"""macky analyze: short summary of a Windows .exe (read-only) and the analysis template."""
import datetime
import os

from . import catalog, common, pe

HELP = "Summarizes an .exe (PE32/PE32+): hash, sections, packer/DRM, imports and APIs; --output writes the analysis template."
ALIASES = ("analizar",)


def configure(p):
    p.add_argument("exe", help="path of the .exe (read-only)")
    p.add_argument("--dlls", metavar="FOLDER", help="game folder: marks which imported DLLs ship with it")
    common.add_output_flags(p)


def _flags(f):
    return ("R" if f & pe.FLAG_READ else "-") + ("W" if f & pe.FLAG_WRITE else "-") + ("X" if f & pe.FLAG_EXEC else "-")


def hints(img, total_imports):
    """List of (text, evidence). Packer or DRM hints: never claims."""
    res = []
    for s in img.sections:
        mark = catalog.PACKER_SECTIONS.get(s["name"].lower())
        if mark:
            res.append(("section '%s' typical of %s" % (s["name"], mark),
                        "section header @0x%x" % s["header_off"]))
    for s in img.sections:
        ex = s["flags"] & pe.FLAG_EXEC
        if ex and s["entropy"] is not None and s["entropy"] >= 7.2 and s["read"] > 4096:
            res.append(("executable section '%s' with entropy %.2f (>=7.2: compressed or encrypted)" % (s["name"], s["entropy"]),
                        "Shannon entropy of %d bytes from @0x%x" % (s["read"], s["rawptr"])))
        if ex and s["rawsize"] == 0 and s["vsize"] > 0:
            res.append(("executable section '%s' with no data on disk (filled at run time)" % s["name"],
                        "RawSize=0, VirtualSize=0x%x" % s["vsize"]))
    wx = [s for s in img.sections if s["flags"] & pe.FLAG_EXEC and s["flags"] & pe.FLAG_WRITE]
    if wx:
        res.append(("sections both writable and executable: %s" % ", ".join(s["name"] for s in wx),
                    "section flags @0x%x..." % wx[0]["header_off"]))
    ep_sec = img.section_of_rva(img.entry_rva)
    if ep_sec is None:
        res.append(("the entry point 0x%x falls in no section" % img.entry_rva, "AddressOfEntryPoint"))
    elif img.sections and ep_sec is not img.sections[0] and not (ep_sec["flags"] & pe.FLAG_EXEC and ep_sec["name"].lower() in (".text", "code")):
        res.append(("the entry point is in '%s', not in the first section nor in .text" % ep_sec["name"],
                    "AddressOfEntryPoint=0x%x" % img.entry_rva))
    if total_imports <= 8 and img.sections:
        res.append(("only %d imports: typical of an executable that resolves the rest with LoadLibrary/GetProcAddress" % total_imports,
                    "import directory"))
    if img.tls_callbacks:
        res.append(("%d TLS callbacks (they run before the entry point; protectors and anti-cheats use them)" % len(img.tls_callbacks),
                    "TLS directory, callbacks " + ", ".join("0x%x" % c for c in img.tls_callbacks[:4])))
    if img.overlay > max(1 << 20, img.size // 4):
        res.append(("%.1f MB overlay after the last section (appended data, sometimes a packer or installer)" % (img.overlay / 1048576.0),
                    "from @0x%x" % img.overlay_off))
    return res


def analyze_pe(f, img, dlls_folder=None):
    by_dll = {}
    for i in img.imports:
        by_dll.setdefault(i["dll"], []).append(i)
    cats = {}
    for i in img.imports:
        for c in catalog.categories_of(i["dll"], i["name"]):
            cats.setdefault(c, []).append("%s!%s" % (i["dll"], i["name"] or "#%d" % i["ordinal"]))
    for dll in by_dll:  # a dedicated DLL counts even if it is only imported by ordinal
        for c in catalog.categories_of(dll, None):
            cats.setdefault(c, [])
    present = {}
    if dlls_folder:
        try:
            names = {n.lower(): n for n in os.listdir(dlls_folder)}
        except OSError as e:
            names = {}
            img.warnings.append("--dlls: %s" % e)
        for dll in by_dll:
            n = names.get(dll)
            if n:
                try:
                    present[dll] = os.path.getsize(os.path.join(dlls_folder, n))
                except OSError:
                    pass
    ts = None
    if img.timestamp:
        try:
            ts = datetime.datetime.fromtimestamp(img.timestamp, datetime.timezone.utc).strftime("%Y-%m-%d")
        except (OverflowError, OSError, ValueError):
            ts = None
    ep_sec = img.section_of_rva(img.entry_rva)
    return {
        "file": os.path.abspath(f.path), "size": f.size, "sha256": f.sha256(),
        "format": img.kind, "architecture": img.arch, "machine": img.machine,
        "subsystem": pe.SUBSYSTEMS.get(img.subsystem, str(img.subsystem)),
        "is_dll": bool(img.characteristics & 0x2000),
        "image_base": img.image_base, "entry_rva": img.entry_rva, "entry_section": ep_sec["name"] if ep_sec else None,
        "timestamp_utc": ts, "off_machine": img.pe_off + 4,
        "sections": [{k: s[k] for k in ("name", "vaddr", "vsize", "rawptr", "rawsize", "flags", "entropy", "header_off")} for s in img.sections],
        "imports": [{"dll": i["dll"], "name": i["name"], "ordinal": i["ordinal"], "delayed": i["delayed"]} for i in img.imports],
        "imports_by_dll": {d: len(v) for d, v in by_dll.items()},
        "system_dlls": sorted(d for d in by_dll if catalog.is_system(d)),
        "other_dlls": sorted(d for d in by_dll if not catalog.is_system(d)),
        "dlls_in_folder": present,
        "categories": cats,
        "exports": [e["name"] for e in img.exports], "export_dll_name": img.dll_name,
        "directories": {n: (img.dir(i)[0] != 0) for i, n in ((0, "exports"), (1, "imports"), (3, "exceptions (.pdata)"),
                                                             (5, "relocations"), (9, "TLS"), (13, "delay-load"), (14, "CLR"))},
        "tls_callbacks": [hex(c) for c in img.tls_callbacks],
        "hints": [{"text": t, "evidence": e} for t, e in hints(img, len(img.imports))],
        "overlay_bytes": img.overlay, "warnings": img.warnings,
    }


def _mb(n):
    return "%.1f MB" % (n / 1048576.0) if n >= 1048576 else "%.1f KB" % (n / 1024.0)


def _lines(d, full):
    L = []
    L.append("%s  (%s, sha256 %s%s)" % (os.path.basename(d["file"]), _mb(d["size"]),
                                        d["sha256"] if full else d["sha256"][:16] + "…", ""))
    imp = d["imports"]
    L.append("%s %s, %s%s, imagebase 0x%x, entry 0x%x in %s%s" % (
        d["format"], d["architecture"], d["subsystem"], " (DLL)" if d["is_dll"] else "", d["image_base"], d["entry_rva"],
        d["entry_section"] or "(none)", ", build %s (the timestamp can be fake)" % d["timestamp_utc"] if d["timestamp_utc"] and full else ""))
    L.append("Sections (%d): name vsize rawsize entropy flags" % len(d["sections"]))
    lim = len(d["sections"]) if full else 7
    for s in d["sections"][:lim]:
        L.append("  %-9s %9s %9s  %s  %s" % (s["name"], hex(s["vsize"]), hex(s["rawsize"]),
                                            "%.2f" % s["entropy"] if s["entropy"] is not None else " n/a", _flags(s["flags"])))
    if len(d["sections"]) > lim:
        L.append("  ... %d more sections" % (len(d["sections"]) - lim))
    if d["hints"]:
        L.append("Packer/DRM hints (clues, not confirmation):")
        for x in d["hints"][: (None if full else 5)]:
            L.append("  - %s" % x["text"])
    else:
        L.append("Packer/DRM hints: none of the ones searched for (rules nothing out)")
    delayed = sum(1 for i in imp if i["delayed"])
    ordn = sum(1 for i in imp if i["name"] is None)
    L.append("Imports: %d DLLs, %d functions (%d delay-load, %d by ordinal); excludes LoadLibrary/GetProcAddress at run time and COM calls" %
             (len(d["imports_by_dll"]), len(imp), delayed, ordn))
    by = {}
    for i in imp:
        by.setdefault(i["dll"], []).append(i["name"] or "#%d" % i["ordinal"])
    order = sorted(by, key=lambda k: (catalog.is_system(k) and not any(catalog.categories_of(k, None)), -len(by[k])))
    lim = len(order) if full else 7
    for dll in order[:lim]:
        names = by[dll]
        if full:
            L.append("  %s (%d): %s" % (dll, len(names), ", ".join(names)))
        else:
            extra = " +%d" % (len(names) - 3) if len(names) > 3 else ""
            mark = "" if catalog.is_system(dll) else "  [not from Windows]"
            if dll in d["dlls_in_folder"]:
                mark += " [in the folder]"
            L.append("  %s (%d): %s%s%s" % (dll, len(names), ", ".join(names[:3]), extra, mark))
    if len(order) > lim:
        L.append("  ... %d more DLLs" % (len(order) - lim))
    if d["categories"]:
        for c in ("graphics", "audio", "input", "video", "steam", "xbox", "drm"):
            if c in d["categories"]:
                ev = d["categories"][c]
                dlls = sorted({e.split("!")[0] for e in ev}) or ["(by ordinal only)"]
                L.append("%s: %s%s" % (catalog.label(c), ", ".join(dlls),
                                       "  e.g. " + ", ".join(ev[:3]) if ev else ""))
    else:
        L.append("Graphics/audio/input/video/Steam/Xbox: no recognized import (it may be resolved at run time)")
    if d["warnings"]:
        L.append("Reader warnings (%d): %s" % (len(d["warnings"]), "; ".join(d["warnings"][: (None if full else 2)])))
    return L


UC = "unconfirmed"


def template(d):
    """The docs/plantilla-analisis.md template with what is known and its evidence; the rest, unconfirmed."""
    cmd = "`tools/macky analyze %s`" % os.path.basename(d["file"])
    imp = d["imports"]
    by = {}
    for i in imp:
        by.setdefault(i["dll"], []).append(i["name"] or "#%d" % i["ordinal"])

    def cat(c):
        ev = d["categories"].get(c)
        if ev is None:
            return None
        dlls = sorted({e.split("!")[0] for e in ev}) or sorted(x for x in by if c in catalog.categories_of(x, None))
        return ", ".join(dlls), ", ".join(ev[:6]) if ev else "imports by ordinal only"

    def row(field, value, evid):
        return "| %s | %s | %s |" % (field, value, evid)

    def cat_row(field, c, extra=""):
        r = cat(c)
        if r is None:
            return row(field, "%s: no recognized import (it may be loaded at run time)" % UC, "%s has no imports of that family" % cmd)
        return row(field, r[0] + extra, "%s: %s" % (cmd, r[1]))

    L = ["# Analysis of the original: %s" % os.path.basename(d["file"]), "",
         "Generated by %s from the user's copy (read-only). Every fact carries its evidence; what the tool cannot know says \"%s\"." % (cmd, UC), "",
         "## 1. Identity", "", "| Field | Value | Evidence |", "|---|---|---|",
         row("Game and edition", UC, "the .exe does not say; it needs the version resource, the store or a `.nfo`"),
         row("Store and version", UC, "SHA-256 of the executable: `%s` (identifies the build)" % d["sha256"]),
         row("Main executable(s)", "`%s` (%s, %s)" % (os.path.basename(d["file"]), _mb(d["size"]), d["subsystem"]), cmd),
         row("Architecture (x86 / x64)", "%s (%s)" % (d["architecture"], d["format"]),
             "%s: IMAGE_FILE_HEADER.Machine=0x%04x @0x%x" % (cmd, d["machine"], d["off_machine"])),
         row("Engine", UC, "no import or section identifies it with certainty"), "",
         "## 2. CPU (for static recompilation)", "", "| Field | Value | Evidence |", "|---|---|---|",
         row("Architecture and instruction set (x87, SSE, AVX, …)", "%s; instructions used: %s" % (d["architecture"], UC),
             "the PE header only gives the architecture; the instructions need disassembly"),
         row("Tables that help discover the code (`.pdata`, relocations, exports, vtables)",
             "exceptions (.pdata): %s; relocations: %s; exports: %d with a name; vtables: %s" % (
                 "yes" if d["directories"]["exceptions (.pdata)"] else "no", "yes" if d["directories"]["relocations"] else "no",
                 len(d["exports"]), UC), "%s: data directories of the optional header" % cmd),
         row("Hard indirect jumps", UC, "needs disassembly"),
         row("Code generated at run time (own JIT, compiled scripts)", UC, "needs running or disassembly")]
    if d["hints"]:
        prot = "hints (unconfirmed): " + "; ".join(x["text"] for x in d["hints"][:6])
        ev = "; ".join("%s" % x["evidence"] for x in d["hints"][:6])
    else:
        prot = "none of the hints the tool looks for; it does not confirm there is no protection"
        ev = "%s: section names, entropy, TLS, imports" % cmd
    L += [row("Executable protection or packing (packers, DRM, anti-cheat)", prot, ev),
          row("Threads and shared memory", UC, "needs running or disassembly"),
          row("Result of the first static test: % of code discovered", UC, "`macky_recomp` has not run yet"),
          row("Chosen path (static / hybrid) and why", UC, "decided with the previous row"), "",
          "## 3. Imported DLLs", "",
          "One row per DLL. \"Whose\" comes from a list of Windows DLLs and Microsoft redistributables; anything not on that list stays as own or third-party, unconfirmed.", "",
          "| DLL | Whose (Windows, game, third party) | What for | Functions or interfaces it uses |", "|---|---|---|---|"]
    for dll in sorted(by):
        names = by[dll]
        whose = "Windows or Microsoft redistributable" if catalog.is_system(dll) else "own or third-party (%s)" % UC
        if dll in d["dlls_in_folder"]:
            whose = "ships in the game folder (%s)" % _mb(d["dlls_in_folder"][dll])
        cs = catalog.categories_of(dll, None)
        what = ", ".join(catalog.label(c) for c in cs) if cs else UC
        fn = ", ".join(names[:10]) + (" … (+%d)" % (len(names) - 10) if len(names) > 10 else "")
        L.append("| `%s` | %s | %s | %d: %s |" % (dll, whose, what, len(names), fn))
    L += ["", "Evidence for the table: %s (normal and delay-load imports; excludes `LoadLibrary`/`GetProcAddress` at run time and COM calls)." % cmd, "",
          "## 4. Graphics", "", "| Field | Value | Evidence |", "|---|---|---|",
          cat_row("API (DirectDraw, D3D8, D3D9, D3D11, D3D12, OpenGL, Vulkan)", "graphics"),
          row("Shader format and version", UC, "not visible in the imports; look at `d3dx9_*`/`d3dcompiler_*` and the game data"),
          row("Where the shaders are and how many", UC, "needs the data files"),
          row("Resolutions and window modes", UC, "needs running"), "",
          "## 5. Audio, input and video", "", "| Field | Value | Evidence |", "|---|---|---|",
          cat_row("Audio", "audio"), cat_row("Input", "input"), cat_row("Video", "video"), "",
          "## 6. Platform and account", "", "| Field | Value | Evidence |", "|---|---|---|",
          cat_row("Steam", "steam"), cat_row("Microsoft / Xbox account", "xbox"), cat_row("Anti-cheat or DRM", "drm"),
          row("Network and multiplayer", ", ".join(x for x in by if x in ("ws2_32.dll", "wsock32.dll", "wininet.dll", "winhttp.dll", "dplayx.dll", "dpnet.dll")) or UC,
              "%s: imported network DLLs" % cmd), "",
          "## 7. Data and paths", "", "| Field | Value | Evidence |", "|---|---|---|",
          row("Own file formats", UC, "needs the data files"),
          row("Where it stores saves", UC, "needs running or disassembly"),
          row("Where it stores configuration (files, Registry)",
              "uses the Registry (imports %s); keys: %s" % (", ".join(sorted({i["name"] for i in imp if i["name"] and i["name"].startswith("Reg")})[:4]), UC)
              if any(i["name"] and i["name"].startswith("RegOpen") for i in imp) else UC,
              "%s: advapi32 imports" % cmd if any(i["name"] and i["name"].startswith("RegOpen") for i in imp) else "no `Reg*` imports; it may use files"), "",
          "## 8. Dependencies and owner (step 4 of *New game*)", "",
          "Filled in with `tools/macky gaps %s` and the owner decisions; it is not assigned automatically." % os.path.basename(d["file"]), "",
          "| Dependency | Owner (`macky-core`, `steam-bridge`, `xbox-bridge`, this repo, open) | Status (exists, added to the PLAN, open) |", "|---|---|---|",
          "| | %s | %s |" % (UC, UC), "",
          "## 9. Risks", ""]
    risks = [x["text"] for x in d["hints"]]
    if risks:
        L += ["- Protection hints (to be confirmed): " + "; ".join(risks[:6]) + "."]
    L += ["- Everything marked \"%s\" above is still open; nothing was assumed." % UC]
    if d["warnings"]:
        L += ["- The reader flagged %d anomalies in the file: %s." % (len(d["warnings"]), "; ".join(d["warnings"][:4]))]
    return L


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
        d = analyze_pe(f, img, common.expand(args.dlls) if args.dlls else None)
    short, full = _lines(d, False), _lines(d, True)
    if args.output and not args.json:
        common.write_file(args.output, "\n".join(template(d)))
        for l in common.trim(short):
            print(l)
        print("Template written to %s (what cannot be verified says \"unconfirmed\")" % args.output)
        return 0
    common.emit(args, short, full, d)
    return 0
