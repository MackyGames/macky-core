#!/usr/bin/env python3
"""Builds xrefs.sqlite from the TSV files of ExportXrefs.java. Usage: build_xrefs.py <tsv_dir> <out.sqlite>

The schema (table and column names, e.g. ranges(func, ini, fin)) is an on-disk format read by
tools/macky_cli/function.py: it does not change with the English rename.
"""
import os
import sqlite3
import sys

TABLES = {"functions": 5, "calls": 3, "strings": 3, "string_refs": 3, "import_refs": 3, "vtables": 5, "ranges": 3}


def rows(path, n):
    with open(path, encoding="utf-8", errors="replace", newline="\n") as fh:
        for line in fh:
            yield (line.rstrip("\n").split("\t") + [""] * n)[:n]


def main(d, out):
    tmp = out + ".tmp"
    if os.path.exists(tmp):
        os.remove(tmp)
    db = sqlite3.connect(tmp)
    db.executescript("""
CREATE TABLE functions(addr TEXT PRIMARY KEY, name TEXT, namespace TEXT, size INT, thunk INT);
CREATE TABLE calls(caller TEXT, callee TEXT, site TEXT);
CREATE TABLE strings(addr TEXT PRIMARY KEY, kind TEXT, str TEXT);
CREATE TABLE string_refs(str_addr TEXT, func TEXT, site TEXT);
CREATE TABLE import_refs(import TEXT, func TEXT, site TEXT);
CREATE TABLE vtables(class TEXT, vtable TEXT, slot INT, func TEXT, fname TEXT);
CREATE TABLE ranges(func TEXT, ini TEXT, fin TEXT);
""")
    for t, n in TABLES.items():
        path = os.path.join(d, t + ".tsv")
        db.executemany("INSERT INTO %s VALUES (%s)" % (t, ",".join("?" * n)), rows(path, n))
    db.executescript("""
CREATE INDEX i1 ON calls(callee); CREATE INDEX i2 ON calls(caller); CREATE INDEX i3 ON string_refs(str_addr);
CREATE INDEX i4 ON string_refs(func); CREATE INDEX i5 ON import_refs(import); CREATE INDEX i6 ON import_refs(func);
CREATE INDEX i7 ON vtables(class); CREATE INDEX i8 ON vtables(func); CREATE INDEX i9 ON functions(name);
CREATE INDEX i10 ON ranges(ini);
""")
    # Tables with fewer than 3 pointers are not vtables.
    db.execute("DELETE FROM vtables WHERE class IN (SELECT class FROM vtables GROUP BY class HAVING COUNT(*)<3)")
    db.commit()
    for t in TABLES:
        print(t, db.execute("select count(*) from %s" % t).fetchone()[0])
    db.close()
    os.replace(tmp, out)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
