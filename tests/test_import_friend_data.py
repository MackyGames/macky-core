"""Validation and merge of tools/import_friend_data (without touching any real repo).

    python3 -I tests/test_import_friend_data.py <path of macky_pso_seed>
"""
import base64
import contextlib
import gzip
import json
import importlib.machinery
import importlib.util
import io
import os
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = sys.argv[1]
loader = importlib.machinery.SourceFileLoader("import_friend_data", os.path.join(HERE, "..", "tools", "import_friend_data"))
spec = importlib.util.spec_from_loader("import_friend_data", loader)
imp = importlib.util.module_from_spec(spec)
loader.exec_module(imp)

SHA_A = "a" * 64
SHA_B = "b" * 64


def fnv1a(s):
    h = 2166136261
    for c in s.encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return h


def key_line(seed):
    """A valid P2 line (same format as macky::FormatPipelineKey)."""
    h = lambda v: "%x" % v
    f = ["P2", h(0x1000 + seed), h(0x2000 + seed), h(0), h(1), h(0), h(0), h(1),
         ",".join([h(16)] + ["0"] * 15), h(0), h(0), h(0), h(0xF),
         ",".join([h(80), "0", "0", "0"]), h(0), h(1), h(0), h(0), h(0), ",".join(["0"] * 16)]
    s = "\t".join(f)
    return s + "\t" + h(fnv1a(s))


def key_line_d3d12(seed, state="1"):
    """A valid D1 compute line (same format as macky::d3d12::FormatPsoKey)."""
    s = "D1\tc\t%x,0,0,0,0\t7\t%s\t" % (0x1000 + seed, state)
    h = 0xCBF29CE484222325
    for c in s.encode():
        h = ((h ^ c) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return s + "%x" % h


def make_zip(path, sha=SHA_A, pso=None, bits=None, edges=None, extra=None, fmt="macky-diag-1"):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("info.txt", "format=%s\napp=Test\nexe_sha256=%s\nmac_model=Mac14,2\ngpu=Apple M2\nmacos=26.0\n" % (fmt, sha))
        if pso is not None:
            z.writestr("pso_user.tsv", "".join(l + "\n" for l in pso))
        if bits is not None:
            z.writestr("coverage/exec.bin", bytes(bits))
            z.writestr("coverage/edges.txt", edges or "")
        z.writestr("log.txt", "log with /Users/x\n")
        for n, d in (extra or {}).items():
            z.writestr(n, d)


def run(argv):
    out = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
        code = imp.main(argv)
    return code, out.getvalue()


def tree(d):
    return sorted(os.path.relpath(os.path.join(r, f), d) for r, _, fs in os.walk(d) for f in fs)


with tempfile.TemporaryDirectory() as tmp:
    data = os.path.join(tmp, "data")
    zips = os.path.join(tmp, "zips")
    os.makedirs(data)
    os.makedirs(zips)
    with open(os.path.join(data, "exe_sha256.txt"), "w") as f:
        f.write("# expected exe\n%s  Sims2EP9.exe\n" % SHA_A)

    # Friend 1: 3 pipelines + one corrupt line, 4 bytes of coverage.
    make_zip(os.path.join(zips, "friend1.zip"), pso=[key_line(1), key_line(2), key_line(3), "P2\tjunk"],
             bits=[0x0F, 0x00, 0x01, 0x80], edges="call 401000 402000\nret 402010 401005\n")
    # Friend 2: repeats 1 and 2, adds 4; overlapping coverage.
    make_zip(os.path.join(zips, "friend2.zip"), pso=[key_line(2), key_line(1), key_line(4)],
             bits=[0x0F, 0xF0, 0x00, 0x80], edges="call 401000 402000\nicall 403000 404000\n")
    # Rejections: unknown exe with coverage only, invalid SHA-256, unexpected file (a dylib), not a zip,
    # old format, broken edge, coverage of another size.
    make_zip(os.path.join(zips, "x_other_exe.zip"), sha=SHA_B, bits=[1, 2, 3, 4], edges="")
    make_zip(os.path.join(zips, "x_sha.zip"), sha="not-a-sha", pso=[key_line(9)])
    make_zip(os.path.join(zips, "x_dylib.zip"), pso=[key_line(9)], extra={"sims2_native.dylib": b"\xcf\xfa"})
    with open(os.path.join(zips, "x_junk.zip"), "wb") as f:
        f.write(b"not a zip")
    make_zip(os.path.join(zips, "x_format.zip"), pso=[key_line(9)], fmt="other-1")
    make_zip(os.path.join(zips, "x_edge.zip"), pso=[key_line(9)], bits=[1, 2, 3, 4], edges="call zz 1\n")
    make_zip(os.path.join(zips, "x_size.zip"), pso=[key_line(9)], bits=[1, 2, 3], edges="")

    # Preview: reports but does not write.
    code, text = run([zips, "--game", "x", "--data-dir", data, "--pso-seed", TOOL])
    assert code == 1, text  # there were rejections
    assert tree(data) == ["exe_sha256.txt"], tree(data)
    assert "Preview" in text and "pipelines: 0 -> 4 (+4)" in text, text
    for n in ("x_other_exe", "x_sha", "x_dylib", "x_junk", "x_format", "x_edge"):
        assert any(l.startswith(n) and "REJECTED" in l for l in text.splitlines()), (n, text)
    assert "not the one the repo expects" in text and "unexpected files" in text
    assert "without a valid exe_sha256" in text, text
    # friend1 adds 3 pso (the corrupt one does not count) and 4 + 1 + 1 = 6 instructions; friend2 1 pso and 4 more, 1 edge.
    l1 = next(l for l in text.splitlines() if l.startswith("friend1"))
    l2 = next(l for l in text.splitlines() if l.startswith("friend2"))
    assert l1.split()[2:] == ["3", "6", "2", "1"], l1
    assert l2.split()[2:] == ["1", "4", "1", "0"], l2

    # Apply: merged manifest without duplicates, OR'ed coverage + merged edges, never the log.
    code, text = run([os.path.join(zips, "friend1.zip"), os.path.join(zips, "friend2.zip"), "--game", "x",
                      "--data-dir", data, "--pso-seed", TOOL, "--apply"])
    assert code == 0, text
    assert tree(data) == ["coverage/%s/edges.txt" % SHA_A, "coverage/%s/exec.bin" % SHA_A, "exe_sha256.txt", "pso_manifest.tsv"], tree(data)
    man = open(os.path.join(data, "pso_manifest.tsv")).read().splitlines()
    keys = [l for l in man if l and not l.startswith("#")]
    assert keys == [key_line(i) for i in (1, 2, 3, 4)], keys
    cdir = os.path.join(data, "coverage", SHA_A)
    assert list(open(os.path.join(cdir, "exec.bin"), "rb").read()) == [0x0F, 0xF0, 0x01, 0x80]
    assert open(os.path.join(cdir, "edges.txt")).read() == "call 401000 402000\nicall 403000 404000\nret 402010 401005\n"
    for r, _, fs in os.walk(data):
        for f in fs:
            assert b"/Users/x" not in open(os.path.join(r, f), "rb").read()

    # Second time: nothing new and nothing changes (old --juego alias).
    before = {f: open(os.path.join(data, f), "rb").read() for f in tree(data)}
    code, text = run([zips, "--juego", "x", "--data-dir", data, "--pso-seed", TOOL, "--apply"])
    assert "pipelines: 4 -> 4 (+0)" in text, text
    assert {f: open(os.path.join(data, f), "rb").read() for f in tree(data)} == before

    # Coverage of another size than the repo's is rejected even if the exe matches.
    code, text = run([os.path.join(zips, "x_size.zip"), "--game", "x", "--data-dir", data, "--pso-seed", TOOL, "--apply"])
    assert code == 1 and "the repo has 4" in text, text

    # Unknown exe SHA-256 (another edition): pipelines are shared and accepted, coverage is skipped.
    data_unknown = os.path.join(tmp, "data_unknown")
    zips_unknown = os.path.join(tmp, "zips_unknown")
    os.makedirs(data_unknown)
    os.makedirs(zips_unknown)
    open(os.path.join(data_unknown, "exe_sha256.txt"), "w").write("%s  exe\n" % SHA_A)
    make_zip(os.path.join(zips_unknown, "other_edition.zip"), sha=SHA_B, pso=[key_line(10), key_line(11)],
             bits=[0x0F, 0x00, 0x01, 0x80], edges="call 401000 402000\n")
    code, text = run([zips_unknown, "--game", "x", "--data-dir", data_unknown, "--pso-seed", TOOL])
    assert code == 0, text
    assert "pipelines: 0 -> 2 (+2)" in text, text
    assert "not in exe_sha256.txt: pipelines accepted, coverage skipped" in text, text
    assert tree(data_unknown) == ["exe_sha256.txt"], tree(data_unknown)
    code, text = run([zips_unknown, "--game", "x", "--data-dir", data_unknown, "--pso-seed", TOOL, "--apply"])
    assert code == 0, text
    assert "not in exe_sha256.txt: pipelines accepted, coverage skipped" in text, text
    assert tree(data_unknown) == ["exe_sha256.txt", "pso_manifest.tsv"], tree(data_unknown)
    keys = [l for l in open(os.path.join(data_unknown, "pso_manifest.tsv")).read().splitlines() if l and not l.startswith("#")]
    assert keys == [key_line(10), key_line(11)], keys
    assert not os.path.exists(os.path.join(data_unknown, "coverage", SHA_B))
    # Invalid payload or no valid pipelines from an unknown exe is still rejected.
    make_zip(os.path.join(zips_unknown, "other_bad_edge.zip"), sha=SHA_B, pso=[key_line(12)],
             bits=[0x0F, 0x00, 0x01, 0x80], edges="call zz 1\n")
    make_zip(os.path.join(zips_unknown, "other_no_pso.zip"), sha=SHA_B, pso=["P2\tjunk"])
    before_unknown = {f: open(os.path.join(data_unknown, f), "rb").read() for f in tree(data_unknown)}
    code, text = run([os.path.join(zips_unknown, "other_bad_edge.zip"), os.path.join(zips_unknown, "other_no_pso.zip"),
                      "--game", "x", "--data-dir", data_unknown, "--pso-seed", TOOL, "--apply"])
    assert code == 1, text
    for n in ("other_bad_edge", "other_no_pso"):
        assert any(l.startswith(n) and "REJECTED" in l for l in text.splitlines()), (n, text)
    assert "edges.txt line 1 is invalid" in text and "not the one the repo expects" in text, text
    assert {f: open(os.path.join(data_unknown, f), "rb").read() for f in tree(data_unknown)} == before_unknown

    # ---------------------------------------------------------------- --from-r2 (local copy of the bucket)
    def varints(offsets):
        out, prev = bytearray(), 0
        for o in offsets:
            d, prev = o - prev, o
            while True:
                out.append((d & 0x7F) | (0x80 if d > 0x7F else 0))
                d >>= 7
                if not d:
                    break
        return bytes(out)

    def put_obj(r2, key, obj):
        path = os.path.join(r2, key)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(gzip.compress(json.dumps(obj).encode()))

    def obj(sha=SHA_A, game="game", pso=(), addrs=None, edges="", **extra):
        o = {"v": 1, "game_id": game, "exe_sha256": sha, "app_version": "1.0", "install_id": "ab" * 16, "pso": list(pso),
             "received_at": "2026-12-01T00:00:00Z"}
        if addrs is not None:
            o["cov"] = {"image_size": 32, "addrs": base64.b64encode(gzip.compress(varints(addrs))).decode(),
                        "edges": base64.b64encode(gzip.compress(edges.encode())).decode()}
        o.update(extra)
        return o

    r2 = os.path.join(tmp, "r2")
    state = os.path.join(tmp, "state.txt")
    data2 = os.path.join(tmp, "data2")
    os.makedirs(os.path.join(tmp, "game"))
    os.makedirs(data2)
    open(os.path.join(data2, "exe_sha256.txt"), "w").write("%s  exe\n" % SHA_A)
    put_obj(r2, "game/%s/2026-12-01/%s-aaaa.json.gz" % (SHA_A, "ab" * 16), obj(pso=[key_line(1), key_line(2), "P2\tjunk"], addrs=[0, 3, 9], edges="call 401000 402000\n"))
    put_obj(r2, "game/%s/2026-12-01/%s-bbbb.json.gz" % (SHA_A, "ab" * 16), obj(pso=[key_line(2), key_line(3)], addrs=[3, 20], edges="ret 1 2\n"))
    # Unknown exe SHA-256: its pipelines are accepted, its coverage is skipped.
    put_obj(r2, "game/%s/2026-12-01/x-otherexe.json.gz" % SHA_B, obj(sha=SHA_B, pso=[key_line(9)], addrs=[0, 3], edges="call 401000 402000\n"))
    put_obj(r2, "game/%s/2026-12-01/x-field.json.gz" % SHA_A, obj(pso=[key_line(9)], email="a@b.c"))
    put_obj(r2, "game/%s/2026-12-01/x-game.json.gz" % SHA_A, obj(game="other", pso=[key_line(9)]))
    put_obj(r2, "game/%s/2026-12-01/x-outside.json.gz" % SHA_A, obj(pso=[], addrs=[32]))
    argv = ["--from-r2", "--r2-dir", r2, "--game", os.path.join(tmp, "game"), "--data-dir", data2, "--pso-seed", TOOL, "--state", state]
    code, text = run(argv)
    assert code == 1 and "Preview" in text and "pipelines: 0 -> 4 (+4)" in text, text
    assert "not in exe_sha256.txt: pipelines accepted, coverage skipped" in text, text
    assert not os.path.exists(state) and tree(data2) == ["exe_sha256.txt"]
    for n in ("x-field", "x-game", "x-outside"):
        assert any(l.startswith(n) and "REJECTED" in l for l in text.splitlines()), (n, text)
    code, text = run(argv + ["--apply", "--delete-imported"])
    assert code == 1, text
    keys = [l for l in open(os.path.join(data2, "pso_manifest.tsv")).read().splitlines() if l and not l.startswith("#")]
    assert keys == [key_line(i) for i in (1, 2, 3, 9)], keys
    c2 = os.path.join(data2, "coverage", SHA_A)
    assert list(open(os.path.join(c2, "exec.bin"), "rb").read()) == [0x09, 0x02, 0x10, 0x00], list(open(os.path.join(c2, "exec.bin"), "rb").read())
    assert open(os.path.join(c2, "edges.txt")).read() == "call 401000 402000\nret 1 2\n"
    assert not os.path.exists(os.path.join(data2, "coverage", SHA_B))
    # What was accepted was deleted from the bucket; the rejected objects stay (for review) and are noted in the state.
    left = sorted(os.path.basename(os.path.join(r, f)) for r, _, fs in os.walk(r2) for f in fs)
    assert left == ["x-field.json.gz", "x-game.json.gz", "x-outside.json.gz"], left
    st = open(state).read()
    # The state file keeps its on-disk words (importado / rechazado / borrado) so existing state stays valid.
    assert st.count("importado") == 3 and st.count("rechazado") == 3 and st.count("borrado") == 3, st
    # --delete-imported already marked the accepted objects as deleted, so --delete-pending does nothing and
    # the state file stays consistent (no duplicate delete attempts).
    code, text = run(["--game", os.path.join(tmp, "game"), "--r2-dir", r2, "--state", state, "--delete-pending"])
    assert code == 0 and "0 objects already merged" in text, text
    assert open(state).read() == st
    # Second run, with the old Spanish flags: nothing new, nothing changes.
    before = {f: open(os.path.join(data2, f), "rb").read() for f in tree(data2)}
    old_argv = ["--desde-r2", "--r2-dir", r2, "--juego", os.path.join(tmp, "game"), "--data-dir", data2, "--pso-seed", TOOL,
                "--estado", state, "--apply"]
    code, text = run(old_argv)
    assert code == 0 and {f: open(os.path.join(data2, f), "rb").read() for f in tree(data2)} == before, text

    # Direct3D 12: its lines go to their own list, also in an upload that brings both kinds. Out of range counts as corrupt.
    r12, data12 = os.path.join(tmp, "r12"), os.path.join(tmp, "data12")
    os.makedirs(data12)
    open(os.path.join(data12, "exe_sha256.txt"), "w").write("%s  exe\n" % SHA_A)
    odd = key_line_d3d12(9).replace("D1\tc", "D1\tg")
    put_obj(r12, "game/%s/2026-12-01/a.json.gz" % SHA_A, obj(pso=[key_line_d3d12(1), key_line_d3d12(2), odd]))
    put_obj(r12, "game/%s/2026-12-01/b.json.gz" % SHA_A, obj(pso=[key_line_d3d12(2), key_line(1)]))
    argv12 = ["--from-r2", "--r2-dir", r12, "--game", os.path.join(tmp, "game"), "--data-dir", data12, "--pso-seed", TOOL,
              "--state", os.path.join(tmp, "state12.txt"), "--apply"]
    code, text = run(argv12)
    assert code == 0 and "pipelines: 0 -> 3 (+3)" in text, text
    assert tree(data12) == ["exe_sha256.txt", "pso_list_d3d12.tsv", "pso_manifest.tsv"], tree(data12)
    assert open(os.path.join(data12, "pso_list_d3d12.tsv")).read().splitlines()[1:] == [key_line_d3d12(1), key_line_d3d12(2)]
    put_obj(r12, "game/%s/2026-12-02/c.json.gz" % SHA_A, obj(pso=[key_line_d3d12(1), key_line_d3d12(3)]))
    code, text = run(argv12)
    assert code == 0 and "pipelines: 3 -> 4 (+1)" in text, text
    assert open(os.path.join(data12, "pso_list_d3d12.tsv")).read().splitlines()[1:] == [key_line_d3d12(i) for i in (1, 2, 3)]

    # --r2-state upload/download round trip through the bucket (and the old --estado-r2 subir|bajar spelling).
    code, text = run(["--game", "game", "--r2-dir", r2, "--state", state, "--r2-state", "upload"])
    assert code == 0 and "state uploaded: 9 lines" in text, text
    assert open(os.path.join(r2, "_control", "import-state", "game.txt")).read() == st
    state2 = os.path.join(tmp, "state2.txt")
    code, text = run(["--juego", "game", "--r2-dir", r2, "--estado", state2, "--estado-r2", "bajar"])
    assert code == 0 and open(state2).read() == st, text

    # --delete-pending deletes what the state marks imported and not yet deleted, once.
    put_obj(r2, "game/%s/2026-12-02/pend.json.gz" % SHA_A, obj(pso=[key_line(5)]))
    state3 = os.path.join(tmp, "state3.txt")
    with open(state3, "w") as f:
        f.write("game/%s/2026-12-02/pend.json.gz importado\n" % SHA_A)
    code, text = run(["--game", "game", "--r2-dir", r2, "--state", state3, "--delete-pending"])
    assert code == 0 and "1 objects already merged" in text, text
    assert not os.path.exists(os.path.join(r2, "game", SHA_A, "2026-12-02", "pend.json.gz"))
    code, text = run(["--game", "game", "--r2-dir", r2, "--state", state3, "--borrar-pendientes"])
    assert code == 0 and "0 objects already merged" in text, text

    # Without an expected exe nothing is imported.
    os.remove(os.path.join(data, "exe_sha256.txt"))
    code, _ = run([zips, "--game", "x", "--data-dir", data, "--pso-seed", TOOL])
    assert code == 2

print("import_friend_data: ok")
