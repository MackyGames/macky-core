#!/usr/bin/env python3
"""Claude Code hook (PostToolUse) and Antigravity hook (PreInvocation): warns when the context passes ~200k tokens.

The cost of a chat is answers × context: every answer re-reads everything (measured with `tools/macky tokens`). Past
the threshold it pays to close the current milestone with a short summary and go on in a new session. It reads the
usage of the last answer in the transcript (only the last MiB) and warns once per step: 200k, 300k, 400k... (state in
$TMPDIR/macky_hook/<session>.ctx). Never blocks. Acts only inside MackyGames. Registered in tools/README.md.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agents  # noqa: E402

THRESHOLD = int(os.environ.get("MACKY_CONTEXTO_UMBRAL", "200000"))
STEP = int(os.environ.get("MACKY_CONTEXTO_PASO", "100000"))


def main():
    call = agents.read(sys.stdin)
    if not call or not call.in_mackygames():
        return empty(call)
    if not call.event and not call.antigravity:
        call.event = "PostToolUse"
    if call.antigravity and call.event != "PreInvocation":
        return empty(call)
    ctx = agents.context(call.transcript)
    if ctx < THRESHOLD:
        return empty(call)
    level = THRESHOLD + (ctx - THRESHOLD) // STEP * STEP
    path = agents.state_path(call.session, ".ctx")
    try:
        if int(agents.read_state(path).strip() or 0) >= level:
            return empty(call)
    except ValueError:
        pass
    agents.write_state(path, str(level))
    k = ctx // 1000
    for_model = ("Token saving: this chat already re-reads ~%dk tokens on every answer. Do not stop in the middle of a "
                 "task; when the current milestone is closed (verified and merged), offer the user to go on in a new "
                 "session and leave a short summary: what got done (hashes), what is missing and the next step." % k)
    for_user = "Chat context: ~%dk tokens per answer. Once this milestone is closed, better go on in a new session." % k
    json.dump(agents.output(call, for_model, for_user), sys.stdout, ensure_ascii=False)
    return 0


def empty(call):
    if call and call.antigravity:  # Antigravity reads the output strictly: an empty object is valid, nothing is not always
        sys.stdout.write("{}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
