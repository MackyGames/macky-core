"""macky tokens: mide en las transcripciones locales de Claude Code cuánto cuesta cada chat y cuántas idas y vueltas
manuales hace (vigilar el juego, leer logs, compilar, probar, desensamblar, mensajes entre chats), antes y después de
una fecha de corte. Sirve para saber si las herramientas de tools/macky ahorran de verdad.

El costo de un chat casi no viene de lo que devuelven los comandos: cada respuesta relee todo el contexto. Por eso se
cuentan respuestas y contexto promedio, y las idas y vueltas se dan por cada 100 respuestas (los periodos tienen
largos distintos). Solo lee archivos locales (~/.claude/projects); no envía nada a ningún lado.
"""
import collections
import glob
import json
import os
import re
import subprocess
from datetime import datetime, timezone

from . import comun

AYUDA = "Costo de los chats (respuestas, contexto, idas y vueltas manuales) antes y después de un corte."

PROYECTOS = ("sims2-mac", "macky-core", "aomretold-mac")

# Categorías de idas y vueltas manuales: lo que tools/macky ya hace en una llamada.
CATEGORIAS = (
    ("vigilar", re.compile(r"\bpgrep\b|\bps\s+-|\bps\s+aux|\bsleep\s+\d|\bkill\s+-0\b")),
    ("leer_log", re.compile(r"\b(tail|head|grep|cat|sed\s+-n|less)\b[^|;&]*\.(log|txt)\b|\btail\s+-f\b")),
    ("compilar", re.compile(r"\bcmake\s+--build\b|\bninja\b|\bxcodebuild\b|(^|\s)make(\s|$)")),
    ("pruebas", re.compile(r"\bctest\b")),
    ("desensamblar", re.compile(r"\bobjdump\b|\botool\s+-t|\bllvm-objdump\b")),
)
MACKY = re.compile(r"tools/macky\s+([a-z]+)|(?:^|\s)macky\s+([a-z]+)")
MENSAJES = {"SendMessage", "CrossSessionMessage", "mcp__ccd_session_mgmt__send_message"}
COLUMNAS = [n for n, _ in CATEGORIAS] + ["mensajes"]


def configurar(p):
    p.add_argument("--proyecto", action="append", metavar="REPO",
                   help="repo del org (repetible; por defecto %s)" % ", ".join(PROYECTOS))
    p.add_argument("--corte", metavar="FECHA",
                   help="ISO 8601 (p. ej. 2026-12-09T16:24Z); por defecto, cuando entró el aviso tools/hooks/sugerir_macky.py")
    p.add_argument("--raiz", default="~/.claude/projects", help="carpeta de transcripciones (~/.claude/projects)")
    comun.agregar_flags_salida(p)


def fecha(s):
    s = s.strip().replace("Z", "+00:00")
    d = datetime.fromisoformat(s)
    return d if d.tzinfo else d.replace(tzinfo=timezone.utc)


def corte_por_defecto():
    r = subprocess.run(["git", "-C", comun.raiz_repo(), "log", "--diff-filter=A", "--format=%cI", "--",
                        "tools/hooks/sugerir_macky.py"], capture_output=True, text=True)
    lineas = r.stdout.split()
    return lineas[-1] if lineas else None


def carpetas(raiz, repo):
    """Transcripciones de un repo: ~/.claude/projects/-…-MackyGames-<repo> (sin worktrees, que son otros chats)."""
    return [d for d in glob.glob(os.path.join(raiz, "*-MackyGames-" + repo)) if os.path.isdir(d)]


def comando_bash(cmd):
    cmd = re.sub(r"^\s*cd\s+[^&;]+(&&|;)\s*", "", cmd or "")
    m = MACKY.search(cmd)
    if m:
        return ["macky:" + (m.group(1) or m.group(2))]
    return [n for n, rx in CATEGORIAS if rx.search(cmd)]


def nuevo_periodo():
    return {"respuestas": 0, "contexto": 0, "salida": 0, "herramientas": 0, "sesiones": set(),
            "cuentas": collections.Counter()}


def medir(raiz, repo, corte):
    per = {"antes": nuevo_periodo(), "despues": nuevo_periodo()}
    vistos = set()
    for d in carpetas(raiz, repo):
        for f in glob.glob(os.path.join(d, "*.jsonl")):
            uso = {}  # message.id -> (periodo, usage): un mensaje puede venir en varias líneas
            for linea in open(f, encoding="utf-8", errors="ignore"):
                try:
                    o = json.loads(linea)
                except ValueError:
                    continue
                if o.get("type") != "assistant":
                    continue
                ts = o.get("timestamp")
                if not ts:
                    continue
                p = per["antes" if (corte is None or fecha(ts) < corte) else "despues"]
                m = o.get("message") or {}
                mid = m.get("id") or o.get("uuid")
                if m.get("usage"):
                    uso[mid] = (p, m["usage"])
                p["sesiones"].add(o.get("sessionId") or f)
                for b in m.get("content") or []:
                    if not isinstance(b, dict) or b.get("type") != "tool_use" or b.get("id") in vistos:
                        continue
                    vistos.add(b.get("id"))
                    p["herramientas"] += 1
                    nombre = b.get("name", "")
                    if nombre in MENSAJES:
                        p["cuentas"]["mensajes"] += 1
                    elif nombre == "Bash":
                        for c in comando_bash((b.get("input") or {}).get("command")):
                            p["cuentas"][c] += 1
            for p, u in uso.values():
                p["respuestas"] += 1
                p["contexto"] += (u.get("input_tokens") or 0) + (u.get("cache_read_input_tokens") or 0) + \
                    (u.get("cache_creation_input_tokens") or 0)
                p["salida"] += u.get("output_tokens") or 0
    return per


def tasa(n, resp):
    return 100.0 * n / resp if resp else 0.0


def miles(n):
    return "%.0fk" % (n / 1e3) if n < 1e6 else "%.1fM" % (n / 1e6)


def ejecutar(args):
    raiz = comun.expandir(args.raiz)
    corte_txt = args.corte or corte_por_defecto()
    try:
        corte = fecha(corte_txt) if corte_txt else None
    except ValueError:
        print("fecha inválida: %s (usa ISO 8601, p. ej. 2026-12-09T16:24Z)" % corte_txt)
        return 64
    repos = args.proyecto or list(PROYECTOS)
    corto = ["tokens: corte %s%s; idas y vueltas por cada 100 respuestas" %
             (corte.astimezone(timezone.utc).strftime("%Y-%m-%d %H:%MZ") if corte else "ninguno",
              "" if args.corte else " (entró el aviso de tools/macky)"),
             "%-14s %-7s %5s %6s %9s %8s | %s" % ("chat", "periodo", "sesn", "resp", "ctx/resp", "entrada",
                                                  " ".join("%8s" % c[:8] for c in COLUMNAS))]
    datos = {"corte": corte.isoformat() if corte else None, "proyectos": {}}
    macky_usos = collections.Counter()
    for repo in repos:
        if not carpetas(raiz, repo):
            corto.append("%-14s sin transcripciones en %s" % (repo, raiz))
            continue
        per = medir(raiz, repo, corte)
        datos["proyectos"][repo] = {}
        for nombre in ("antes", "despues"):
            p = per[nombre]
            r = p["respuestas"]
            fila = {c: round(tasa(p["cuentas"][c], r), 2) for c in COLUMNAS}
            macky_n = sum(v for k, v in p["cuentas"].items() if k.startswith("macky:"))
            fila["macky"] = round(tasa(macky_n, r), 2)
            if nombre == "despues":
                macky_usos.update({k[6:]: v for k, v in p["cuentas"].items() if k.startswith("macky:")})
            datos["proyectos"][repo][nombre] = dict(respuestas=r, sesiones=len(p["sesiones"]), contexto_total=p["contexto"],
                                                   contexto_promedio=p["contexto"] // r if r else 0,
                                                   herramientas=p["herramientas"], por_100=fila,
                                                   cuentas=dict(p["cuentas"]))
            if not r:
                corto.append("%-14s %-7s %5d %6d  (sin respuestas)" % (repo if nombre == "antes" else "", nombre, 0, 0))
                continue
            corto.append("%-14s %-7s %5d %6d %9s %8s | %s" % (
                repo if nombre == "antes" else "", nombre, len(p["sesiones"]), r, miles(p["contexto"] / r),
                miles(p["contexto"]), " ".join("%8.1f" % fila[c] for c in COLUMNAS)))
            corto[-1] += "   macky %.1f" % fila["macky"]
    if macky_usos:
        corto.append("tools/macky después del corte: " + ", ".join("%s %d" % kv for kv in macky_usos.most_common()))
    corto.append("ctx/resp: tokens que relee cada respuesta; entrada: suma del periodo. Menos idas y vueltas por 100 "
                 "respuestas y más 'macky' = ahorro. Solo transcripciones principales (sin subagentes ni worktrees).")
    comun.emitir(args, corto, corto, datos)
    return 0
