# Native host (no Wine): the recompiled engine plus the Win32 emulation layer.
#   make                         Linux x86-64 executable (build/native/fo2-native)
#   make PLATFORM=android [ABI=arm64-v8a|x86_64]
#                                libmain.so for the APK (android/build-apk.sh), against the libraries from
#                                android/build-deps.sh
PLATFORM ?= linux
# Generated at the exe's own base: third_party/recompkit/recomp/recomp.py --functions all --split 400 --out build/recomp/all
RECOMP_DIR ?= ../../build/recomp/all
RUNTIME := ../../third_party/recompkit/runtime
DXVK ?= $(HOME)/flatout2-re-data/deps/dxvk
# Guest memory: a 4 GiB window at 64 GiB (guest.h kGuestBase), clear of the low 4 GiB that Android's Java heap and
# Qualcomm's GPU driver use.
NANTRIP ?= 0
COMMON_FLAGS := $(if $(filter 1,$(NANTRIP)),-DRECOMP_NAN_TRIP) -DRECOMP_FLAT_MEMORY -DRECOMP_GUEST_BASE=0x1000000000ull -fsigned-char -I$(RUNTIME)
# Generated code: flat memory turns G() into plain pointers. -O1 on the desktop keeps rebuilds quick; Android gets
# -O2 (clang: barely slower to build).
RECOMP_OPT ?= -O1
RECOMP_CFLAGS = -std=c11 $(RECOMP_OPT) $(RECOMP_EXTRA) -g0 -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -w $(COMMON_FLAGS) \
                $(TARGET_FLAGS)
CXXFLAGS = -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter $(COMMON_FLAGS) $(TARGET_FLAGS) \
           -I$(DXVK)/include/native/directx -I$(DXVK)/include/native/windows -I$(DXVK)/include/native/wsi \
           $(DEP_INCLUDES)

ifeq ($(PLATFORM),android)
ABI ?= arm64-v8a
NDK ?= $(HOME)/Android/Sdk/ndk/28.2.13676358
DEPS ?= $(HOME)/flatout2-re-data/android-deps/$(ABI)
TRIPLE := $(if $(filter x86_64,$(ABI)),x86_64,aarch64)-linux-android26
TOOLCHAIN := $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin
CXX := $(TOOLCHAIN)/$(TRIPLE)-clang++
CC := $(TOOLCHAIN)/$(TRIPLE)-clang
OUT ?= ../../build/android/$(ABI)
# arm64: ARMv8.2 + RCpc (Cortex-A55/A76/X1 and newer, i.e. phones from 2019 on): LDAPR for the TSO acquire loads,
# inline LSE atomics. ARM_ARCH=armv8-a builds for older cores (Cortex-A53/A73), with outline atomics.
ARM_ARCH ?= armv8.2-a+rcpc
TARGET_FLAGS := -fPIC $(if $(filter arm64-v8a,$(ABI)),-march=$(ARM_ARCH) -mtune=cortex-a76 \
                $(if $(filter armv8-a,$(ARM_ARCH)),-moutline-atomics))
RECOMP_OPT := -O2
# arm64 is weakly ordered: guest memory accesses get x86-like ordering (runtime.h RECOMP_TSO); tso=0 to measure.
TSO ?= 1
RECOMP_EXTRA := $(if $(filter 1,$(TSO)),-DRECOMP_TSO)
DEP_INCLUDES := -I$(DEPS)/include
LDFLAGS := -shared -Wl,-Bsymbolic -static-libstdc++ -Wl,--no-undefined -L$(DEPS)/lib -ldxvk_d3d9 -lSDL2 -lz -llog -landroid
# Adreno: Turnip and libadrenotools from android/build-turnip.sh (arm64 only; built without them otherwise).
TURNIP ?= $(HOME)/flatout2-re-data/android-turnip
ifneq ($(and $(filter arm64-v8a,$(ABI)),$(wildcard $(TURNIP)/lib/libadrenotools.a)),)
DEP_INCLUDES += -I$(TURNIP)/include -DFO2RE_ADRENOTOOLS
LDFLAGS += -L$(TURNIP)/lib -ladrenotools -llinkernsbypass -ldl \
           -Wl,--defsym=android_get_device_api_level=fo2re_device_api_level
# The driver probe program (turnip_probe.cpp): API 29 like libadrenotools, plain ARMv8.0 so one build runs on all.
EXTRA := $(OUT)/libturnipprobe.so
endif
BINARY := libmain.so
# vlan wants getrandom() (declared from API 28; minSdk is 26): headers of API 29, the call goes to fo2re_getrandom
# (room_jni.cpp, a raw syscall).
VLAN_CXX = $(TOOLCHAIN)/$(subst android26,android29,$(TRIPLE))-clang++
VLAN_FLAGS := -Dgetrandom=fo2re_getrandom
else
CXX ?= g++
CC ?= gcc
OUT ?= ../../build/native
# DXVK native (D3D9 on Vulkan) for the desktop build.
DXVK_LIB ?= $(DXVK)/build-native/src/d3d9
TARGET_FLAGS :=
DEP_INCLUDES :=
LDFLAGS := -pthread -L$(DXVK_LIB) -Wl,-rpath,$(DXVK_LIB) -ldxvk_d3d9 -lSDL2 -lz
BINARY := fo2-native
endif

# Profile-guided optimisation (clang): PGO=gen builds an instrumented libmain that writes files/fo2.profraw every
# 60 s while playing (d3d9.cpp); merge with llvm-profdata into PGO_DATA and build again with PGO=use.
PGO ?=
PGO_DATA ?= ../../build/pgo/fo2.profdata
ifeq ($(PGO),gen)
RECOMP_EXTRA += -fprofile-instr-generate
CXXFLAGS += -fprofile-instr-generate -DFO2RE_PGO_GEN
LDFLAGS += -fprofile-instr-generate
OUT := $(OUT)-pgogen
endif
ifeq ($(PGO),use)
RECOMP_EXTRA += -fprofile-instr-use=$(abspath $(PGO_DATA)) -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
CXXFLAGS += -fprofile-instr-use=$(abspath $(PGO_DATA)) -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
OUT := $(OUT)-pgo
endif

SRCS := main.cpp memory.cpp loader.cpp imports.cpp runtime.cpp thread.cpp kernel32.cpp msvcrt.cpp user32.cpp \
        advapi32.cpp misc.cpp d3d9.cpp input.cpp dinput.cpp gamepad.cpp config.cpp watchdog.cpp vulkan_driver.cpp \
        perf_hint.cpp stubs.cpp dsound.cpp profiler.cpp winext.cpp fo2_imports.cpp debug.cpp room_jni.cpp room_lua.cpp room_mod.cpp room_script.cpp bfs.cpp
# Virtual LAN (online rooms) and its crypto library; compiled with the vlan sources' own warning level.
VLAN_SRCS := vlan.cpp vlan_crypto.cpp vlan_mqtt.cpp
MONOCYPHER := ../../third_party/monocypher/monocypher.c
VLAN_CXX ?= $(CXX)
VLAN_FLAGS ?=
VLAN_OBJS := $(VLAN_SRCS:%.cpp=$(OUT)/vlan/%.o) $(OUT)/vlan/monocypher.o
EXTRA_IMAGES := d3dx9_30
GEN := $(wildcard $(RECOMP_DIR)/*.c)
GENX := $(foreach i,$(EXTRA_IMAGES),$(wildcard ../../build/recomp/$(i)/*.c))
OBJS = $(SRCS:%.cpp=$(OUT)/%.o) $(VLAN_OBJS) $(GEN:$(RECOMP_DIR)/%.c=$(OUT)/gen/%.o) $(patsubst ../../build/recomp/%.c,$(OUT)/genx/%.o,$(GENX))

all: $(OUT)/$(BINARY) $(EXTRA)

$(OUT)/libturnipprobe.so: turnip_probe.cpp turnip_load.h
	@mkdir -p $(dir $@)
	$(TOOLCHAIN)/aarch64-linux-android29-clang++ -std=c++17 -O2 -fPIE -pie -march=armv8-a -moutline-atomics -static-libstdc++ \
		-I$(TURNIP)/include -o $@ $< -L$(TURNIP)/lib -ladrenotools -llinkernsbypass -ldl -llog

$(OUT)/$(BINARY): $(OBJS)
	$(CXX) -o $@ $^ $(LDFLAGS)

$(OUT)/gamepad.o: gamepad_rumble.h

$(OUT)/%.o: %.cpp guest.h win.h turnip_load.h $(RUNTIME)/runtime.h d3d9_gen.inc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(OUT)/vlan/%.o: vlan/%.cpp vlan/vlan.h vlan/vlan_crypto.h vlan/vlan_mqtt.h vlan/vlan_parse.h
	@mkdir -p $(dir $@)
	$(VLAN_CXX) -std=c++17 -O2 -Wall -Wextra -pthread $(TARGET_FLAGS) $(VLAN_FLAGS) -c -o $@ $<

$(OUT)/vlan/monocypher.o: $(MONOCYPHER)
	@mkdir -p $(dir $@)
	$(CC) -O2 -Wall -Wextra $(TARGET_FLAGS) -c -o $@ $<

$(OUT)/gen/%.o: $(RECOMP_DIR)/%.c $(RUNTIME)/runtime.h $(RUNTIME)/runtime_fp.h $(RUNTIME)/runtime_simd.h
	@mkdir -p $(dir $@)
	$(CC) $(RECOMP_CFLAGS) -c -o $@ $<

$(OUT)/genx/%.o: ../../build/recomp/%.c $(RUNTIME)/runtime.h $(RUNTIME)/runtime_fp.h $(RUNTIME)/runtime_simd.h
	@mkdir -p $(dir $@)
	$(CC) $(RECOMP_CFLAGS) -c -o $@ $<

clean:
	rm -rf $(OUT)

.PHONY: all clean
