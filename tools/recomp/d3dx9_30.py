# Recompiler settings for Microsoft d3dx9_30.dll (needed for D3DXCreateEffect), relocated to 0x10000000 (its preferred
# base 0x400000 is the exe's). Function list: re/d3dx9_30/functions.csv from Ghidra (tools/ghidra/ExportFunctions.java).
import os

ROOT = os.environ.get("RECOMP_ROOT", os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
IMAGE = os.environ.get("FO2RE_D3DX9", "~/flatout2-re-data/extra/d3dx9_30.dll")
FUNCTIONS_CSV = os.path.join(ROOT, "re", "d3dx9_30", "functions.csv")
EXTRA_FUNCTIONS = os.path.join(ROOT, "re", "d3dx9_30", "extra_functions.txt")
TABLE_SUFFIX = "_d3dx9_30"
# CRT helpers (allmul, chkstk, ...): fill in with recompkit/recomp/find_helpers.py once the function list exists.
INLINE_HELPERS = {0x00615050: "ftol2", 0x006151be: "chkstk", 0x00615290: "aullshr", 0x00615370: "allmul"}
JUMP_TABLES = {}
SETJMP_IAT = {0x0040124c}   # _setjmp3 import slot (at the preferred base; the recompiler shifts it)
LONGJMP_IAT = {0x00401250}  # longjmp
