#!/usr/bin/env python3
"""Regression test: a second process that loads ERPL must not crash the first one.

Every process extracts the bundled SAP libraries to the same directory. Writing them in
place truncated the files the first process had mapped, and it died with SIGSEGV or SIGBUS.

Usage: python3 test_two_processes.py /path/to/erpl.duckdb_extension
"""
import subprocess
import sys

if len(sys.argv) < 2:
    print(f"Usage: {sys.argv[0]} /path/to/erpl.duckdb_extension", file=sys.stderr)
    sys.exit(1)

COUNT = "SELECT count(*) FROM duckdb_functions() WHERE function_name LIKE 'sap_%'"

if len(sys.argv) > 2:
    import duckdb

    con = duckdb.connect(config={"allow_unsigned_extensions": True})
    con.execute("LOAD erpl")
    assert con.execute(COUNT).fetchone()[0] > 0
    print("READY", flush=True)
    if sys.argv[2] == "wait":
        sys.stdin.readline()
        assert con.execute(COUNT).fetchone()[0] > 0
    con.close()
    sys.exit(0)

import duckdb

con = duckdb.connect(config={"allow_unsigned_extensions": True})
con.execute(f"INSTALL {sys.argv[1]!r}")
con.close()

first = subprocess.Popen([sys.executable, __file__, sys.argv[1], "wait"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
for line in first.stdout:
    if line.strip() == "READY":
        break
else:
    sys.exit(f"FAILED -- the first process did not load ERPL (exit code {first.wait()})")

second = subprocess.run([sys.executable, __file__, sys.argv[1], "once"], stdout=subprocess.PIPE, text=True)
assert second.returncode == 0, f"second process: exit code {second.returncode}"

first.communicate("go\n", timeout=120)
assert first.returncode == 0, f"first process: exit code {first.returncode} after a second one loaded ERPL"
print("PASSED -- two processes with ERPL side by side")
