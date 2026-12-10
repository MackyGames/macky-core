#!/usr/bin/env python3
"""Junta los bloques `KB-PENDIENTE:` que devuelven los agentes de `macky-core/agents/` en una lista para curar.

Claude Code: evento `SubagentStop` (y `Stop`), lee `last_assistant_message` o, si no viene, la última respuesta de
`agent_transcript_path` / `transcript_path`. Antigravity: evento `Stop` o `PostInvocation`, lee el último
`PLANNER_RESPONSE` de la transcripción (allá los agentes corren como skills dentro del agente principal).

Escribe en `~/Library/Application Support/MackyGames/kb-pendientes.md` (estado local, fuera de git, para que ninguna
sesión deje cambios sin commit en `main`). El agente `curador-kb` lo lee y borra lo que cura. Nunca bloquea: en Claude
Code no imprime nada; en Antigravity imprime `{}`. Un mismo bloque no se anota dos veces.
"""
import datetime
import hashlib
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agentes  # noqa: E402

DESTINO = os.path.expanduser(
    os.environ.get("MACKY_KB_PENDIENTES", "~/Library/Application Support/MackyGames/kb-pendientes.md"))
BLOQUE = re.compile(r"KB-PENDIENTE:[ \t]*(?:\n(?:[ \t]*[-*][^\n]*\n?)+|[^\n]*)")


def texto_de(registro):
    """Texto de una respuesta del modelo, en el formato de Claude Code o de Antigravity."""
    if registro.get("type") == "assistant":
        contenido = (registro.get("message") or {}).get("content")
        if isinstance(contenido, str):
            return contenido
        return "\n".join(c.get("text", "") for c in contenido or [] if isinstance(c, dict) and c.get("type") == "text")
    if registro.get("type") == "PLANNER_RESPONSE":
        c = registro.get("content")
        return c if isinstance(c, str) else ""
    return ""


def ultima_respuesta(ruta):
    for o in agentes.registros(ruta):
        t = texto_de(o)
        if t.strip():
            return t
    return ""


def pendientes(texto):
    """Líneas de hallazgo de cada bloque KB-PENDIENTE (vacío si dice `ninguno`)."""
    lineas = []
    for m in BLOQUE.finditer(texto.replace("```", "\n")):
        for l in m.group(0).splitlines()[1:]:
            l = l.strip()
            if l[:1] in "-*" and len(l) > 3:
                lineas.append("- " + l[1:].strip())
    return lineas


def anotar(lineas, encabezado):
    firma = hashlib.sha256("\n".join(lineas).encode()).hexdigest()[:16]
    previo = agentes.leer_estado(DESTINO)
    if firma in previo:
        return
    if not previo:
        previo = "# Pendientes de curar en la KB\n\n> Los escribe `macky-core/tools/hooks/kb_pendientes.py`. " \
                 "Los cura y borra el agente `curador-kb`.\n"
    try:
        os.makedirs(os.path.dirname(DESTINO), exist_ok=True)
        with open(DESTINO, "w") as f:
            f.write(previo.rstrip("\n") + "\n\n## " + encabezado + " <!-- " + firma + " -->\n" + "\n".join(lineas) + "\n")
    except OSError:
        pass


def main():
    llamada = agentes.leer(sys.stdin)
    if llamada is None:
        return
    try:
        if not llamada.en_mackygames():
            return
        d = llamada.datos
        texto = d.get("last_assistant_message") or ""
        if not texto:
            texto = ultima_respuesta(d.get("agent_transcript_path") or llamada.transcripcion)
        lineas = pendientes(texto or "")
        if lineas:
            fecha = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
            quien = "antigravity" if llamada.antigravity else "claude"
            agente = d.get("agent_type") or "principal"
            carpeta = os.path.relpath(llamada.cwd, agentes.RAIZ) if llamada.cwd else "?"
            anotar(lineas, f"{fecha} · {quien} · {agente} · {carpeta}")
    finally:
        if llamada.antigravity:
            print("{}")


if __name__ == "__main__":
    main()
