#!/usr/bin/env python3
"""Hook PreToolUse (Bash) de Claude Code: sugiere el comando de tools/macky que hace lo mismo con menos idas y vueltas.

Nunca bloquea ni cambia permisos: solo agrega una línea de contexto para el modelo. Actúa solo dentro de MackyGames
y sugiere cada cosa una vez por sesión (estado en $TMPDIR/macky_hook/<sesión>), para no gastar tokens repitiéndose.
Se registra en ~/.claude/settings.json; ver tools/README.md.
"""
import json
import os
import re
import sys
import tempfile

RAIZ = os.environ.get("MACKY_GAMES_ROOT", "/Users/eloboguerrero/GitHub/MackyGames")
MACKY = os.path.join(RAIZ, "macky-core", "tools", "macky")

# Inicio de un comando: principio de línea o después de ; & | ( (también && y ||), con VAR=valor, time, nice o
# timeout delante. Así `grep -n ctest CMakeLists.txt` no cuenta como correr ctest.
CMD = r"(?:^|[;&|(]|\bthen\b|\bdo\b)\s*(?:\w+=\S*\s+)*(?:(?:time|nice(?:\s+-n\s*-?\d+)?|timeout\s+\S+)\s+)*"

REGLAS = [
    ("probar", re.compile(CMD + r"ctest\b", re.M),
     "`{m} probar` compila y corre ctest en los tres modos (normal, MTL_DEBUG_LAYER, MACKY_GPU_LEGACY) en una llamada "
     "y solo muestra fallos; `-R REGEX` para una prueba, `--modo normal` para un modo."),
    ("correr", re.compile(CMD + r"(?:pgrep|pkill|ps\s+(?:aux|-[a-zA-Z]*[ae]))\b|Contents/MacOS/\S+[^|;\n]*&\s*(?:$|;|\n)", re.M),
     "`{m} correr <.app> --hasta REGEX --max SEG` lanza el juego y espera en UNA llamada al patrón del log, a una caída "
     "(resume el .ips), a un cuelgue (--quieto SEG) o al tope; cierra y devuelve el log resumido. Evita vigilar con pgrep/sleep/tail."),
    ("log", re.compile(CMD + r"(?:tail|grep|rg|cat|less)\b[^|;&\n]*\.log\b", re.M),
     "`{m} log <archivo>` agrupa el log, prioriza errores y lo cruza con docs/sintomas.md en ~30 líneas."),
    ("funcion", re.compile(CMD + r"(?:objdump\b[^|;&\n]*\s-[a-zA-Z]*d|otool\s+-[a-zA-Z]*t)", re.M),
     "`{m} funcion 0x… --re <juego>/re` muestra la función, quién la llama, a quién llama, textos e imports."),
]


def sugerencias(comando, cwd, ya):
    if "tools/macky" in comando or not (cwd or "").startswith(RAIZ):
        return []
    return [(clave, texto.format(m=MACKY)) for clave, rx, texto in REGLAS if clave not in ya and rx.search(comando)]


def main():
    try:
        datos = json.load(sys.stdin)
    except ValueError:
        return 0
    if datos.get("tool_name") != "Bash":
        return 0
    comando = (datos.get("tool_input") or {}).get("command", "")
    sesion = re.sub(r"[^A-Za-z0-9_-]", "", str(datos.get("session_id", "sin-sesion")))[:80] or "sin-sesion"
    estado = os.path.join(tempfile.gettempdir(), "macky_hook", sesion)
    try:
        with open(estado) as f:
            ya = set(f.read().split())
    except OSError:
        ya = set()
    nuevas = sugerencias(comando, datos.get("cwd", ""), ya)
    if not nuevas:
        return 0
    try:
        os.makedirs(os.path.dirname(estado), exist_ok=True)
        with open(estado, "a") as f:
            f.write("".join(c + "\n" for c, _ in nuevas))
    except OSError:
        pass
    texto = "Ahorro de tokens (AGENTS.md del org): " + " ".join(t for _, t in nuevas) + " Este aviso sale una vez por sesión."
    json.dump({"hookSpecificOutput": {"hookEventName": "PreToolUse", "additionalContext": texto}}, sys.stdout, ensure_ascii=False)
    return 0


if __name__ == "__main__":
    sys.exit(main())
