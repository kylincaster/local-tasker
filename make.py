#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
make.py — LocalTasker first-run environment setup and build configuration.

Only Python 3 is supported. The implementation lives in make_impl.py; this
launcher exists so an accidental `python2 make.py` gets a clear refusal
message instead of a confusing syntax error.

Usage:
    ./make.py                     # interactive: detect, propose, confirm, build
    ./make.py --yes               # accept every proposal and build
    ./make.py --yes --mode debug  # non-interactive, explicit build mode
    ./make.py --dry-run           # show what would change, write nothing
    ./make.py --no-make           # configure only, do not build
    ./make.py --no-clean          # build without `make clean` first
    ./make.py --force-clean       # clean even if a hub is running (kills it)
"""

import os
import sys

if sys.version_info[0] < 3:
    sys.stderr.write(
        "Error: make.py requires Python 3 (only Python 3 is supported; "
        "Python 2.7 cannot run it).\n"
    )
    sys.exit(2)

_HERE = os.path.dirname(os.path.abspath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

if __name__ == "__main__":
    _impl = os.path.join(_HERE, "make_impl.py")
    with open(_impl, "r", encoding="utf-8") as _f:
        _code = compile(_f.read(), _impl, "exec")
    # Keep sys.argv[0] as make.py so argparse/help report the public entry point.
    exec(_code, {"__name__": "__main__", "__file__": _impl, "__package__": None})
else:
    # Tests import make.py as a module and call its helpers directly.
    from make_impl import *  # noqa: F401,F403
