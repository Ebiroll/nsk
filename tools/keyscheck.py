#!/usr/bin/env python3
"""Check the command output of the S31 test-keys target."""
import sys

lines = open(sys.argv[1], errors="replace").read().replace("\r", "").split("\n")
got = [x for x in lines if x in ("one", "two", "new")]
bad = [x for x in lines if x.startswith(("error ", "commands:"))]
print("history:", *got)
sys.exit(got != ["one", "two", "one", "one", "new"] or bool(bad))
