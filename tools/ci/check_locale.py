#!/usr/bin/env -S python3 -I
"""Checks locale/*.strings like ValidateTables does in ctest, for the ubuntu CI (no build needed).

Every table has the same keys as en.strings, the same {n} placeholders per key, and no stray brace.
    python3 -I tools/ci/check_locale.py [locale dir]
"""
import os
import re
import sys

PH = re.compile(r"\{(\d+)\}")


def read_table(path):
    out = {}
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            if " = " not in s and "=" not in s:
                raise ValueError("%s:%d: no '='" % (path, n))
            k, v = s.split("=", 1)
            k, v = k.strip(), v.strip()
            if k in out:
                raise ValueError("%s:%d: repeated key %s" % (path, n, k))
            out[k] = v
    return out


def problems(tables):
    errs = []
    en = tables.get("en")
    if en is None:
        return ["en.strings missing"]
    for code, t in sorted(tables.items()):
        for k in sorted(set(en) - set(t)):
            errs.append("%s: missing key %s" % (code, k))
        for k in sorted(set(t) - set(en)):
            errs.append("%s: key not in en: %s" % (code, k))
        for k in sorted(set(en) & set(t)):
            if sorted(PH.findall(en[k])) != sorted(PH.findall(t[k])):
                errs.append("%s: %s has placeholders %s, en has %s" % (code, k, PH.findall(t[k]), PH.findall(en[k])))
            rest = PH.sub("", t[k])
            if "{" in rest or "}" in rest:
                errs.append("%s: %s has a stray brace" % (code, k))
    return errs


def main(argv):
    d = argv[0] if argv else os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "locale")
    tables = {}
    for f in sorted(os.listdir(d)):
        if f.endswith(".strings"):
            tables[f[:-len(".strings")]] = read_table(os.path.join(d, f))
    errs = problems(tables)
    for e in errs:
        print("::error::%s" % e)
    print("%d tables, %d keys in en, %d problems" % (len(tables), len(tables.get("en", {})), len(errs)))
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
