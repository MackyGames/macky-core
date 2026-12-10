"""macky tokens: measures in the local Claude Code transcripts how much each chat costs and how many manual round
trips it makes (watching the game, reading logs, building, testing, disassembling, messages between chats), before
and after a cutoff date. It tells whether the tools/macky commands really save anything.

The cost of a chat hardly comes from what the commands return: every response rereads the whole context. That is why
it counts responses and average context, and gives round trips per 100 responses (the periods have different
lengths). It only reads local files (~/.claude/projects); it sends nothing anywhere.
"""
import collections
import glob
import json
import os
import re
import subprocess
from datetime import datetime, timezone

from . import common

HELP = "Cost of the chats (responses, context, manual round trips) before and after a cutoff."
ALIASES = ()
FLAG_ALIASES = {"--proyecto": "--project", "--corte": "--cutoff", "--raiz": "--root"}

PROJECTS = ("sims2-mac", "macky-core", "aomretold-mac")
# The hook that suggests tools/macky commands; its first commit is the default cutoff (old name first, then new).
HOOK_PATHS = ("tools/hooks/sugerir_macky.py", "tools/hooks/suggest_macky.py")

# Kinds of manual round trips: what tools/macky already does in one call.
CATEGORIES = (
    ("watch", re.compile(r"\bpgrep\b|\bps\s+-|\bps\s+aux|\bsleep\s+\d|\bkill\s+-0\b")),
    ("read_log", re.compile(r"\b(tail|head|grep|cat|sed\s+-n|less)\b[^|;&]*\.(log|txt)\b|\btail\s+-f\b")),
    ("build", re.compile(r"\bcmake\s+--build\b|\bninja\b|\bxcodebuild\b|(^|\s)make(\s|$)")),
    ("tests", re.compile(r"\bctest\b")),
    ("disasm", re.compile(r"\bobjdump\b|\botool\s+-t|\bllvm-objdump\b")),
)
MACKY = re.compile(r"tools/macky\s+([a-z]+)|(?:^|\s)macky\s+([a-z]+)")
# Old Spanish subcommand names in older transcripts count as the English ones.
OLD_NAMES = {"probar": "test", "correr": "run", "medir": "measure", "nuevo": "new", "analizar": "analyze",
             "funcion": "function", "barrido": "sweep", "brechas": "gaps"}
MESSAGES = {"SendMessage", "CrossSessionMessage", "mcp__ccd_session_mgmt__send_message"}
COLUMNS = [n for n, _ in CATEGORIES] + ["messages"]


def configure(p):
    p.add_argument("--project", action="append", metavar="REPO",
                   help="org repo (repeatable; default %s)" % ", ".join(PROJECTS))
    p.add_argument("--cutoff", metavar="DATE",
                   help="ISO 8601 (e.g. 2026-12-09T16:24Z); defaults to when the tools/hooks/suggest_macky.py hook landed")
    p.add_argument("--root", default="~/.claude/projects", help="transcripts folder (~/.claude/projects)")
    common.add_output_flags(p)


def parse_date(s):
    s = s.strip().replace("Z", "+00:00")
    d = datetime.fromisoformat(s)
    return d if d.tzinfo else d.replace(tzinfo=timezone.utc)


def default_cutoff():
    r = subprocess.run(["git", "-C", common.repo_root(), "log", "--diff-filter=A", "--format=%cI", "--"] + list(HOOK_PATHS),
                       capture_output=True, text=True)
    lines = r.stdout.split()
    return lines[-1] if lines else None


def folders(root, repo):
    """Transcripts of a repo: ~/.claude/projects/-…-MackyGames-<repo> (no worktrees, those are other chats)."""
    return [d for d in glob.glob(os.path.join(root, "*-MackyGames-" + repo)) if os.path.isdir(d)]


def bash_command(cmd):
    cmd = re.sub(r"^\s*cd\s+[^&;]+(&&|;)\s*", "", cmd or "")
    m = MACKY.search(cmd)
    if m:
        name = m.group(1) or m.group(2)
        return ["macky:" + OLD_NAMES.get(name, name)]
    return [n for n, rx in CATEGORIES if rx.search(cmd)]


def new_period():
    return {"responses": 0, "context": 0, "output": 0, "tools": 0, "sessions": set(),
            "counts": collections.Counter()}


def measure(root, repo, cutoff):
    per = {"before": new_period(), "after": new_period()}
    seen = set()
    for d in folders(root, repo):
        for f in glob.glob(os.path.join(d, "*.jsonl")):
            usage = {}  # message.id -> (period, usage): one message can come in several lines
            for line in open(f, encoding="utf-8", errors="ignore"):
                try:
                    o = json.loads(line)
                except ValueError:
                    continue
                if o.get("type") != "assistant":
                    continue
                ts = o.get("timestamp")
                if not ts:
                    continue
                p = per["before" if (cutoff is None or parse_date(ts) < cutoff) else "after"]
                m = o.get("message") or {}
                mid = m.get("id") or o.get("uuid")
                if m.get("usage"):
                    usage[mid] = (p, m["usage"])
                p["sessions"].add(o.get("sessionId") or f)
                for b in m.get("content") or []:
                    if not isinstance(b, dict) or b.get("type") != "tool_use" or b.get("id") in seen:
                        continue
                    seen.add(b.get("id"))
                    p["tools"] += 1
                    name = b.get("name", "")
                    if name in MESSAGES:
                        p["counts"]["messages"] += 1
                    elif name == "Bash":
                        for c in bash_command((b.get("input") or {}).get("command")):
                            p["counts"][c] += 1
            for p, u in usage.values():
                p["responses"] += 1
                p["context"] += (u.get("input_tokens") or 0) + (u.get("cache_read_input_tokens") or 0) + \
                    (u.get("cache_creation_input_tokens") or 0)
                p["output"] += u.get("output_tokens") or 0
    return per


def rate(n, resp):
    return 100.0 * n / resp if resp else 0.0


def thousands(n):
    return "%.0fk" % (n / 1e3) if n < 1e6 else "%.1fM" % (n / 1e6)


def run(args):
    root = common.expand(args.root)
    cutoff_txt = args.cutoff or default_cutoff()
    try:
        cutoff = parse_date(cutoff_txt) if cutoff_txt else None
    except ValueError:
        print("invalid date: %s (use ISO 8601, e.g. 2026-12-09T16:24Z)" % cutoff_txt)
        return 64
    repos = args.project or list(PROJECTS)
    short = ["tokens: cutoff %s%s; round trips per 100 responses" %
             (cutoff.astimezone(timezone.utc).strftime("%Y-%m-%d %H:%MZ") if cutoff else "none",
              "" if args.cutoff else " (when the tools/macky hint landed)"),
             "%-14s %-7s %5s %6s %9s %8s | %s" % ("chat", "period", "sess", "resp", "ctx/resp", "input",
                                                  " ".join("%8s" % c[:8] for c in COLUMNS))]
    data = {"cutoff": cutoff.isoformat() if cutoff else None, "projects": {}}
    macky_uses = collections.Counter()
    for repo in repos:
        if not folders(root, repo):
            short.append("%-14s no transcripts in %s" % (repo, root))
            continue
        per = measure(root, repo, cutoff)
        data["projects"][repo] = {}
        for name in ("before", "after"):
            p = per[name]
            r = p["responses"]
            row = {c: round(rate(p["counts"][c], r), 2) for c in COLUMNS}
            macky_n = sum(v for k, v in p["counts"].items() if k.startswith("macky:"))
            row["macky"] = round(rate(macky_n, r), 2)
            if name == "after":
                macky_uses.update({k[6:]: v for k, v in p["counts"].items() if k.startswith("macky:")})
            data["projects"][repo][name] = dict(responses=r, sessions=len(p["sessions"]), context_total=p["context"],
                                                context_average=p["context"] // r if r else 0,
                                                tools=p["tools"], per_100=row,
                                                counts=dict(p["counts"]))
            if not r:
                short.append("%-14s %-7s %5d %6d  (no responses)" % (repo if name == "before" else "", name, 0, 0))
                continue
            short.append("%-14s %-7s %5d %6d %9s %8s | %s" % (
                repo if name == "before" else "", name, len(p["sessions"]), r, thousands(p["context"] / r),
                thousands(p["context"]), " ".join("%8.1f" % row[c] for c in COLUMNS)))
            short[-1] += "   macky %.1f" % row["macky"]
    if macky_uses:
        short.append("tools/macky after the cutoff: " + ", ".join("%s %d" % kv for kv in macky_uses.most_common()))
    short.append("ctx/resp: tokens each response rereads; input: total for the period. Fewer round trips per 100 "
                 "responses and more 'macky' = savings. Main transcripts only (no subagents or worktrees).")
    common.emit(args, short, short, data)
    return 0
