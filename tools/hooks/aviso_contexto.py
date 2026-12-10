#!/usr/bin/env python3
# Transition stub: ~/.claude/settings.json still points at this old name; delete it once that file uses context_warning.py.
import os
import runpy

runpy.run_path(os.path.join(os.path.dirname(os.path.abspath(__file__)), "context_warning.py"), run_name="__main__")
