#!/bin/bash
# Packages the APK without Gradle: SDL's Java activity + ours -> classes.dex, the manifest -> aapt2, native
# libraries for the requested ABIs, then zipalign and apksigner (debug key).
#
# Usage: android/build-apk.sh [abi ...]          (default: arm64-v8a)
# Needs: build/android/<abi>/libmain.so (make -C src/native PLATFORM=android ABI=<abi>) and the libraries from
# android/build-deps.sh in $DEPS_ROOT/<abi>/lib. Output: build/apk/flatout2.apk
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=${ANDROID_HOME:-$HOME/Android/Sdk}
BUILD_TOOLS=${BUILD_TOOLS:-$SDK/build-tools/36.0.0}
PLATFORM_JAR=${PLATFORM_JAR:-$SDK/platforms/android-35/android.jar}
DEPS_ROOT=${DEPS_ROOT:-$HOME/flatout2-re-data/android-deps}
# Optional SDL build, e.g. the low-latency AAudio patch documented in README.md.
SDL_LIB_ROOT=${SDL_LIB_ROOT:-$DEPS_ROOT}
TURNIP_ROOT=${TURNIP_ROOT:-$HOME/flatout2-re-data/android-turnip}
SDL_SRC=${SDL_SRC:-$HOME/proto-re-data/android-deps-src/SDL2}
KEYSTORE=${KEYSTORE:-$HOME/.android/debug.keystore}
ABIS=("${@:-arm64-v8a}")

OUT=$ROOT/build/apk
rm -rf "$OUT"
mkdir -p "$OUT/classes" "$OUT/dex" "$OUT/pkg"

# Java: SDL's activity classes plus ours.
javac --release 11 -encoding UTF-8 -nowarn -cp "$PLATFORM_JAR" -d "$OUT/classes" \
    "$SDL_SRC"/android-project/app/src/main/java/org/libsdl/app/*.java "$ROOT"/android/java/com/flatout2re/game/*.java
"$BUILD_TOOLS/d8" --release --min-api 26 --lib "$PLATFORM_JAR" --output "$OUT/dex" \
    $(find "$OUT/classes" -name '*.class')

# Resources (launcher icon: the game's own FlatOut2.ico, baked into res/).
"$BUILD_TOOLS/aapt2" compile --dir "$ROOT/android/res" -o "$OUT/res.zip"
"$BUILD_TOOLS/aapt2" link -o "$OUT/base.apk" -I "$PLATFORM_JAR" --manifest "$ROOT/android/AndroidManifest.xml" \
    -R "$OUT/res.zip" --auto-add-overlay --min-sdk-version 26 --target-sdk-version 35

cp "$OUT/dex/classes.dex" "$OUT/pkg/"
for abi in "${ABIS[@]}"; do
    mkdir -p "$OUT/pkg/lib/$abi"
    cp "${LIBMAIN_DIR:-$ROOT/build/android/$abi}/libmain.so" "$SDL_LIB_ROOT/$abi/lib/libSDL2.so" \
        "$DEPS_ROOT/$abi/lib/libdxvk_d3d9.so" "$OUT/pkg/lib/$abi/"
    # arm64: libmain.so targets ARMv8.2 + RCpc; the ARMv8.0 build for older cores (make ... ARM_ARCH=armv8-a
    # OUT=../../build/android/arm64-v8a-v80) ships next to it, GameActivity picks one at run time.
    # The Turnip probe program (an executable, named like a library so the installer extracts it with the rest).
    if [ -e "$ROOT/build/android/$abi/libturnipprobe.so" ]; then
        cp "$ROOT/build/android/$abi/libturnipprobe.so" "$OUT/pkg/lib/$abi/"
    fi
    if [ -e "$ROOT/build/android/$abi-v80/libmain.so" ]; then
        cp "$ROOT/build/android/$abi-v80/libmain.so" "$OUT/pkg/lib/$abi/libmain_v80.so"
    fi
    # DXVK 1.9.2 and 1.10.3 (Vulkan 1.1 builds, soname libdxvk_d3d9.so) for GPUs without Vulkan 1.3 and for ARM's
    # driver r38 and older, where DXVK 2.x draws garbage; GameActivity picks one at run time.
    DXVK19=${DXVK19-$HOME/port-deps/dxvk19-vk11}
    if [ -n "$DXVK19" ] && [ -e "$DXVK19/$abi/lib/libdxvk_d3d9.so" ]; then
        cp "$DXVK19/$abi/lib/libdxvk_d3d9.so" "$OUT/pkg/lib/$abi/libdxvk_d3d9_19.so"
    fi
    if [ -n "$DXVK19" ] && [ -e "$DXVK19/$abi/lib/libdxvk_d3d9_110.so" ]; then
        cp "$DXVK19/$abi/lib/libdxvk_d3d9_110.so" "$OUT/pkg/lib/$abi/libdxvk_d3d9_110.so"
    fi
    # Adreno: Turnip and the adrenotools hooks (android/build-turnip.sh), when built
    if [ "$abi" = arm64-v8a ] && [ -e "$TURNIP_ROOT/lib/libvulkan_freedreno.so" ]; then
        cp "$TURNIP_ROOT"/lib/*.so "$OUT/pkg/lib/$abi/"
    fi
    "$SDK"/ndk/*/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip --strip-unneeded "$OUT/pkg/lib/$abi"/*.so
done
(cd "$OUT/pkg" && zip -q -r "$OUT/base.apk" classes.dex lib)

"$BUILD_TOOLS/zipalign" -P 16 -f 4 "$OUT/base.apk" "$OUT/aligned.apk"
"$BUILD_TOOLS/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
    --out "$OUT/flatout2.apk" "$OUT/aligned.apk"
ls -la "$OUT/flatout2.apk"
