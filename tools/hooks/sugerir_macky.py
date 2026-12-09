#!/usr/bin/env python3
"""Hook que sugiere el comando de tools/macky que hace lo mismo con menos idas y vueltas.

Claude Code: PreToolUse (Bash), mira el comando que va a correr. Antigravity: PreInvocation, mira los run_command de
la última respuesta en la transcripción (su PreToolUse no deja agregar contexto). Nunca bloquea ni cambia permisos:
solo agrega una línea de contexto para el modelo. Actúa solo dentro de MackyGames y sugiere cada cosa una vez por
sesión (estado en $TMPDIR/macky_hook/<sesión>), para no gastar tokens repitiéndose. Registro: tools/README.md.
"""
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agentes  # noqa: E402

RAIZ = agentes.RAIZ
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
    ll = agentes.leer(sys.stdin)
    if not ll:
        return 0
    if ll.antigravity:
        if ll.evento != "PreInvocation":
            sys.stdout.write("{}")
            return 0
        comando = "\n".join(agentes.ultimos_comandos(ll.transcripcion))
    else:
        if ll.datos.get("tool_name") != "Bash":
            return 0
        ll.evento = ll.evento or "PreToolUse"
        comando = (ll.datos.get("tool_input") or {}).get("command", "")
    ruta = agentes.estado(ll.sesion)
    ya = set(agentes.leer_estado(ruta).split())
    nuevas = sugerencias(comando, ll.cwd, ya)
    if not nuevas:
        if ll.antigravity:
            sys.stdout.write("{}")
        return 0
    agentes.escribir_estado(ruta, "".join(c + "\n" for c, _ in nuevas), agregar=True)
    texto = "Ahorro de tokens (AGENTS.md del org): " + " ".join(t for _, t in nuevas) + " Este aviso sale una vez por sesión."
    json.dump(agentes.salida(ll, texto), sys.stdout, ensure_ascii=False)
    return 0


if __name__ == "__main__":
    sys.exit(main())
