#!/usr/bin/env python3
"""Gathers the `KB-PENDIENTE:` blocks that the agents in `macky-core/agents/` return into a list to curate.

The marker is a protocol shared with the agents' SKILL.md files, so it stays `KB-PENDIENTE:`; `KB-PENDING:` is also
accepted. Claude Code: `SubagentStop` event (and `Stop`), reads `last_assistant_message` or, if it is missing, the last
answer in `agent_transcript_path` / `transcript_path`. Antigravity: `Stop` or `PostInvocation` event, reads the last
`PLANNER_RESPONSE` of the transcript (there the agents run as skills inside the main agent).

Writes to `~/Library/Application Support/MackyGames/kb-pendientes.md` (local state, outside git, so no session leaves
uncommitted changes on `main`). The `curador-kb` agent reads it and deletes what it curates. Never blocks: in Claude
Code it prints nothing; in Antigravity it prints `{}`. The same block is never noted twice.
"""
import datetime
import hashlib
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agents  # noqa: E402

DEST = os.path.expanduser(
    os.environ.get("MACKY_KB_PENDIENTES", "~/Library/Application Support/MackyGames/kb-pendientes.md"))
BLOCK = re.compile(r"KB-PEND(?:IENTE|ING):[ \t]*(?:\n(?:[ \t]*[-*][^\n]*\n?)+|[^\n]*)")


def text_of(record):
    """Text of a model answer, in Claude Code's or Antigravity's format."""
    if record.get("type") == "assistant":
        content = (record.get("message") or {}).get("content")
        if isinstance(content, str):
            return content
        return "\n".join(c.get("text", "") for c in content or [] if isinstance(c, dict) and c.get("type") == "text")
    if record.get("type") == "PLANNER_RESPONSE":
        c = record.get("content")
        return c if isinstance(c, str) else ""
    return ""


def last_answer(path):
    for o in agents.records(path):
        t = text_of(o)
        if t.strip():
            return t
    return ""


def pending(text):
    """Finding lines of each KB-PENDIENTE block (empty if it says `ninguno`/`none`)."""
    lines = []
    for m in BLOCK.finditer(text.replace("```", "\n")):
        for l in m.group(0).splitlines()[1:]:
            l = l.strip()
            if l[:1] in "-*" and len(l) > 3:
                lines.append("- " + l[1:].strip())
    return lines


def note(lines, heading):
    signature = hashlib.sha256("\n".join(lines).encode()).hexdigest()[:16]
    previous = agents.read_state(DEST)
    if signature in previous:
        return
    if not previous:
        previous = "# Pending items to curate into the KB\n\n> Written by `macky-core/tools/hooks/kb_pending.py`. " \
                   "The `curador-kb` agent curates and deletes them.\n"
    try:
        os.makedirs(os.path.dirname(DEST), exist_ok=True)
        with open(DEST, "w") as f:
            f.write(previous.rstrip("\n") + "\n\n## " + heading + " <!-- " + signature + " -->\n" + "\n".join(lines) + "\n")
    except OSError:
        pass


def main():
    call = agents.read(sys.stdin)
    if call is None:
        return
    try:
        if not call.in_mackygames():
            return
        d = call.data
        text = d.get("last_assistant_message") or ""
        if not text:
            text = last_answer(d.get("agent_transcript_path") or call.transcript)
        lines = pending(text or "")
        if lines:
            date = datetime.datetime.now().strftime("%Y-%m-%d %H:%M")
            who = "antigravity" if call.antigravity else "claude"
            agent = d.get("agent_type") or "main"
            folder = os.path.relpath(call.cwd, agents.ROOT) if call.cwd else "?"
            note(lines, f"{date} · {who} · {agent} · {folder}")
    finally:
        if call.antigravity:
            print("{}")


if __name__ == "__main__":
    main()
