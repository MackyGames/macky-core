"""Tests of the repo kit: labels.tsv, `macky repos`, exe_sha256.txt columns, locale check and workflows.

Run: python3 -I tests/test_repo_kit.py   (ctest registers it as repo_kit). Stdlib only, no network.
"""
import importlib.machinery
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.dont_write_bytecode = True

from macky_cli import repos  # noqa: E402


def load_script(name, path):
    loader = importlib.machinery.SourceFileLoader(name, path)
    spec = importlib.util.spec_from_loader(name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


importer = load_script("import_friend_data", os.path.join(ROOT, "tools", "import_friend_data"))
sync = load_script("sync_games", os.path.join(ROOT, "infra", "cache-worker", "scripts", "sync_games.py"))
locale_check = load_script("check_locale", os.path.join(ROOT, "tools", "ci", "check_locale.py"))

SHA_A = "94ca5098cc5d715d883304e6850d4ab043c47cc4c142dbfa85f82edb37d44cb0"
SHA_B = "a" * 64
WORKFLOWS = os.path.join(ROOT, ".github", "workflows")


class Labels(unittest.TestCase):
    def test_tsv_is_valid_and_complete(self):
        labels = repos.read_labels()
        names = {l["name"] for l in labels}
        for n in ("area:cpu", "area:gpu", "area:win32", "area:prep", "area:stores", "area:ux", "area:kb", "area:tooling",
                  "needs-triage", "needs-info", "ready-for-agent", "ready-for-human", "wontfix", "duplicate", "upstream",
                  "full-build", "ci", "dependencies", "accessibility"):
            self.assertIn(n, names)
        for r in repos.REPOS:
            self.assertIn("request:" + r, names)
        for t in repos.TYPE_LABELS:
            self.assertNotIn(t, names, "type labels are issue types now")
        self.assertEqual(len(repos.REPOS), 18)

    def test_bad_tsv_rejected(self):
        with tempfile.NamedTemporaryFile("w", suffix=".tsv", delete=False) as f:
            f.write("name\tcolor\tdescription\nArea\tzzzzzz\tx\n")
        try:
            with self.assertRaises(ValueError):
                repos.read_labels(f.name)
        finally:
            os.remove(f.name)

    def test_plan(self):
        wanted = [{"name": "a", "color": "000000", "description": "x"}, {"name": "b", "color": "111111", "description": "y"}]
        current = [{"name": "a", "color": "000000", "description": "x"}, {"name": "B", "color": "111111", "description": "y"},
                   {"name": "bug", "color": "d73a4a", "description": ""}]
        create, update, extra = repos.plan_labels(wanted, current)
        self.assertEqual(create, [])
        self.assertEqual([u["name"] for u in update], ["b"])  # case fixed
        self.assertEqual(extra, ["bug"])


class Kit(unittest.TestCase):
    def test_game_kit(self):
        files = repos.render_kit("sims2-mac", ["src/main.cpp"], "0" * 40, "main")
        caller = files["workflows/checks.yml"]
        self.assertIn("macky-core/.github/workflows/checks.yml@" + "0" * 40 + " # main", caller)
        self.assertIn('allow-paths: "^data/coverage/"', caller)
        self.assertIn("full-build.yml@", caller)
        self.assertIn("needs-core: true", caller)
        self.assertNotRegex(caller, r"\{[a-z_]+\}", "placeholder left")
        self.assertIn("package-ecosystem: github-actions", files["dependabot.yml"])
        self.assertNotIn("npm", files["dependabot.yml"])
        self.assertIn("area:prep", files["labeler.yml"])

    def test_core_and_store(self):
        core = repos.render_kit("macky-core", ["infra/cache-worker/package-lock.json"], "0" * 40)
        self.assertNotIn("workflows/checks.yml", core)  # macky-core runs ci.yml
        self.assertIn('directory: "/infra/cache-worker"', core["dependabot.yml"])
        store = repos.render_kit("macky-store", [], "0" * 40)
        self.assertNotIn("full-build", store["workflows/checks.yml"])

    def test_core_github_matches_templates(self):
        """macky-core's own .github/ is the kit as `macky repos sync` writes it."""
        tracked = subprocess.run(["git", "-C", ROOT, "ls-files"], capture_output=True, text=True).stdout.split()
        for rel, text in repos.render_kit("macky-core", tracked, "0" * 40).items():
            p = os.path.join(ROOT, ".github", rel)
            self.assertTrue(os.path.exists(p), rel)
            self.assertEqual(open(p, encoding="utf-8").read(), text, rel)

    def test_issue_forms_have_types(self):
        d = os.path.join(ROOT, "tools", "templates", "github", "ISSUE_TEMPLATE")
        types = set()
        for f in os.listdir(d):
            if f != "config.yml":
                m = re.search(r"^type: (\w+)$", open(os.path.join(d, f), encoding="utf-8").read(), re.M)
                self.assertTrue(m, f)
                types.add(m.group(1))
        self.assertEqual(types, {"Bug", "Feature", "Task", "Epic"})


class Workflows(unittest.TestCase):
    def all_workflow_texts(self):
        out = {}
        for d in (WORKFLOWS, os.path.join(ROOT, "tools", "templates", "github", "workflows")):
            for f in os.listdir(d):
                out[os.path.join(d, f)] = open(os.path.join(d, f), encoding="utf-8").read()
        return out

    def test_actions_pinned_by_sha(self):
        for path, text in self.all_workflow_texts().items():
            for m in re.finditer(r"uses:\s*([^\s#]+)", text):
                ref = m.group(1)
                if ref.startswith("./"):
                    continue
                self.assertRegex(ref, r"@([0-9a-f]{40}|\{core_ref\})$", "%s: %s not pinned by SHA" % (path, ref))

    def test_every_job_has_timeout_or_is_reusable(self):
        for path, text in self.all_workflow_texts().items():
            jobs = re.split(r"\n  (?=[a-z][a-z0-9_-]*:\n)", text.split("\njobs:\n", 1)[1])
            for j in jobs:
                if "uses:" in j.split("steps:")[0] and "runs-on" not in j:
                    continue
                self.assertIn("timeout-minutes", j, "%s: job without timeout:\n%s" % (path, j[:80]))

    def test_repo_lists_match(self):
        for f in ("daily-health.yml", "weekly-security.yml"):
            text = open(os.path.join(WORKFLOWS, f), encoding="utf-8").read()
            found = set(re.findall(r"\b([a-z0-9]+(?:-[a-z0-9]+)*-(?:mac|core|arm|bridge|store))\b", text))
            self.assertEqual(found & set(repos.REPOS), set(repos.REPOS), f)

    def test_seed_key_only_in_publish(self):
        text = open(os.path.join(WORKFLOWS, "cache-import.yml"), encoding="utf-8").read()
        jobs = text.split("\njobs:\n", 1)[1]
        publish = jobs[jobs.index("\n  publish:"):]
        self.assertEqual(text.count("secrets.MACKY_SEED_KEY"), 1)
        self.assertIn("secrets.MACKY_SEED_KEY", publish)


class ExeList(unittest.TestCase):
    def write(self, text):
        d = tempfile.mkdtemp()
        os.makedirs(os.path.join(d, "data"))
        with open(os.path.join(d, "data", "exe_sha256.txt"), "w", encoding="utf-8") as f:
            f.write(text)
        return d

    def test_old_and_new_lines(self):
        d = self.write("# comment\n%s  # rld-s2mg\n%s retail-cd-1.0 Sims2EP9.exe  # CD\n%s dup\n" % (SHA_A, SHA_B.upper(), SHA_A))
        exes = importer.load_exes(os.path.join(d, "data"))
        self.assertEqual(exes, [{"sha": SHA_A, "edition": "", "exe": ""},
                                {"sha": SHA_B, "edition": "retail-cd-1.0", "exe": "Sims2EP9.exe"}])
        self.assertEqual(importer.load_expected(os.path.join(d, "data"), []), {SHA_A, SHA_B})
        self.assertEqual(sync.exes_of(d), [(SHA_A, "", ""), (SHA_B, "retail-cd-1.0", "Sims2EP9.exe")])
        self.assertEqual(sync.shas_of(d), [SHA_A, SHA_B])

    def test_games_in_toml(self):
        text = open(os.path.join(ROOT, "infra", "cache-worker", "wrangler.toml"), encoding="utf-8").read()
        self.assertIn("sims2-mac", sync.games_in_toml(text))

    def test_remote_state_roundtrip(self):
        base, st = tempfile.mkdtemp(), os.path.join(tempfile.mkdtemp(), "s.txt")
        tool = os.path.join(ROOT, "tools", "import_friend_data")
        common = [sys.executable, "-I", tool, "--game", "sims2-mac", "--state", st, "--r2-dir", base]
        subprocess.run(common + ["--r2-state", "download"], check=True, capture_output=True)
        self.assertEqual(open(st).read(), "")
        with open(st, "a") as f:
            f.write("sims2-mac/2026-12-10/x.json.gz importado\n")
        subprocess.run(common + ["--r2-state", "upload"], check=True, capture_output=True)
        os.remove(st)
        subprocess.run(common + ["--r2-state", "download"], check=True, capture_output=True)
        self.assertIn("importado", open(st).read())
        # --delete-pending needs only the state and the bucket. The state words (importado, borrado) are on-disk format.
        obj = os.path.join(base, "sims2-mac", "2026-12-10", "x.json.gz")
        os.makedirs(os.path.dirname(obj))
        open(obj, "wb").write(b"x")
        subprocess.run(common + ["--from-r2", "--delete-pending"], check=True, capture_output=True)
        self.assertFalse(os.path.exists(obj))
        self.assertIn("borrado", open(st).read())


class Locale(unittest.TestCase):
    def test_repo_tables_pass(self):
        d = os.path.join(ROOT, "locale")
        tables = {f[:-8]: locale_check.read_table(os.path.join(d, f)) for f in os.listdir(d) if f.endswith(".strings")}
        self.assertEqual(locale_check.problems(tables), [])

    def test_detects_problems(self):
        tables = {"en": {"a": "x {0}", "b": "y", "d": "w"}, "es": {"a": "x", "c": "z", "d": "w}"}}
        errs = locale_check.problems(tables)
        self.assertTrue(any("missing key b" in e for e in errs))
        self.assertTrue(any("not in en: c" in e for e in errs))
        self.assertTrue(any("placeholders" in e for e in errs))
        self.assertTrue(any("stray brace" in e for e in errs))


if __name__ == "__main__":
    unittest.main(verbosity=1)
