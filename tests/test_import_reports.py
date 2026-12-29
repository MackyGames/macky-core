"""tools/import_reports: one issue per failure, never a log or an id in it (no network, no gh).

    python3 -I tests/test_import_reports.py
"""
import argparse
import contextlib
import datetime
import gzip
import importlib.machinery
import importlib.util
import io
import json
import os
import tempfile

sys_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools", "import_reports")
loader = importlib.machinery.SourceFileLoader("import_reports", sys_path)
imp = importlib.util.module_from_spec(importlib.util.spec_from_loader("import_reports", loader))
loader.exec_module(imp)
tools = imp.shared()

TODAY = datetime.date(2026, 12, 28)


class FakeGitHub:
    def __init__(self):
        self.all, self.writes = [], 0

    def issues(self):
        return [dict(i) for i in self.all]

    def create(self, name, text):
        self.writes += 1
        self.all.append({"number": len(self.all) + 1, "title": name, "body": text})

    def update(self, number, text):
        self.writes += 1
        self.all[number - 1]["body"] = text.replace("\n", "\r\n")  # GitHub hands it back like this


def report(mac, **extra):
    r = {"v": 1, "memory_gb": 24, "game_id": "game-a", "exe_sha256": "a" * 64, "app_version": "1.0.0", "core_version": "163d1ee",
         "report_id": mac * 32, "mac_model": "Mac16,1", "chip": "Apple M4 Pro", "macos": "27.4", "kind": "crash", "where": "play",
         "code": "signal_11", "at": "1400abcde", "log": "SECRET LOG LINE\n", "received": "2026-12-28"}
    r.update(extra)
    return r


with tempfile.TemporaryDirectory() as d:
    count = [0]

    def put(r, day="2026-12-28", game="game-a"):
        count[0] += 1
        key = "reports/%s/%s/%s-%016x.json.gz" % (game, day, r.get("report_id", "f" * 32), count[0])
        os.makedirs(os.path.dirname(os.path.join(d, key)), exist_ok=True)
        with open(os.path.join(d, key), "wb") as f:
            f.write(gzip.compress(json.dumps(r).encode()))
        return os.path.join(d, key)

    gh = FakeGitHub()

    def go(today=TODAY, **extra):
        args = argparse.Namespace(game="game-a", apply=True, show=None, verbose=False, r2_dir=d, keys=None, bucket="b")
        vars(args).update(extra)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = imp.run(args, tools, gh, today)
        return code, out.getvalue()

    # The same failure on two Macs, one of them twice: one issue that says two Macs.
    put(report("1")), put(report("1", log="other\n")), put(report("2", mac_model="Mac15,3", chip="Apple M3", memory_gb=16))
    old = put(report("3"), day="2026-11-01")
    put({"game_id": "game-a", "log": "x"}), put(report("4", code="<img>")), put(report("5"), game="game-b")
    code, out = go(apply=False)
    assert code == 0 and gh.writes == 0 and os.path.exists(old) and "1 issues to open" in out and "2 damaged" in out, out
    code, out = go()
    assert len(gh.all) == 1 and not os.path.exists(old), out
    text = gh.all[0]["body"]
    assert "| Macs, last 30 days | 2 |" in text and "| Reports, last 30 days | 3 |" in text and "Mac15,3, Apple M3, 16 GB (1)" in text, text
    assert gh.all[0]["title"] == "Player report: the game ended: signal_11 at 0x1400abcde (1.0.0)"
    for private in ("SECRET", "1" * 32, "2" * 32):
        assert private not in text and private not in out

    # The next day with nothing new writes nothing. With one more, the same issue, and it remembers the first day.
    go()
    assert gh.writes == 1
    put(report("6"), day="2027-02-10")
    go(datetime.date(2027, 2, 10))
    assert len(gh.all) == 1 and gh.writes == 2
    assert "| Macs, last 30 days | 1 |" in gh.all[0]["body"] and "| First seen | 2026-12-28 |" in gh.all[0]["body"], gh.all[0]["body"]
    go(datetime.date(2027, 2, 10))
    assert gh.writes == 2  # GitHub's line endings are not a change

    # Another version, another step: other issues.
    put(report("6", app_version="1.0.1"), day="2027-02-10"), put(report("6", kind="step", where="translate", code="build_failed", at="", exe_sha256=""), day="2027-02-10")
    go(datetime.date(2027, 2, 10))
    assert len(gh.all) == 3 and any(i["title"] == "Player report: the step translate failed: build_failed (1.0.0)" for i in gh.all)

    # The logs are read on a person's screen, never in a workflow.
    os.environ.pop("GITHUB_ACTIONS", None)
    sig = imp.MARK_RE.search(gh.all[0]["body"]).group(1)
    code, out = go(datetime.date(2027, 2, 10), show=sig)
    assert code == 0 and "SECRET LOG LINE" in out
    os.environ["GITHUB_ACTIONS"] = "true"
    try:
        go(datetime.date(2027, 2, 10), show=sig)
        raise AssertionError("--show ran in a workflow")
    except SystemExit:
        pass
print("import_reports: ok")
