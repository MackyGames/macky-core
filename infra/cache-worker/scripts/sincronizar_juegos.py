#!/usr/bin/env -S python3 -I
"""Reescribe GAMES en wrangler.toml con el data/exe_sha256.txt de cada repo de juego.

    python3 -I scripts/sincronizar_juegos.py ../../../sims2-mac ../../../otro-juego [--check]

game_id = nombre de la carpeta del repo. --check no escribe: sale con 1 si wrangler.toml esta desactualizado.
--list prints one line per game (`<game> <sha> <edition> <exe>`) and writes nothing; the cache-import
workflow uses `--matrix` (JSON list of game ids in GAMES) to build its matrix.

Each line of data/exe_sha256.txt: `<sha256> [<edition> [<exe name>]]  # comment`; the old one-column
lines still parse. GAMES only carries the hashes: the Worker needs nothing else.
"""
import json
import os
import re
import sys

SHA_RE = re.compile(r"^[0-9a-f]{64}$")


def exes_of(repo):
    """[(sha, edition, exe)] in file order, without repeated hashes."""
    out, seen = [], set()
    p = os.path.join(repo, "data", "exe_sha256.txt")
    with open(p, encoding="utf-8") as f:
        for line in f:
            tok = line.split("#", 1)[0].split()
            if not tok or not SHA_RE.match(tok[0].lower()) or tok[0].lower() in seen:
                continue
            seen.add(tok[0].lower())
            out.append((tok[0].lower(), tok[1] if len(tok) > 1 else "", tok[2] if len(tok) > 2 else ""))
    return out


def shas_of(repo):
    return [e[0] for e in exes_of(repo)]


def games_in_toml(text):
    m = re.search(r"# BEGIN GAMES\nGAMES = '(.*?)'\n# END GAMES", text, flags=re.S)
    return json.loads(m.group(1)) if m else {}


def main(argv):
    toml = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "wrangler.toml")
    if "--matrix" in argv:
        print(json.dumps(sorted(games_in_toml(open(toml, encoding="utf-8").read()))))
        return 0
    check = "--check" in argv
    repos = [a for a in argv if not a.startswith("--")]
    if "--list" in argv:
        for r in repos:
            for sha, ed, exe in exes_of(os.path.abspath(r)):
                print(os.path.basename(os.path.abspath(r)), sha, ed or "-", exe or "-")
        return 0
    if not repos:
        print(__doc__)
        return 2
    games = {}
    for r in repos:
        r = os.path.abspath(r)
        games[os.path.basename(r)] = shas_of(r)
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
