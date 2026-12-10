#!/usr/bin/env python3
"""Hook that suggests the tools/macky command that does the same with fewer round trips.

Claude Code: PreToolUse (Bash), looks at the command about to run. Antigravity: PreInvocation, looks at the
run_command calls of the last answer in the transcript (its PreToolUse cannot add context). Never blocks or changes
permissions: it only adds one line of context for the model. Acts only inside MackyGames and suggests each thing once
per session (state in $TMPDIR/macky_hook/<session>), so it does not spend tokens repeating itself. Registered in
tools/README.md.
"""
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agents  # noqa: E402

ROOT = agents.ROOT
MACKY = os.path.join(ROOT, "macky-core", "tools", "macky")

# Start of a command: start of line or after ; & | ( (also && and ||), with VAR=value, time, nice or timeout in
# front. That way `grep -n ctest CMakeLists.txt` does not count as running ctest.
CMD = r"(?:^|[;&|(]|\bthen\b|\bdo\b)\s*(?:\w+=\S*\s+)*(?:(?:time|nice(?:\s+-n\s*-?\d+)?|timeout\s+\S+)\s+)*"

RULES = [
    ("test", re.compile(CMD + r"ctest\b", re.M),
     "`{m} test` builds and runs ctest in the three modes (normal, MTL_DEBUG_LAYER, MACKY_GPU_LEGACY) in one call "
     "and only shows failures; `-R REGEX` for one test, `--mode normal` for one mode."),
    ("run", re.compile(CMD + r"(?:pgrep|pkill|ps\s+(?:aux|-[a-zA-Z]*[ae]))\b|Contents/MacOS/\S+[^|;\n]*&\s*(?:$|;|\n)", re.M),
     "`{m} run <.app> --until REGEX --max SEC` launches the game and waits in ONE call for the log pattern, a crash "
     "(summarizes the .ips), a hang (--idle SEC) or the time limit; it closes the game and returns the summarized log. "
     "Avoid watching with pgrep/sleep/tail."),
    ("log", re.compile(CMD + r"(?:tail|grep|rg|cat|less)\b[^|;&\n]*\.log\b", re.M),
     "`{m} log <file>` groups the log, puts errors first and cross-checks it with docs/sintomas.md in ~30 lines."),
    ("function", re.compile(CMD + r"(?:objdump\b[^|;&\n]*\s-[a-zA-Z]*d|otool\s+-[a-zA-Z]*t)", re.M),
     "`{m} function 0x… --re <game>/re` shows the function, who calls it, what it calls, strings and imports."),
]


def suggestions(command, cwd, done):
    if "tools/macky" in command or not (cwd or "").startswith(ROOT):
        return []
    return [(key, text.format(m=MACKY)) for key, rx, text in RULES if key not in done and rx.search(command)]


def main():
    call = agents.read(sys.stdin)
    if not call:
        return 0
    if call.antigravity:
        if call.event != "PreInvocation":
            sys.stdout.write("{}")
            return 0
        command = "\n".join(agents.last_commands(call.transcript))
    else:
        if call.data.get("tool_name") != "Bash":
            return 0
        call.event = call.event or "PreToolUse"
        command = (call.data.get("tool_input") or {}).get("command", "")
    path = agents.state_path(call.session)
    done = set(agents.read_state(path).split())
    new = suggestions(command, call.cwd, done)
    if not new:
        if call.antigravity:
            sys.stdout.write("{}")
        return 0
    agents.write_state(path, "".join(k + "\n" for k, _ in new), append=True)
    text = "Token saving (org AGENTS.md): " + " ".join(t for _, t in new) + " This notice shows once per session."
    json.dump(agents.output(call, text), sys.stdout, ensure_ascii=False)
    return 0


if __name__ == "__main__":
    sys.exit(main())
