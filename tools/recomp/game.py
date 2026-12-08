# Recompiler settings for FlatOut 2 (GOG 2.1.0.9, FlatOut2.exe, sha256 in re/target.sha256); read by recompkit.
import os

ROOT = os.environ.get("RECOMP_ROOT", os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
IMAGE = os.environ.get("FO2RE_EXE", "~/.wine/drive_c/GOG Games/FlatOut 2/FlatOut2.exe")
FUNCTIONS_CSV = os.path.join(ROOT, "re", "functions.csv")
EXTRA_FUNCTIONS = os.path.join(ROOT, "re", "extra_functions.txt")
# Static MSVC 7.1 CRT: setjmp/longjmp and helpers (Ghidra function IDs + recompkit find_helpers).
SETJMP_TARGETS = {0x00602d54}   # __setjmp3
LONGJMP_TARGETS = {0x00602cd8}  # _longjmp
INLINE_HELPERS = {0x00602864: "ftol2", 0x00603f50: "allmul", 0x0064f120: "aullshr", 0x006042b0: "chkstk"}
