# FlatOut 2 Android port

A port of FlatOut 2 (2006, GOG build) to Android. The game's x86 code (`FlatOut2.exe`) is recompiled to C with the
shared recompiler in `third_party/recompkit`, and a native host replaces Windows: it provides the Win32 API the game
imports and sends Direct3D 9 calls to DXVK (Vulkan). No game files are in this repository; you need your own copy.

Updates and releases: Telegram channel @vinterusports.

## Requirements

- arm64 phone with Android 8 or newer and Vulkan
- 4 GB RAM or more
- Tested on Pixel 6 (Mali-G78): about 60 fps at 720p. On Adreno (Snapdragon) the bundled Turnip driver is used.

## Install

1. Install `flatout2.apk` from Releases.
2. Copy the whole installed FlatOut 2 folder from your PC (GOG: the one with `fo2a.bfs`, `fo2b.bfs`, `fo2c.bfs`,
   `patch1.bfs` and the `filesystem` and `patch` folders) to the phone, as `FlatOut 2/` in the phone's storage
   (or `Android/data/com.flatout2re.game/files/game/`).
3. In that folder make a folder named `extra` and copy `d3dx9_30.dll` into it from the PC's `C:\Windows\SysWOW64`
   (`System32` on 32-bit Windows; DirectX 9.0c, installed with the game).
4. Start the app and tap **Check again**.

The gear button opens the settings: resolution, textures, FPS limit, battery saver, screen (16:9 or stretched),
GPU driver, steering (buttons or tilt), button opacity and size, vibration, language. **Layout** lets you move and
resize every button.

A gamepad (Xbox-style layout) works in menus and races: connect it before starting the game for analog steering,
triggers and rumble (RT throttle, LT brake, A nitro, B handbrake, Y reset, X look back, Back camera, LB / RB gears,
Start pause). A pad connected later drives with buttons until the next start. Touch buttons hide while it plays.

## Online

Multiplayer → **ONLINE** creates a room or joins one by its 8-character code (or a `flatout2re://join/CODE` link);
the game's own LAN mode then runs over an encrypted virtual network, no Steam or account needed. The host approves
every player and can kick them. Details: `src/native/vlan/SECURITY.md`.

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

### Android low-latency audio (optional)

On some devices Android rejects the fast output path for synchronous AAudio writes. The
[SDL 2.30.9 patch](android/SDL2-2.30.9-aaudio.patch) uses a data callback and a bounded queue
between the SDL mixer and AAudio. It requests low-latency game playback on open and after
route changes. Bluetooth headsets can still add substantial latency.

From the project root, with Ninja, CMake, `NDK` pointing to the Android NDK and `SDL_SRC`
pointing to a clean SDL2 checkout at `release-2.30.9`, build a separate SDL library.
The usual Android dependencies and `libmain.so` are still required.

```sh
export SDL_SRC
git -C "$SDL_SRC" apply --check "$PWD/android/SDL2-2.30.9-aaudio.patch"
git -C "$SDL_SRC" apply "$PWD/android/SDL2-2.30.9-aaudio.patch"
abi=arm64-v8a
out="$PWD/build/sdl-aaudio/$abi"
cmake -S "$SDL_SRC" -B "$out" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release \
    -DSDL_STATIC=OFF -DSDL_TEST=OFF -DSDL_SHARED=ON -DCMAKE_POLICY_VERSION_MINIMUM=3.5
cmake --build "$out" --target SDL2
mkdir -p "$out/lib"
cp "$out/libSDL2.so" "$out/lib/"
SDL_LIB_ROOT="$PWD/build/sdl-aaudio" android/build-apk.sh "$abi"
```

Apply the patch once per SDL checkout. Omit `SDL_LIB_ROOT` to package the usual prebuilt SDL.
Check `adb logcat` for `AAudio: mode=` and compare the active track in
`adb shell dumpsys media.audio_flinger` on the same output device before and after.

## Run

    build/native/fo2-native "<folder with FlatOut2.exe>"

Settings come from `fo2re.ini` in the working directory, or `FO2RE_<KEY>` environment variables. `tools/run-headless.sh`
runs the game under Xvfb; `tools/missing_imports.py` lists imports of a PE (`MISS_PE=...`) that the host does not
provide yet.

## Legal

This project contains no code or data from FlatOut 2 or from Microsoft; you need your own copy of the game.
FlatOut is a trademark of its owners; this port is not affiliated with or endorsed by them.
