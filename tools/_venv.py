"""Run the project's tools with the venv that has their dependencies.

The board tools need pyserial and Pillow, which live in emulator/.venv. When a script is started
with the system python and a dependency is missing, this re-executes it with the venv's
interpreter instead of failing with ModuleNotFoundError.
"""
import os
import sys

VENV_PYTHON = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                           "emulator", ".venv", "bin", "python")


def require(module):
    """Make sure `module` is importable, re-running this script in the venv if it is not."""
    try:
        __import__(module)
    except ModuleNotFoundError:
        # The venv's python is often a symlink to the same binary as the one running us, so
        # compare sys.prefix, not the interpreter path
        if not _in_venv() and os.path.exists(VENV_PYTHON):
            os.execv(VENV_PYTHON, [VENV_PYTHON, *sys.argv])
        raise SystemExit(f"{module} is missing and {VENV_PYTHON} does not provide it")


def _in_venv():
    venv_dir = os.path.dirname(os.path.dirname(VENV_PYTHON))
    return os.path.realpath(sys.prefix) == os.path.realpath(venv_dir)
