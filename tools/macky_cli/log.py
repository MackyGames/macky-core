"""macky log: groups a large log (streaming), puts errors first and looks for matches in docs/sintomas.md."""
import os
import re
import sys

from . import common

HELP = "Summarizes a log: groups repeated lines, puts errors first and cross-checks docs/sintomas.md."
FLAG_ALIASES = {"--sintomas": "--symptoms", "--errores": "--errors", "--frecuentes": "--frequent"}

# Logs can still come in Spanish (older builds, game strings): both languages count.
RE_ERROR = re.compile(r"error|not found|no encontrad|fail|fatal|crash|exception|assert|abort|panic|not implemented|no implementado|unhandled|sigsegv|"
                      r"segfault|validation|invalid|cannot|can't|unsupported|no soportado|timeout|corrupt", re.I)
RE_NORM = [
    (re.compile(r"\b\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:[.,]\d+)?Z?"), "<t>"),
    (re.compile(r"\b\d{1,2}:\d{2}:\d{2}(?:[.,]\d+)?\b"), "<t>"),
    (re.compile(r"\b0x[0-9a-fA-F]+\b"), "<hex>"),
    (re.compile(r"\b[0-9a-fA-F]{8,16}\b"), "<hex>"),
    (re.compile(r"\b\d+(?:\.\d+)?\b"), "<n>"),
]
RE_LASTERR = re.compile(r"\w*LastError\w*|NO_ERROR")
MAX_GROUPS = 100000
MAX_LINE = 400
STOPWORDS = {
    # Spanish
    "cuando", "después", "antes", "luego", "desde", "sobre", "aunque", "donde", "porque", "entre", "queda", "salen",
    "sale", "tiene", "tienen", "juego", "juegos", "mismo", "misma", "otros", "todo", "todos", "siempre", "nunca",
    "partida", "texto", "datos", "archivo", "archivos",
    # English
    "before", "after", "because", "between", "always", "should", "without", "around", "within", "through", "instead",
    "another", "others", "nothing", "something", "everything", "game's", "games", "player", "players", "screen",
    "please", "itself", "whether", "become", "becomes",
}
SYMPTOM_HEADERS = ("| Symptom", "| Síntoma")


def configure(p):
    p.add_argument("file", help="text log ('-' for stdin)")
    p.add_argument("--symptoms", metavar="MD", help="symptom index (defaults to the repo's docs/sintomas.md)")
    p.add_argument("--errors", type=int, default=8, help="error groups to show (8)")
    p.add_argument("--frequent", type=int, default=4, help="most repeated non-error groups (4)")
    common.add_output_flags(p)


def normalize(line):
    t = line.strip()[:MAX_LINE]
    for rx, rep in RE_NORM:
        t = rx.sub(rep, t)
    return re.sub(r"\s+", " ", t)


def read(path):
    """Yields (number, text) while streaming; tolerates invalid bytes."""
    f = sys.stdin.buffer if path == "-" else open(path, "rb")
    try:
        for n, raw in enumerate(f, 1):
            yield n, raw.decode("utf-8", errors="replace").rstrip("\r\n")
    finally:
        if f is not sys.stdin.buffer:
            f.close()


def group(lines):
    groups, total, overflow = {}, 0, 0
    for n, txt in lines:
        total += 1
        if not txt.strip():
            continue
        k = normalize(txt)
        g = groups.get(k)
        if g is None:
            if len(groups) >= MAX_GROUPS:
                overflow += 1
                continue
            g = groups[k] = {"key": k, "count": 0, "first": n, "last": n, "sample": txt[:MAX_LINE],
                             "error": bool(RE_ERROR.search(RE_LASTERR.sub("", txt)))}
        g["count"] += 1
        g["last"] = n
    return list(groups.values()), total, overflow


def load_symptoms(path):
    """[{line, symptom, strong:[code between backticks], words:set, fix}] from the table rows."""
    rows = []
    try:
        with open(path, encoding="utf-8") as f:
            for n, l in enumerate(f, 1):
                if not l.startswith("|") or l.startswith("|---") or l.startswith(SYMPTOM_HEADERS):
                    continue
                cells = [c.strip() for c in l.strip().strip("|").split("|")]
                if len(cells) < 3:
                    continue
                sym = cells[0]
                strong = [re.sub(r"=(?:N|<[^>]*>)$", "=", c) for c in re.findall(r"`([^`]+)`", sym) if len(c) >= 5]
                words = {w for w in re.findall(r"[A-Za-zÁÉÍÓÚáéíóúñÑ_]{6,}", sym.lower()) if w not in STOPWORDS}
                rows.append({"line": n, "symptom": re.sub(r"`", "", sym), "strong": strong, "words": words, "fix": cells[2]})
    except OSError:
        return None
    return rows


def matches(groups, rows):
    """For each symptom row, the best group that points to it (code between backticks, or ≥3 long words)."""
    res = []
    for row in rows:
        best = None
        for g in groups:
            low = g["sample"].lower()
            strong = [c for c in row["strong"] if c.lower() in low]
            words = {w for w in row["words"] if w in low}
            score = 10 * len(strong) + len(words) if (strong or len(words) >= 3) else 0
            if score and (best is None or score > best[0] or (score == best[0] and g["count"] > best[1]["count"])):
                best = (score, g, strong or sorted(words)[:3])
        if best:
            res.append({"symptoms_line": row["line"], "symptom": row["symptom"], "log_line": best[1]["first"],
                        "by": best[2], "score": best[0], "fix": row["fix"]})
    return sorted(res, key=lambda r: -r["score"])


def fmt_group(g, width=150):
    sample = g["sample"] if len(g["sample"]) <= width else g["sample"][:width - 1] + "…"
    rep = "x%d (lines %d-%d)" % (g["count"], g["first"], g["last"]) if g["count"] > 1 else "x1 (line %d)" % g["first"]
    return "  %s  %s" % (rep, sample)


def run(args):
    if args.file != "-" and not os.path.isfile(args.file):
        print("does not exist: %s" % args.file)
        return 2
    groups, total, overflow = group(read(args.file))
    errors = sorted([g for g in groups if g["error"]], key=lambda g: (-g["count"], g["first"]))
    others = sorted([g for g in groups if not g["error"]], key=lambda g: (-g["count"], g["first"]))
    sym_path = common.expand(args.symptoms) if args.symptoms else os.path.join(common.repo_root(), "docs", "sintomas.md")
    rows = load_symptoms(sym_path)
    found = matches(errors + others, rows) if rows else []

    def build(full):
        L = ["%d lines, %d distinct patterns, %d look like errors (%d lines)%s" % (
            total, len(groups), len(errors), sum(g["count"] for g in errors),
            "; %d new lines dropped by the memory cap" % overflow if overflow else "")]
        shown = errors if full else errors[:args.errors]
        if shown:
            L.append("Errors (by frequency):")
            L += [fmt_group(g, 400 if full else 150) for g in shown]
            if len(errors) > len(shown):
                L.append("  ... %d more error patterns" % (len(errors) - len(shown)))
        else:
            L.append("No lines that look like errors (keyword search: error, fail, fatal, crash, exception, assert, ...).")
        shown = others if full else others[:args.frequent]
        if shown:
            L.append("Most repeated (not errors):")
            L += [fmt_group(g, 400 if full else 110) for g in shown]
        if rows is None:
            L.append("sintomas.md not found at %s" % sym_path)
        elif found:
            L.append("Matches in docs/sintomas.md (candidates, read them before investigating):")
            for c in found[: (None if full else 4)]:
                L.append("  sintomas.md:%d  %s  <- log line %d (%s)" % (c["symptoms_line"], c["symptom"][: (400 if full else 90)],
                                                                     c["log_line"], ", ".join(c["by"])))
        else:
            L.append("No matches in docs/sintomas.md (%d rows)." % len(rows))
        return L
    data = {"lines": total, "patterns": len(groups), "error_groups": errors, "other_groups": others[:200], "symptoms": found}
    common.emit(args, build(False), build(True), data)
    return 0
