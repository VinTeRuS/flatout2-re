# FlatOut 2 Android port

A port of FlatOut 2 (2006, GOG build) to Android. The game's x86 code (`FlatOut2.exe`) is recompiled to C with the
shared recompiler in `third_party/recompkit`, and a native host replaces Windows: it provides the Win32 API the game
imports and sends Direct3D 9 calls to DXVK (Vulkan). No game files are in this repository; you need your own copy.

Updates and releases: Telegram channel @vinterusports.

## Layout

- `src/native/` - the host: loader, memory, kernel32/user32/msvcrt/advapi32 shims, Direct3D 9 bridge, DirectSound,
  DirectInput, input, gamepad, Winsock (real sockets), Vulkan driver selection (Turnip on Adreno), debug console.
  `fo2_imports.cpp` holds the small failure-returning stubs (waveIn, msacm32, GDI text, resources).
- `tools/recomp/game.py` - recompiler settings for `FlatOut2.exe`; `tools/recomp/d3dx9_30.py` - the extra image.
- `tools/` - `regen.sh`, `regen_extra.sh`, `missing_imports.py`, `run-headless.sh`, `dbg.sh`, Ghidra export scripts.
- `re/` - function lists from Ghidra (`functions.csv`, `d3dx9_30/functions.csv`).
- `android/` - the Android app.

## Build (desktop, Linux)

Needs `python3` with `capstone` and `pefile`, `gcc`, SDL2, and a native DXVK build (default
`~/flatout2-re-data/deps/dxvk`, override with `DXVK=`).

    tools/regen.sh          # FlatOut2.exe -> build/recomp/all (needs re/functions.csv)
    tools/regen_extra.sh    # d3dx9_30.dll at 0x10000000 -> build/recomp/d3dx9_30
    make -C src/native      # build/native/fo2-native

`d3dx9_30.dll` (Microsoft's, for `D3DXCreateEffect`) is expected in `~/flatout2-re-data/extra/` (setting `extra_dir`
or `FO2RE_EXTRA_DIR` changes it). On Android: `make -C src/native PLATFORM=android` gives `libmain.so`.

## Run

    build/native/fo2-native "<folder with FlatOut2.exe>"

Settings come from `fo2re.ini` in the working directory, or `FO2RE_<KEY>` environment variables. `tools/run-headless.sh`
runs the game under Xvfb; `tools/missing_imports.py` lists imports of a PE (`MISS_PE=...`) that the host does not
provide yet.
