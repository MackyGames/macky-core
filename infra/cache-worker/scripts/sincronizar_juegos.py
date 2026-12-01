#!/usr/bin/env -S python3 -I
"""Reescribe GAMES en wrangler.toml con el data/exe_sha256.txt de cada repo de juego.

    python3 -I scripts/sincronizar_juegos.py ../../../sims2-mac ../../../otro-juego [--check]

game_id = nombre de la carpeta del repo. --check no escribe: sale con 1 si wrangler.toml esta desactualizado.
"""
import json
import os
import re
import sys

SHA_RE = re.compile(r"^[0-9a-f]{64}$")


def shas_of(repo):
    out = []
    p = os.path.join(repo, "data", "exe_sha256.txt")
    with open(p, encoding="utf-8") as f:
        for line in f:
            tok = line.split("#", 1)[0].split()
            if tok and SHA_RE.match(tok[0].lower()) and tok[0].lower() not in out:
                out.append(tok[0].lower())
    return out


def main(argv):
    check = "--check" in argv
    repos = [a for a in argv if not a.startswith("--")]
    if not repos:
        print(__doc__)
        return 2
    games = {}
    for r in repos:
        r = os.path.abspath(r)
        games[os.path.basename(r)] = shas_of(r)
    toml = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "wrangler.toml")
    text = open(toml, encoding="utf-8").read()
    line = "GAMES = '%s'" % json.dumps(games, sort_keys=True, separators=(",", ":"))
    new, n = re.subn(r"(# BEGIN GAMES\n).*?(\n# END GAMES)", lambda m: m.group(1) + line + m.group(2), text, flags=re.S)
    if n != 1:
        print("wrangler.toml sin marcas BEGIN/END GAMES", file=sys.stderr)
        return 2
    if check:
        return 0 if new == text else 1
    open(toml, "w", encoding="utf-8").write(new)
    print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
