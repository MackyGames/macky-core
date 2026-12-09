"""Lo común a los hooks de MackyGames para Claude Code y Antigravity: quién llama, transcripción, estado y salida.

Claude Code manda snake_case (`session_id`, `transcript_path`, `tool_input`) y acepta `additionalContext` en
PreToolUse/PostToolUse. Antigravity manda camelCase (`conversationId`, `transcriptPath`, `hookEventName`) y solo deja
inyectar contexto desde `PreInvocation` con `injectSteps` (su PreToolUse solo decide allow/deny y su salida se lee
estricta: una clave desconocida la invalida). Formato de Antigravity: documentación de hooks.json dentro de su
language_server (eventos PreToolUse, PostToolUse, PreInvocation, PostInvocation, Stop, SessionStart).
"""
import json
import os
import re
import tempfile

RAIZ = os.environ.get("MACKY_GAMES_ROOT", "/Users/eloboguerrero/GitHub/MackyGames")
COLA = 1 << 20  # bytes del final de la transcripción que se leen


class Llamada:
    def __init__(self, datos):
        self.datos = datos
        self.antigravity = "hookEventName" in datos or "conversationId" in datos
        if self.antigravity:
            self.evento = datos.get("hookEventName", "")
            self.sesion = datos.get("conversationId", "")
            self.transcripcion = datos.get("transcriptPath", "")
            self.cwd = datos.get("cwd") or next(iter(datos.get("workspacePaths") or []), "")
        else:
            self.evento = datos.get("hook_event_name", "")
            self.sesion = datos.get("session_id", "")
            self.transcripcion = datos.get("transcript_path", "")
            self.cwd = datos.get("cwd", "")
        self.sesion = re.sub(r"[^A-Za-z0-9_-]", "", str(self.sesion or "sin-sesion"))[:80] or "sin-sesion"

    def en_mackygames(self):
        return str(self.cwd or "").startswith(RAIZ)


def leer(fd):
    try:
        return Llamada(json.load(fd))
    except (ValueError, AttributeError):
        return None


def cola(ruta):
    try:
        with open(ruta, "rb") as f:
            f.seek(0, os.SEEK_END)
            f.seek(max(0, f.tell() - COLA))
            return f.read().decode("utf-8", "ignore").splitlines()
    except (OSError, TypeError):
        return []


def registros(ruta):
    """Registros JSON del final de la transcripción, del más reciente al más viejo."""
    for linea in reversed(cola(ruta)):
        try:
            o = json.loads(linea)
        except ValueError:
            continue
        if isinstance(o, dict):
            yield o


def contexto(ruta):
    """Tokens que releyó la última respuesta del modelo, en cualquiera de los dos formatos; 0 si no se sabe."""
    for o in registros(ruta):
        if o.get("type") == "assistant" and not o.get("isSidechain"):  # Claude Code
            u = (o.get("message") or {}).get("usage")
            if u:
                return (u.get("input_tokens") or 0) + (u.get("cache_read_input_tokens") or 0) + \
                    (u.get("cache_creation_input_tokens") or 0)
        elif o.get("type") in ("PLANNER_RESPONSE", "CHECKPOINT") and "input_tokens" in o:  # Antigravity
            return (o.get("input_tokens") or 0) + (o.get("cache_read_tokens") or 0)
    return 0


def _arg(v):
    """Antigravity guarda cada argumento como JSON en texto ("\\"ls\\""): se decodifica si se puede."""
    if isinstance(v, str) and v[:1] == '"':
        try:
            return json.loads(v)
        except ValueError:
            pass
    return v


def ultimos_comandos(ruta):
    """Comandos de terminal de la última respuesta del modelo en una transcripción de Antigravity."""
    for o in registros(ruta):
        if o.get("type") != "PLANNER_RESPONSE":
            continue
        return [str(_arg((t.get("args") or {}).get("CommandLine", ""))) for t in o.get("tool_calls") or []
                if t.get("name") == "run_command"]
    return []


def estado(sesion, sufijo=""):
    return os.path.join(tempfile.gettempdir(), "macky_hook", sesion + sufijo)


def leer_estado(ruta):
    try:
        with open(ruta) as f:
            return f.read()
    except OSError:
        return ""


def escribir_estado(ruta, texto, agregar=False):
    try:
        os.makedirs(os.path.dirname(ruta), exist_ok=True)
        with open(ruta, "a" if agregar else "w") as f:
            f.write(texto)
    except OSError:
        pass


def salida(llamada, para_modelo, para_usuario=None):
    """JSON de salida en el formato de quien llamó (o None si ese evento no admite inyectar contexto)."""
    if llamada.antigravity:
        if llamada.evento != "PreInvocation":
            return None
        paso = {"systemMessage": para_modelo}
        if para_usuario:
            paso["metadata"] = {"user_markdown": para_usuario}
        return {"injectSteps": [{"systemMessage": paso}]}
    o = {"hookSpecificOutput": {"hookEventName": llamada.evento or "PostToolUse", "additionalContext": para_modelo}}
    if para_usuario:
        o["systemMessage"] = para_usuario
    return o
