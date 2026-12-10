"""Reads from src/ which Windows imports macky-core implements (no hand-written list).

Real source: the calls that register handlers in the hybrid executors.
  x86: X86HybridExecutor::RegisterImportHandler("Name", lambda)   (src/x86_recomp/)
       plus imports that x86_lifter.cpp resolves inline (`imp.function_name == "X"`)
  x64: X64HybridExecutor::RegisterImport("[dll!]Name", lambda), the local alias `reg(...)`
       and RegisterSyscall("NtX") (src/x64_recomp/)
The name is looked up by function only on x86 (the registration does not keep the DLL) and by
`dll!function` or function on x64.

Statuses: implemented | partial (the handler says "not implemented"/"not supported" in its text, English or
Spanish) | stub (the handler only pops arguments and returns a constant). It is a heuristic over the handler's
text: anything that is not a literal lambda counts as implemented.

Declared limits (see `unresolved`): names computed at run time (struct tables, concatenations other than
base+suffix) cannot be read from the text.
"""
import os
import re

from . import common

ARCH_BY_FOLDER = (("x86_recomp", "x86"), ("x64_recomp", "x64"))
RE_CALL = {
    "x86": re.compile(r"\bRegisterImportHandler\s*\("),
    "x64": re.compile(r"(?<![\w.>])(?:ex_?\.|e\.|exec\.|this->)?(?:RegisterImport|reg)\s*\(|\bRegisterSyscall\s*\("),
}
# src/ log text is being translated to English; both languages are accepted.
PARTIAL_MARKS = re.compile(r"no implementad|not implemented|no soportad|not supported|unsupported|sin soporte|no support", re.I)


def strip_comments(src):
    """Replaces comments with spaces (keeps line breaks and positions)."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1])
            i = j + 1
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def closer(src, i, opener, closing):
    """Index of the closer that matches the `opener` at src[i] (skips strings); -1 if there is none."""
    depth, n = 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            i += 1
            while i < n and src[i] != c:
                i += 2 if src[i] == "\\" else 1
        elif c == opener:
            depth += 1
        elif c == closing:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def split_args(src, start, end):
    """Splits src[start:end] at top-level commas."""
    args, depth, cur, i = [], 0, start, start
    while i < end:
        c = src[i]
        if c == '"' or c == "'":
            i += 1
            while i < end and src[i] != c:
                i += 2 if src[i] == "\\" else 1
        elif c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
        elif c == "," and depth == 0:
            args.append((cur, i))
            cur = i + 1
        i += 1
    args.append((cur, end))
    return args


RE_LIT = re.compile(r'"((?:[^"\\]|\\.)*)"')


def literals(txt):
    return [m.group(1) for m in RE_LIT.finditer(txt)]


def list_of(src, ident, pos):
    """Literals of the list that `for (... ident : list)` iterates right before pos, or of a named table
    declared in the file. None if it cannot be read."""
    before = src[max(0, pos - 900):pos]
    ms = list(re.finditer(r"for\s*\(\s*[^;:{}]*?\b" + re.escape(ident) + r"\s*:\s*(\{[^}]*\}|[\w:]+)\s*\)", before))
    if not ms:
        return None
    target = ms[-1].group(1)
    if target.startswith("{"):
        return literals(target)
    m = re.search(r"\b" + re.escape(target.split("::")[-1]) + r"\b[^;{=]*=\s*\{", src)
    if not m:
        return None
    end = closer(src, m.end() - 1, "{", "}")
    return literals(src[m.end() - 1:end]) if end > 0 else None


def table_field(src, var, pos):
    """First literal of each `{"name", ...}` entry of the table that `for (... var : TABLE)` iterates."""
    before = src[max(0, pos - 1500):pos]
    ms = list(re.finditer(r"for\s*\(\s*[^;:{}]*?\b" + re.escape(var) + r"\s*:\s*(\w+)\s*\)", before))
    if not ms:
        return None
    m = re.search(r"\b" + re.escape(ms[-1].group(1)) + r"\b\s*\[[^\]]*\]\s*=\s*\{", src)
    if not m:
        return None
    end = closer(src, m.end() - 1, "{", "}")
    if end < 0:
        return None
    names, i = [], m.end()
    while i < end:
        if src[i] == "{":
            j = closer(src, i, "{", "}")
            lit = RE_LIT.search(src[i:j])
            if lit:
                names.append(lit.group(1))
            i = j
        i += 1
    return names or None


def names_of(src, a_start, a_end, pos):
    """Resolves the first argument to a list of names, or None if it cannot."""
    txt = src[a_start:a_end].strip()
    base = re.search(r"std::string\(\s*(\w+)\s*\)", txt)
    if base:
        bases = list_of(src, base.group(1), pos)
        suffixes = literals(txt) or [""]
        return [b + s for b in bases for s in suffixes] if bases else None
    lits = literals(txt)
    if lits:
        return lits
    field = re.match(r"(\w+)\.(\w+)$", txt)
    if field:
        return table_field(src, field.group(1), pos)
    ident = re.match(r"(\w+)(?:\.c_str\(\))?$", txt)
    if ident:
        v = ident.group(1)
        lst = list_of(src, v, pos)
        if lst is not None:
            return lst
        # std::string v = std::string("pfx") + (T.field + K);  -> pfx + name[K:]
        m = re.search(r"std::string\s+" + v + r'\s*=\s*std::string\("([^"]*)"\)\s*\+\s*\(\s*(\w+)\.\w+\s*\+\s*(\d+)\s*\)',
                      src[max(0, pos - 900):pos])
        if m:
            base = table_field(src, m.group(2), pos)
            return [m.group(1) + b[int(m.group(3)):] for b in base] if base else None
    return None


def classify(body):
    """'stub' if the handler only pops arguments and returns a constant; 'partial' if it declares something unsupported."""
    if body is None:
        return "implemented"
    if PARTIAL_MARKS.search(body):
        return "partial"
    t = re.sub(r"\s+", " ", body)
    # for (int i = 0; i < N; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
    t = re.sub(r"for \(int \w+ = 0; \w+ < \d+; \+\+\w+\) \{[^{}]*Pop32[^{}]*\}", "", t)
    perm = [
        r"u?int(?:8|16|32|64)_t [\w\[\]=\s,{}0-9]+;",
        r"\(void\)\s*\w+(?:\s*;\s*\(void\)\s*\w+)*;",
        r"if \(!?\w+\.Pop32\([^()]*\)(?: \|\| !?\w+\.Pop32\([^()]*\))*\) return false;",
        r"cpu\.regs\[0\] = (?:0x[0-9a-fA-F]+|\d+)[uU]?;",
        r"cpu\.regs\[0\] = \(\w+ != 0\) \? 1u : 0u;",
        r"Ret\(cpu, (?:0x[0-9a-fA-F]+|\d+)(?:u|ull|ULL)?\);",
        r"cpu\.gpr\[X64CpuState::RAX\] = (?:0x[0-9a-fA-F]+|\d+)(?:u|ull)?;",
        r"return (?:true|false);",
    ]
    prev = None
    while prev != t:
        prev = t
        for p in perm:
            t = re.sub(p, "", t).strip()
    t = t.strip(" ;{}")
    return "stub" if t == "" and "regs[0]" in body or (t == "" and "Ret(" in body) else "implemented"


def lambda_body(src, start, end):
    """Body text of the lambda inside src[start:end], or None if it is not a lambda with braces."""
    m = re.search(r"\]\s*\([^()]*\)\s*(?:->\s*\w+\s*)?\{", src[start:end])
    if not m:
        return None
    b = start + m.end() - 1
    e = closer(src, b, "{", "}")
    return src[b + 1:e] if 0 < e <= end else None


RE_DEF = re.compile(r"^(?!\s|#|namespace|\}|using|template|struct|class|enum)[^\n;]*?\b(\w+)\s*\([^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{", re.M)


def functions(src):
    """[(name, start, end)] of the functions defined at column 0 (includes `Class::Name` methods)."""
    out = []
    for m in RE_DEF.finditer(src):
        ab = m.end() - 1
        end = closer(src, ab, "{", "}")
        if end > 0:
            out.append((m.group(1), ab, end))
    return out


def function_at(funcs, pos):
    for name, a, b in funcs:
        if a <= pos <= b:
            return name
    return None


def apply(res, pending, funcs_by_file, srcs):
    """Writes the registrations into res. On x86 it keeps the real order: the last registration wins, and the
    order comes from the calls in RegisterBuiltinShims (a later shim replaces the earlier one). x64 repeats no names."""
    for rec in pending["x64"]:
        res["x64"][rec["key"]] = rec["info"]
    regs = pending["x86"]
    by_func = {}
    for r in regs:
        by_func.setdefault(r["func"], []).append(r)
    defs = {}
    for rel, fs in funcs_by_file.items():
        if rel.startswith("src/x86_recomp/"):
            for name, a, b in fs:
                defs.setdefault(name, []).append((rel, a, b))
    seen, sequence = set(), []

    def visit(name):
        if name in seen or name not in defs:
            return
        seen.add(name)
        for rel, a, b in defs[name]:
            events = [(r["pos"], "reg", r) for r in by_func.get(name, []) if r["file"] == rel]
            body = srcs[rel][a:b]
            for c in re.finditer(r"\b(Register\w+|Install\w+)\s*\(", body):
                if c.group(1) != name:
                    events.append((a + c.start(), "call", c.group(1)))
            for _, kind, x in sorted(events, key=lambda e: e[0]):
                if kind == "reg":
                    sequence.append(x)
                else:
                    visit(x)

    visit("RegisterBuiltinShims")
    used = {id(r) for r in sequence}
    rest = [r for r in regs if id(r) not in used]
    res["unreached"] = len(rest)
    res["order"] = "RegisterBuiltinShims" if sequence else "file order (RegisterBuiltinShims not found)"
    # what RegisterBuiltinShims does not reach (e.g. dinput8, ddraw, d3d9) goes first and can only lose
    for rec in rest + sequence:
        prev = res["x86"].get(rec["key"])
        res["x86"][rec["key"]] = dict(rec["info"])
        if prev and prev["status"] != rec["info"]["status"]:
            res["x86"][rec["key"]]["before"] = prev["status"]


def extract(root=None):
    """-> {"x86": {name: info}, "x64": {key: info}, "unresolved": [...], "registrations": n, ...}"""
    root = root or common.repo_root()
    res = {"x86": {}, "x64": {}, "unresolved": [], "registrations": 0, "order": "", "unreached": 0}
    pending = {"x86": [], "x64": []}
    funcs_by_file, srcs = {}, {}
    for folder, arch in ARCH_BY_FOLDER:
        d = os.path.join(root, "src", folder)
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            if not name.endswith((".cpp", ".mm", ".hpp")):
                continue
            path = os.path.join(d, name)
            with open(path, encoding="utf-8", errors="replace") as f:
                src = strip_comments(f.read())
            rel = "src/%s/%s" % (folder, name)
            srcs[rel] = src
            funcs = functions(src)
            for m in RE_CALL[arch].finditer(src):
                ap = m.end() - 1
                if src[max(0, m.start() - 12):m.start()].strip().endswith(("void", "bool", "auto")):
                    continue  # definition or declaration, not a call
                cp = closer(src, ap, "(", ")")
                if cp < 0:
                    continue
                args = split_args(src, ap + 1, cp)
                if len(args) < 2 or not src[args[0][0]:args[0][1]].strip():
                    continue
                line = src.count("\n", 0, m.start()) + 1
                names = names_of(src, args[0][0], args[0][1], m.start())
                res["registrations"] += 1
                arg0 = src[args[0][0]:args[0][1]].strip()
                if not names and re.fullmatch(r"\w+", arg0 or "-") and re.search(
                        r"(?:const\s+std::string&|const\s+char\*|std::string)\s+" + arg0 + r"\b", src[max(0, m.start() - 700):m.start()]):
                    res["registrations"] -= 1  # generic wrapper (the name is a parameter): its calls are read separately
                    continue
                if not names:
                    res["unresolved"].append("%s:%d  %s" % (rel, line, re.sub(r"\s+", " ", src[args[0][0]:args[0][1]].strip())[:60]))
                    continue
                is_syscall = m.group(0).startswith("RegisterSyscall")
                status = classify(lambda_body(src, args[1][0], cp)) if not is_syscall else "implemented"
                for n in names:
                    if is_syscall:
                        n = "ntdll.dll!Nt" + n[2:]
                    dll, fn = (n.split("!", 1) if "!" in n else (None, n))
                    key = fn if arch == "x86" else (dll.lower() + "!" + fn if dll else fn)
                    pending[arch].append({"key": key, "info": {"status": status, "file": rel, "line": line, "dll": dll, "function": fn},
                                            "file": rel, "func": function_at(funcs, m.start()), "pos": m.start()})
            funcs_by_file[rel] = funcs
    apply(res, pending, funcs_by_file, srcs)
    # x64: printf-family wrappers: RegisterSprintf<char>(ex, "name", ...)
    path = os.path.join(root, "src", "x64_recomp", "x64_printf.cpp")
    if os.path.exists(path):
        with open(path, encoding="utf-8", errors="replace") as f:
            src = strip_comments(f.read())
        for m in re.finditer(r'\bRegister\w+(?:<[^>]*>)?\(\s*ex\s*,\s*"([^"]+)"', src):
            res["x64"].setdefault(m.group(1), {"status": "implemented", "file": "src/x64_recomp/x64_printf.cpp",
                                              "line": src.count("\n", 0, m.start()) + 1, "dll": None, "function": m.group(1)})
    # x86: the lifter resolves some imports inline
    path = os.path.join(root, "src", "x86_recomp", "x86_lifter.cpp")
    if os.path.exists(path):
        with open(path, encoding="utf-8", errors="replace") as f:
            src = strip_comments(f.read())
        for m in re.finditer(r'imp\.function_name\s*==\s*"([^"]+)"', src):
            res["x86"].setdefault(m.group(1), {"status": "implemented", "file": "src/x86_recomp/x86_lifter.cpp",
                                              "line": src.count("\n", 0, m.start()) + 1, "dll": None, "function": m.group(1),
                                              "note": "inline in the lifter"})
    return res


def x86_ordinals(root=None):
    """{dll: {ordinal: name}} read from the table the x86 loader (pe_loader.cpp) uses for imports by ordinal."""
    root = root or common.repo_root()
    path = os.path.join(root, "src", "x86_recomp", "pe_loader.cpp")
    res, dlls = {}, []
    if not os.path.exists(path):
        return res
    with open(path, encoding="utf-8", errors="replace") as f:
        src = strip_comments(f.read())
    for line in src.splitlines():
        d = re.findall(r'lower_dll == "([^"]+)"', line)
        if d:
            dlls = d
        m = re.search(r'case (\d+): ord_name = "(\w+)"', line) or re.search(r'ord == (\d+)\) ord_name = "(\w+)"', line)
        if m:
            for dll in dlls:
                res.setdefault(dll, {})[int(m.group(1))] = m.group(2)
    return res


def lookup(res, arch, dll, function):
    """Shim info for an import (lowercase dll with .dll, function or None if it is by ordinal)."""
    if function is None:
        return None
    t = res[arch]
    if arch == "x86":
        return t.get(function)
    return t.get(dll + "!" + function) or t.get(function)
