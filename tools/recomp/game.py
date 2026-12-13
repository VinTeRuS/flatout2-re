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

# Widescreen (after ThirteenAG's Flatout2.WidescreenFix, WidescreenFixesPack 0a863fd0^): instructions that load the
# 4:3 HUD constants and the FOV degree factor from .rdata (folded into the code) are pointed at floats in the unused
# tail of .data, which the host fills from the back buffer size (src/native/d3d9.cpp, Fo2Widescreen).
WS_HUD_SCALE, WS_HUD_OFFSET, WS_FOV, WS_TRI_SCALE = 0x903f00, 0x903f04, 0x903f08, 0x903f0c
_HUD_640 = 0x67dbe4  # 1/640
_HUD_SCALE_SITES = [  # fmul dword ptr [1/640]: ThirteenAG's 56 matches without 14-16, 18, 39, 40, 44, 45, 47, 48
    0x46040d, 0x460df4, 0x477c39, 0x4783c5, 0x47c99b, 0x483970, 0x48ed4a, 0x48ffde, 0x4945f4, 0x494c29, 0x495166,
    0x49574d, 0x495938, 0x495b77, 0x49688e, 0x496f89, 0x497bbb, 0x497d86, 0x497e0a, 0x498011, 0x498ad7, 0x49996c,
    0x49a796, 0x49adb9, 0x49b675, 0x49bdd6, 0x49daba, 0x49dd5a, 0x49e05b, 0x4a1efd, 0x4a68a1, 0x4a7c6c, 0x4a7e18,
    0x4a80d3, 0x4a8143, 0x4a9ecb, 0x4aa524, 0x4aaf8c, 0x4b4dac, 0x4b8052, 0x4c44f5, 0x4c60c2, 0x4c6a3c, 0x4c6eeb,
    0x535692, 0x59d0c0]


def _ws_patches():
    import pefile, struct
    pe = pefile.PE(os.path.expanduser(IMAGE), fast_load=True)
    out = {}

    def at(va, old, new):
        got = pe.get_data(va - pe.OPTIONAL_HEADER.ImageBase, len(old))
        assert got == old, "widescreen patch at %x: %s" % (va, got.hex())
        out[va] = new

    a = lambda x: struct.pack("<I", x)
    for va in _HUD_SCALE_SITES:
        at(va, b"\xd8\x0d" + a(_HUD_640), b"\xd8\x0d" + a(WS_HUD_SCALE))
    at(0x460217, b"\xd9\x05" + a(_HUD_640), b"\xd9\x05" + a(WS_HUD_SCALE))
    at(0x4b4c6c, b"\xd9\x05" + a(_HUD_640), b"\xd9\x05" + a(WS_TRI_SCALE))  # derby triangles etc, see Fo2TriScale
    at(0x53bbf3, b"\xd9\x05" + a(0x67db6c), b"\xd9\x05" + a(WS_HUD_OFFSET))  # HUD x offset, 0.0
    # Speed FOV boost of the chase camera (spline 0x4d0ed0, degrees -> radians here): scaled by (4/3) / aspect, see
    # Fo2Widescreen. ThirteenAG's factor here made it larger instead (a fisheye at nitro speed on 20:9).
    at(0x4d0f0c, b"\xd8\x0d" + a(0x67dbec), b"\xd8\x0d" + a(WS_FOV))
    return out


BYTE_PATCHES = _ws_patches()
# 0x4b4c50 (screen quad helper) takes the widescreen scale except under 0x4b4bf0 called from the two places
# ThirteenAG restores (derby triangles, text background stripe), which keep 1/640.
PRE_HOOKS = {0x4b4c50: "Fo2TriScale"}
