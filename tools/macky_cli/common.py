"""Shared helpers: repo root, short / full / JSON / to-file output."""
import json
import os
import sys

SHORT_LIMIT = 30

# Old Spanish output flags, kept as hidden aliases for one transition (tools/macky rewrites them).
FLAG_ALIASES = {"--completo": "--full", "--salida": "--output"}


def repo_root():
    """The macky-core folder (the one that contains tools/ and src/)."""
    return os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def add_output_flags(parser):
    g = parser.add_argument_group("output")
    g.add_argument("--full", action="store_true", help="no trimming (by default ~%d lines)" % SHORT_LIMIT)
    g.add_argument("--json", action="store_true", help="full data as JSON")
    g.add_argument("--output", metavar="FILE", help="write the full output to FILE and show only the summary")


def trim(lines, limit=SHORT_LIMIT):
    if len(lines) <= limit:
        return list(lines)
    rest = len(lines) - (limit - 1)
    return list(lines[: limit - 1]) + ["... %d more lines (--full, --json or --output file)" % rest]


def write_file(path, text):
    with open(path, "w", encoding="utf-8") as f:
        f.write(text if text.endswith("\n") else text + "\n")


def emit(args, short, full, data, out=None):
    """short/full: lists of lines. data: serializable structure for --json."""
    out = out or sys.stdout
    if args.json:
        text = json.dumps(data, ensure_ascii=False, indent=1, default=str)
        if args.output:
            write_file(args.output, text)
            out.write("JSON written to %s (%d bytes)\n" % (args.output, len(text)))
        else:
            out.write(text + "\n")
        return
    if args.output:
        write_file(args.output, "\n".join(full))
        for l in trim(short):
            out.write(l + "\n")
        out.write("Full output in %s\n" % args.output)
        return
    lines = full if args.full else trim(short)
    for l in lines:
        out.write(l + "\n")


def expand(path):
    return os.path.abspath(os.path.expanduser(path))
