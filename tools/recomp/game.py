# Recompiler settings for FlatOut 2 (GOG 2.1.0.9, FlatOut2.exe, sha256 in re/target.sha256); read by recompkit.
import os

ROOT = os.environ.get("RECOMP_ROOT", os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
IMAGE = os.environ.get("FO2RE_EXE", "~/.wine/drive_c/GOG Games/FlatOut 2/FlatOut2.exe")
FUNCTIONS_CSV = os.path.join(ROOT, "re", "functions.csv")
EXTRA_FUNCTIONS = os.path.join(ROOT, "re", "extra_functions.txt")
# CRT helpers: filled from find_helpers output once the function list exists.
INLINE_HELPERS = {}
