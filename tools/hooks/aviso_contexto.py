#!/usr/bin/env python3
"""Hook PostToolUse de Claude Code: avisa cuando el contexto del chat pasa de ~200k tokens.

El costo de un chat es respuestas × contexto: cada respuesta relee todo (medido con `tools/macky tokens`). Pasado el
umbral conviene cerrar el hito actual con un resumen corto y seguir en una sesión nueva. Este hook lee el uso de la
última respuesta en la transcripción (solo el final del archivo, es barato) y avisa una vez por umbral: 200k, 300k,
400k... (estado en $TMPDIR/macky_hook/<sesión>.ctx). Nunca bloquea. Solo actúa dentro de MackyGames.
Se registra en ~/.claude/settings.json; ver tools/README.md.
"""
import json
import os
import re
import sys
import tempfile

RAIZ = os.environ.get("MACKY_GAMES_ROOT", "/Users/eloboguerrero/GitHub/MackyGames")
UMBRAL = int(os.environ.get("MACKY_CONTEXTO_UMBRAL", "200000"))
PASO = int(os.environ.get("MACKY_CONTEXTO_PASO", "100000"))
COLA = 1 << 20  # bytes del final de la transcripción que se leen


def contexto_actual(ruta):
    """Tokens que releyó la última respuesta del modelo (entrada + caché leída + caché creada), o 0."""
    try:
        with open(ruta, "rb") as f:
            f.seek(0, os.SEEK_END)
            tam = f.tell()
            f.seek(max(0, tam - COLA))
            lineas = f.read().decode("utf-8", "ignore").splitlines()
    except OSError:
        return 0
    for linea in reversed(lineas):
        if '"usage"' not in linea:
            continue
        try:
            o = json.loads(linea)
        except ValueError:
            continue
        if o.get("type") != "assistant" or o.get("isSidechain"):
            continue
        u = (o.get("message") or {}).get("usage") or {}
        return (u.get("input_tokens") or 0) + (u.get("cache_read_input_tokens") or 0) + \
            (u.get("cache_creation_input_tokens") or 0)
    return 0


def main():
    try:
        datos = json.load(sys.stdin)
    except ValueError:
        return 0
    if not str(datos.get("cwd") or "").startswith(RAIZ):
        return 0
    ctx = contexto_actual(str(datos.get("transcript_path") or ""))
    if ctx < UMBRAL:
        return 0
    nivel = UMBRAL + (ctx - UMBRAL) // PASO * PASO
    sesion = re.sub(r"[^A-Za-z0-9_-]", "", str(datos.get("session_id", "sin-sesion")))[:80] or "sin-sesion"
    estado = os.path.join(tempfile.gettempdir(), "macky_hook", sesion + ".ctx")
    try:
        with open(estado) as f:
            if int(f.read().strip() or 0) >= nivel:
                return 0
    except (OSError, ValueError):
        pass
    try:
        os.makedirs(os.path.dirname(estado), exist_ok=True)
        with open(estado, "w") as f:
            f.write(str(nivel))
    except OSError:
        pass
    k = ctx // 1000
    modelo = ("Ahorro de tokens: este chat ya relee ~%dk tokens en cada respuesta. No cortes a mitad de una tarea; al "
              "cerrar el hito actual (verificado y en main), propón al usuario seguir en una sesión nueva y deja un "
              "resumen corto: qué quedó hecho (hashes), qué falta y el siguiente paso." % k)
    usuario = "Contexto del chat: ~%dk tokens por respuesta. Al cerrar este hito conviene seguir en una sesión nueva." % k
    json.dump({"systemMessage": usuario,
               "hookSpecificOutput": {"hookEventName": "PostToolUse", "additionalContext": modelo}},
              sys.stdout, ensure_ascii=False)
    return 0


if __name__ == "__main__":
    sys.exit(main())
