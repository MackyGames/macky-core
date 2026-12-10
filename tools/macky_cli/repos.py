"""macky repos: the repo kit (labels, issue forms, PR template, CI callers) for the MackyGames repos.

    macky repos sync                      # dry run: what would change in the labels of the 18 repos
    macky repos sync --apply              # create or update labels from tools/plantillas/labels.tsv
    macky repos sync --repo sims2-mac --into ../sims2-mac-wt --apply   # also copy .github/ into a checkout
    macky repos sync --prune --apply      # delete labels not in the TSV (only with Esteban's OK)

Never deletes a label without --prune. Before deleting, --prune moves each open issue's type label
(bug, enhancement, epic) to its issue type and marks issues without an area label with needs-triage,
so the daily triage gives them one.
"""
import json
import os
import re
import shutil
import subprocess
import sys

from . import comun

AYUDA = "Repo kit: sync labels (tools/plantillas/labels.tsv) and copy .github/ templates into a repo. Dry run unless --apply."

ORG = "MackyGames"

# kind -> labeler template; allow = paths the forbidden-files check accepts in that repo.
REPOS = {
    "macky-core": {"kind": "core"},
    "macky-store": {"kind": "store"},
    "steam-bridge": {"kind": "bridge"},
    "xbox-bridge": {"kind": "bridge"},
    # Vendored FreeSO (third-party engine with its own DLLs and content) and a prebuilt FFmpeg
    # xcframework; reviewed by hand.
    "sims1-engine-arm": {"kind": "engine", "allow": "^src/(FreeSO|SimsInstaller/Vendor)/"},
}
GAMES = ["sims2-mac", "sims1-mac", "gta6-mac", "aomretold-mac", "tigger-mac", "simslifestories-mac", "planetzoo2-mac",
         "lilostitch-mac", "donaldduck-mac", "zootycoon2-mac", "tarzan-mac", "pop-trilogy-mac", "nfsu2-mac"]
for _g in GAMES:
    # data/coverage holds metadata (bit maps and edges) that may exceed 2 MB.
    REPOS[_g] = {"kind": "game", "allow": "^data/coverage/"}

# Type labels replaced by issue types.
TYPE_LABELS = {"bug": "Bug", "enhancement": "Feature", "epic": "Epic"}
COLOR_RE = re.compile(r"^[0-9a-f]{6}$")
NAME_RE = re.compile(r"^[a-z0-9][a-z0-9:._-]*$")


def configurar(p):
    sub = p.add_subparsers(dest="accion", metavar="<accion>")
    s = sub.add_parser("sync", help="sync labels and, with --into, the .github/ templates")
    s.add_argument("--repo", action="append", default=[], help="only this repo (repeatable); default all %d" % len(REPOS))
    s.add_argument("--apply", action="store_true", help="write the changes (default: dry run)")
    s.add_argument("--prune", action="store_true", help="also delete labels not in the TSV (needs Esteban's OK)")
    s.add_argument("--into", metavar="CHECKOUT", help="copy the .github/ kit into this checkout of --repo (one repo)")
    s.add_argument("--core-ref", help="macky-core commit SHA the caller workflows pin (default: origin/main)")
    s.add_argument("--core-tag", default="main", help="name written next to the pinned SHA (branch or tag it came from)")
    s.add_argument("--no-labels", action="store_true", help="skip labels (only --into files)")
    sub.add_parser("list", help="list the repos of the kit with their kind")


FULL_BUILD = """
  full-build:
    if: github.event_name == 'pull_request' && contains(github.event.pull_request.labels.*.name, 'full-build')
    permissions:
      contents: read
    uses: MackyGames/macky-core/.github/workflows/full-build.yml@{core_ref} # {core_tag}
    with:
      needs-core: {needs_core}
      app-id: ${{ vars.MACKY_BOT_APP_ID }}
    secrets:
      app-key: ${{ secrets.MACKY_BOT_PRIVATE_KEY }}
"""


# ---------------------------------------------------------------- pure parts (tested)
def read_labels(path=None):
    """labels.tsv -> [{name, color, description}]; raises ValueError on a bad row."""
    path = path or os.path.join(comun.raiz_repo(), "tools", "plantillas", "labels.tsv")
    out, seen = [], set()
    with open(path, encoding="utf-8") as f:
        rows = [l.rstrip("\n") for l in f if l.strip()]
    if not rows or rows[0].split("\t") != ["name", "color", "description"]:
        raise ValueError("labels.tsv: header must be name<TAB>color<TAB>description")
    for n, row in enumerate(rows[1:], 2):
        cols = row.split("\t")
        if len(cols) != 3:
            raise ValueError("labels.tsv:%d: 3 columns expected" % n)
        name, color, desc = cols
        if not NAME_RE.match(name) or name in seen:
            raise ValueError("labels.tsv:%d: bad or repeated name %r" % (n, name))
        if not COLOR_RE.match(color):
            raise ValueError("labels.tsv:%d: color must be 6 lowercase hex digits" % n)
        if len(desc) > 100:
            raise ValueError("labels.tsv:%d: description over 100 characters" % n)
        seen.add(name)
        out.append({"name": name, "color": color, "description": desc})
    return out


def plan_labels(wanted, current):
    """(create, update, extra): what to do so `current` matches `wanted` (both lists of dicts)."""
    cur = {l["name"].lower(): l for l in current}
    create, update = [], []
    for w in wanted:
        c = cur.get(w["name"].lower())
        if c is None:
            create.append(w)
        elif c.get("color", "").lower() != w["color"] or (c.get("description") or "") != w["description"] or c["name"] != w["name"]:
            update.append(w)
    names = {w["name"].lower() for w in wanted}
    extra = sorted(l["name"] for l in current if l["name"].lower() not in names)
    return create, update, extra


def dependabot_yml(tracked_files):
    """dependabot.yml: github-actions always; npm for each folder with a package-lock.json."""
    npm_dirs = sorted({"/" + os.path.dirname(f) if os.path.dirname(f) else "/"
                       for f in tracked_files if os.path.basename(f) == "package-lock.json"})
    out = ["# Repo kit (macky-core `macky repos sync`). Weekly, grouped, 7-day cooldown.",
           "version: 2", "updates:"]
    eco = [("github-actions", "/")] + [("npm", d) for d in npm_dirs]
    for kind, d in eco:
        out += ["  - package-ecosystem: %s" % kind,
                "    directory: \"%s\"" % d,
                "    schedule:",
                "      interval: weekly",
                "    cooldown:",
                "      default-days: 7",
                "    labels: [\"dependencies\"]",
                "    groups:",
                "      %s:" % ("actions" if kind == "github-actions" else "npm" + d.replace("/", "-").rstrip("-")),
                "        patterns: [\"*\"]"]
    return "\n".join(out) + "\n"


def render_kit(repo, tracked_files, core_ref, core_tag="main"):
    """{relative path under .github/: text} for `repo`."""
    # A repo not listed yet (a new game from `macky nuevo`) gets the game kit.
    info = REPOS.get(repo, {"kind": "game", "allow": "^data/coverage/"})
    base = os.path.join(comun.raiz_repo(), "tools", "plantillas", "github")
    files = {}
    for rel in ("pull_request_template.md", "CODEOWNERS", "ISSUE_TEMPLATE/1-symptom.yml", "ISSUE_TEMPLATE/2-request.yml",
                "ISSUE_TEMPLATE/3-task.yml", "ISSUE_TEMPLATE/4-epic.yml", "ISSUE_TEMPLATE/config.yml",
                "workflows/pr-labeler.yml"):
        with open(os.path.join(base, rel), encoding="utf-8") as f:
            files[rel] = f.read()
    with open(os.path.join(base, "labeler-%s.yml" % info["kind"]), encoding="utf-8") as f:
        files["labeler.yml"] = f.read()
    files["dependabot.yml"] = dependabot_yml(tracked_files)
    if info["kind"] != "core":
        # macky-core runs its own ci.yml, which calls checks.yml locally.
        with open(os.path.join(base, "workflows", "checks.yml"), encoding="utf-8") as f:
            txt = f.read()
        fb = ""
        if info["kind"] in ("game", "bridge", "engine"):
            fb = FULL_BUILD.replace("{needs_core}", "true" if info["kind"] == "game" else "false")
        txt = txt.replace("{full_build}", fb)
        txt = txt.replace("{core_ref}", core_ref).replace("{core_tag}", core_tag).replace("{allow_paths}", info.get("allow", ""))
        files["workflows/checks.yml"] = txt
    return files


# ---------------------------------------------------------------- gh
def gh(args, check=True):
    r = subprocess.run(["gh"] + args, capture_output=True, text=True)
    if check and r.returncode != 0:
        raise SystemExit("gh %s: %s" % (" ".join(args[:3]), r.stderr.strip()[:300]))
    return r.stdout


def current_labels(repo):
    return json.loads(gh(["label", "list", "-R", "%s/%s" % (ORG, repo), "--limit", "500", "--json", "name,color,description"]))


def issue_type_ids():
    return {t["name"]: t["id"] for t in json.loads(gh(["api", "orgs/%s/issue-types" % ORG]))}


def migrate_before_prune(repo, extra, area_names, apply):
    """Type labels -> issue types; issues without an area label get needs-triage. Returns lines to print."""
    lines = []
    issues = json.loads(gh(["issue", "list", "-R", "%s/%s" % (ORG, repo), "--state", "open", "--limit", "1000",
                            "--json", "number,labels"]))
    for it in issues:
        names = {l["name"] for l in it["labels"]}
        for lab, typ in TYPE_LABELS.items():
            if lab in names and lab in extra:
                lines.append("  #%d %s -> type %s" % (it["number"], lab, typ))
                if apply:
                    gh(["api", "-X", "PATCH", "repos/%s/%s/issues/%d" % (ORG, repo, it["number"]), "-f", "type=" + typ])
        if not names & area_names and "needs-triage" not in names:
            lines.append("  #%d no area label -> needs-triage" % it["number"])
            if apply:
                gh(["issue", "edit", str(it["number"]), "-R", "%s/%s" % (ORG, repo), "--add-label", "needs-triage"])
    return lines


def sync_labels(repo, wanted, apply, prune):
    create, update, extra = plan_labels(wanted, current_labels(repo))
    print("%s: %d to create, %d to update, %d not in the TSV%s" % (repo, len(create), len(update), len(extra),
                                                                   (": " + ", ".join(extra)) if extra else ""))
    for w in create + update:
        verb = "create" if w in create else "update"
        if apply:
            gh(["label", "create", w["name"], "-R", "%s/%s" % (ORG, repo), "--color", w["color"],
                "--description", w["description"], "--force"])
        print("  %s %s%s" % (verb, w["name"], "" if apply else " (dry run)"))
    if prune and extra:
        area = {w["name"] for w in wanted if w["name"].startswith("area:")}
        for l in migrate_before_prune(repo, set(extra), area, apply):
            print(l)
        for name in extra:
            if apply:
                gh(["label", "delete", name, "-R", "%s/%s" % (ORG, repo), "--yes"])
            print("  delete %s%s" % (name, "" if apply else " (dry run)"))
    return 0


def default_core_ref():
    r = subprocess.run(["git", "-C", comun.raiz_repo(), "rev-parse", "origin/main"], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("no origin/main in macky-core: pass --core-ref <sha>")
    return r.stdout.strip()


def copy_kit(repo, into, core_ref, core_tag, apply):
    tracked = subprocess.run(["git", "-C", into, "ls-files"], capture_output=True, text=True, check=True).stdout.split()
    files = render_kit(repo, tracked, core_ref, core_tag)
    for rel, text in sorted(files.items()):
        dest = os.path.join(into, ".github", rel)
        old = open(dest, encoding="utf-8").read() if os.path.exists(dest) else None
        state = "same" if old == text else ("new" if old is None else "changed")
        print("  .github/%s: %s%s" % (rel, state, "" if apply or state == "same" else " (dry run)"))
        if apply and state != "same":
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest, "w", encoding="utf-8") as f:
                f.write(text)
    return 0


def ejecutar(args):
    if args.accion == "list":
        for r in sorted(REPOS):
            print("%-20s %s" % (r, REPOS[r]["kind"]))
        return 0
    if args.accion != "sync":
        print("uso: macky repos sync [--apply] [--repo X] [--into CHECKOUT] | macky repos list", file=sys.stderr)
        return 2
    if shutil.which("gh") is None and not args.no_labels:
        print("gh is not installed", file=sys.stderr)
        return 2
    if args.prune and not args.apply:
        print("(--prune without --apply: dry run of the deletions)")
    repos = args.repo or sorted(REPOS)
    bad = [r for r in repos if r not in REPOS]
    if bad:
        print("unknown repo: %s" % ", ".join(bad), file=sys.stderr)
        return 2
    if args.into and len(repos) != 1:
        print("--into needs exactly one --repo", file=sys.stderr)
        return 2
    if not args.no_labels:
        wanted = read_labels()
        for r in repos:
            sync_labels(r, wanted, args.apply, args.prune)
    if args.into:
        copy_kit(repos[0], os.path.abspath(args.into), args.core_ref or default_core_ref(), args.core_tag, args.apply)
    return 0
