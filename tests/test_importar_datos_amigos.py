"""Validacion y union de tools/importar_datos_amigos (sin tocar ningun repo real).

    python3 -I tests/test_importar_datos_amigos.py <ruta de macky_pso_seed>
"""
import contextlib
import importlib.machinery
import importlib.util
import io
import os
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = sys.argv[1]
loader = importlib.machinery.SourceFileLoader("importar", os.path.join(HERE, "..", "tools", "importar_datos_amigos"))
spec = importlib.util.spec_from_loader("importar", loader)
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
    """Linea P2 valida (mismo formato que macky::FormatPipelineKey)."""
    h = lambda v: "%x" % v
    f = ["P2", h(0x1000 + seed), h(0x2000 + seed), h(0), h(1), h(0), h(0), h(1),
         ",".join([h(16)] + ["0"] * 15), h(0), h(0), h(0), h(0xF),
         ",".join([h(80), "0", "0", "0"]), h(0), h(1), h(0), h(0), h(0), ",".join(["0"] * 16)]
    s = "\t".join(f)
    return s + "\t" + h(fnv1a(s))


def make_zip(path, sha=SHA_A, pso=None, bits=None, edges=None, extra=None, fmt="macky-diag-1"):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("info.txt", "format=%s\napp=Test\nexe_sha256=%s\nmac_model=Mac14,2\ngpu=Apple M2\nmacos=26.0\n" % (fmt, sha))
        if pso is not None:
            z.writestr("pso_user.tsv", "".join(l + "\n" for l in pso))
        if bits is not None:
            z.writestr("coverage/exec.bin", bytes(bits))
            z.writestr("coverage/edges.txt", edges or "")
        z.writestr("log.txt", "log con /Users/x\n")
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
        f.write("# exe esperado\n%s  Sims2EP9.exe\n" % SHA_A)

    # Amigo 1: 3 pipelines + una linea corrupta, cobertura de 4 bytes.
    make_zip(os.path.join(zips, "amigo1.zip"), pso=[key_line(1), key_line(2), key_line(3), "P2\tbasura"],
             bits=[0x0F, 0x00, 0x01, 0x80], edges="call 401000 402000\nret 402010 401005\n")
    # Amigo 2: repite 1 y 2, aporta 4; cobertura que solapa.
    make_zip(os.path.join(zips, "amigo2.zip"), pso=[key_line(2), key_line(1), key_line(4)],
             bits=[0x0F, 0xF0, 0x00, 0x80], edges="call 401000 402000\nicall 403000 404000\n")
    # Rechazos: otro exe, archivo inesperado (un dylib), no es zip, formato viejo, arista rota,
    # cobertura de otro tamano.
    make_zip(os.path.join(zips, "x_otro_exe.zip"), sha=SHA_B, pso=[key_line(9)])
    make_zip(os.path.join(zips, "x_dylib.zip"), pso=[key_line(9)], extra={"sims2_native.dylib": b"\xcf\xfa"})
    with open(os.path.join(zips, "x_basura.zip"), "wb") as f:
        f.write(b"no soy un zip")
    make_zip(os.path.join(zips, "x_formato.zip"), pso=[key_line(9)], fmt="otro-1")
    make_zip(os.path.join(zips, "x_arista.zip"), pso=[key_line(9)], bits=[1, 2, 3, 4], edges="call zz 1\n")
    make_zip(os.path.join(zips, "x_tamano.zip"), pso=[key_line(9)], bits=[1, 2, 3], edges="")

    # Vista previa: informa pero no escribe.
    code, text = run([zips, "--juego", "x", "--data-dir", data, "--pso-seed", TOOL])
    assert code == 1, text  # hubo rechazos
    assert tree(data) == ["exe_sha256.txt"], tree(data)
    assert "Vista previa" in text and "pipelines: 0 -> 4 (+4)" in text, text
    for n in ("x_otro_exe", "x_dylib", "x_basura", "x_formato", "x_arista"):
        assert any(l.startswith(n) and "RECHAZADO" in l for l in text.splitlines()), (n, text)
    assert "no es el que espera" in text and "no esperamos" in text
    # amigo1 aporta 3 pso (la corrupta no cuenta) y 4 + 1 + 1 = 6 instrucciones; amigo2 1 pso y 4 mas, 1 arista.
    l1 = next(l for l in text.splitlines() if l.startswith("amigo1"))
    l2 = next(l for l in text.splitlines() if l.startswith("amigo2"))
    assert l1.split()[2:] == ["3", "6", "2", "1"], l1
    assert l2.split()[2:] == ["1", "4", "1", "0"], l2

    # Aplicar: manifiesto unido sin duplicados, cobertura OR + aristas unidas, jamas el log.
    code, text = run([os.path.join(zips, "amigo1.zip"), os.path.join(zips, "amigo2.zip"), "--juego", "x",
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

    # Segunda vez: no hay nada nuevo y nada cambia.
    before = {f: open(os.path.join(data, f), "rb").read() for f in tree(data)}
    code, text = run([zips, "--juego", "x", "--data-dir", data, "--pso-seed", TOOL, "--apply"])
    assert "pipelines: 4 -> 4 (+0)" in text, text
    assert {f: open(os.path.join(data, f), "rb").read() for f in tree(data)} == before

    # Cobertura de otro tamano que la del repo se rechaza aun si el exe coincide.
    code, text = run([os.path.join(zips, "x_tamano.zip"), "--juego", "x", "--data-dir", data, "--pso-seed", TOOL, "--apply"])
    assert code == 1 and "tiene 4" in text, text

    # Sin exe esperado no se importa nada.
    os.remove(os.path.join(data, "exe_sha256.txt"))
    code, _ = run([zips, "--juego", "x", "--data-dir", data, "--pso-seed", TOOL])
    assert code == 2

print("importar_datos_amigos: ok")
