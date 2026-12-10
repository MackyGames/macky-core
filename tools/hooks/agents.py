"""What the MackyGames hooks for Claude Code and Antigravity share: who calls, transcript, state and output.

Claude Code sends snake_case (`session_id`, `transcript_path`, `tool_input`) and accepts `additionalContext` in
PreToolUse/PostToolUse. Antigravity sends camelCase (`conversationId`, `transcriptPath`, `hookEventName`) and only lets
a hook inject context from `PreInvocation` with `injectSteps` (its PreToolUse only decides allow/deny and its output is
read strictly: an unknown key invalidates it). Antigravity format: the hooks.json documentation inside its
language_server (events PreToolUse, PostToolUse, PreInvocation, PostInvocation, Stop, SessionStart).
"""
import json
import os
import re
import tempfile

ROOT = os.environ.get("MACKY_GAMES_ROOT", "/Users/eloboguerrero/GitHub/MackyGames")
TAIL_BYTES = 1 << 20  # bytes read from the end of the transcript


class Call:
    def __init__(self, data):
        self.data = data
        self.antigravity = "hookEventName" in data or "conversationId" in data
        if self.antigravity:
            self.event = data.get("hookEventName", "")
            self.session = data.get("conversationId", "")
            self.transcript = data.get("transcriptPath", "")
            self.cwd = data.get("cwd") or next(iter(data.get("workspacePaths") or []), "")
        else:
            self.event = data.get("hook_event_name", "")
            self.session = data.get("session_id", "")
            self.transcript = data.get("transcript_path", "")
            self.cwd = data.get("cwd", "")
        self.session = re.sub(r"[^A-Za-z0-9_-]", "", str(self.session or "no-session"))[:80] or "no-session"

    def in_mackygames(self):
        return str(self.cwd or "").startswith(ROOT)


def read(fd):
    try:
        return Call(json.load(fd))
    except (ValueError, AttributeError):
        return None


def tail(path):
    try:
        with open(path, "rb") as f:
            f.seek(0, os.SEEK_END)
            f.seek(max(0, f.tell() - TAIL_BYTES))
            return f.read().decode("utf-8", "ignore").splitlines()
    except (OSError, TypeError):
        return []


def records(path):
    """JSON records from the end of the transcript, newest first."""
    for line in reversed(tail(path)):
        try:
            o = json.loads(line)
        except ValueError:
            continue
        if isinstance(o, dict):
            yield o


def context(path):
    """Tokens the model's last answer re-read, in either format; 0 if unknown."""
    for o in records(path):
        if o.get("type") == "assistant" and not o.get("isSidechain"):  # Claude Code
            u = (o.get("message") or {}).get("usage")
            if u:
                return (u.get("input_tokens") or 0) + (u.get("cache_read_input_tokens") or 0) + \
                    (u.get("cache_creation_input_tokens") or 0)
        elif o.get("type") in ("PLANNER_RESPONSE", "CHECKPOINT") and "input_tokens" in o:  # Antigravity
            return (o.get("input_tokens") or 0) + (o.get("cache_read_tokens") or 0)
    return 0


def _arg(v):
    """Antigravity stores each argument as JSON text ("\\"ls\\""): decode it when possible."""
    if isinstance(v, str) and v[:1] == '"':
        try:
            return json.loads(v)
        except ValueError:
            pass
    return v


def last_commands(path):
    """Terminal commands of the model's last answer in an Antigravity transcript."""
    for o in records(path):
        if o.get("type") != "PLANNER_RESPONSE":
            continue
        return [str(_arg((t.get("args") or {}).get("CommandLine", ""))) for t in o.get("tool_calls") or []
                if t.get("name") == "run_command"]
    return []


def state_path(session, suffix=""):
    return os.path.join(tempfile.gettempdir(), "macky_hook", session + suffix)


def read_state(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return ""


def write_state(path, text, append=False):
    try:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "a" if append else "w") as f:
            f.write(text)
    except OSError:
        pass


def output(call, for_model, for_user=None):
    """Output JSON in the caller's format (or None if that event cannot inject context)."""
    if call.antigravity:
        if call.event != "PreInvocation":
            return None
        step = {"systemMessage": for_model}
        if for_user:
            step["metadata"] = {"user_markdown": for_user}
        return {"injectSteps": [{"systemMessage": step}]}
    o = {"hookSpecificOutput": {"hookEventName": call.event or "PostToolUse", "additionalContext": for_model}}
    if for_user:
        o["systemMessage"] = for_user
    return o
