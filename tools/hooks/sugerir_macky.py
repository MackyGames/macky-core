#!/usr/bin/env python3
# Transition stub: ~/.claude/settings.json still points at this old name; delete it once that file uses suggest_macky.py.
import os
import runpy

runpy.run_path(os.path.join(os.path.dirname(os.path.abspath(__file__)), "suggest_macky.py"), run_name="__main__")
