#!/usr/bin/env python3
"""Hook de Claude Code (PostToolUse) y de Antigravity (PreInvocation): avisa cuando el contexto pasa de ~200k tokens.

El costo de un chat es respuestas × contexto: cada respuesta relee todo (medido con `tools/macky tokens`). Pasado el
umbral conviene cerrar el hito actual con un resumen corto y seguir en una sesión nueva. Lee el uso de la última
respuesta en la transcripción (solo el último MiB) y avisa una vez por escalón: 200k, 300k, 400k... (estado en
$TMPDIR/macky_hook/<sesión>.ctx). Nunca bloquea. Solo actúa dentro de MackyGames. Registro: tools/README.md.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agentes  # noqa: E402

UMBRAL = int(os.environ.get("MACKY_CONTEXTO_UMBRAL", "200000"))
PASO = int(os.environ.get("MACKY_CONTEXTO_PASO", "100000"))


def main():
    ll = agentes.leer(sys.stdin)
    if not ll or not ll.en_mackygames():
        return vacio(ll)
    if not ll.evento and not ll.antigravity:
        ll.evento = "PostToolUse"
    if ll.antigravity and ll.evento != "PreInvocation":
        return vacio(ll)
    ctx = agentes.contexto(ll.transcripcion)
    if ctx < UMBRAL:
        return vacio(ll)
    nivel = UMBRAL + (ctx - UMBRAL) // PASO * PASO
    ruta = agentes.estado(ll.sesion, ".ctx")
    try:
        if int(agentes.leer_estado(ruta).strip() or 0) >= nivel:
            return vacio(ll)
    except ValueError:
        pass
    agentes.escribir_estado(ruta, str(nivel))
    k = ctx // 1000
    modelo = ("Ahorro de tokens: este chat ya relee ~%dk tokens en cada respuesta. No cortes a mitad de una tarea; al "
              "cerrar el hito actual (verificado y en main), propón al usuario seguir en una sesión nueva y deja un "
              "resumen corto: qué quedó hecho (hashes), qué falta y el siguiente paso." % k)
    usuario = "Contexto del chat: ~%dk tokens por respuesta. Al cerrar este hito conviene seguir en una sesión nueva." % k
    json.dump(agentes.salida(ll, modelo, usuario), sys.stdout, ensure_ascii=False)
    return 0


def vacio(ll):
    if ll and ll.antigravity:  # Antigravity lee la salida estricta: un objeto vacío es válido, nada no siempre
        sys.stdout.write("{}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
