# Self-contained build of the vlan library and its test tool. Output in ../../../build/vlan
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
OUT  := $(HERE)../../../build/vlan
SRCS := vlan.cpp vlan_crypto.cpp vlan_mqtt.cpp
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread
NDK  := $(HOME)/Android/Sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/linux-x86_64/bin
ACXX := $(NDK)/aarch64-linux-android29-clang++
AAR  := $(NDK)/llvm-ar

all: $(OUT)/vlan-test android
$(OUT)/vlan-test: $(addprefix $(HERE),$(SRCS) vlan_test.cpp vlan.h vlan_crypto.h vlan_mqtt.h)
	mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -o $@ $(addprefix $(HERE),$(SRCS) vlan_test.cpp)

android: $(OUT)/android/libvlan.a
$(OUT)/android/libvlan.a: $(addprefix $(HERE),$(SRCS) vlan.h vlan_crypto.h vlan_mqtt.h)
	mkdir -p $(OUT)/android
	for s in $(SRCS); do $(ACXX) -std=c++17 -O2 -Wall -fPIC -c $(HERE)$$s -o $(OUT)/android/$${s%.cpp}.o || exit 1; done
	rm -f $@ && $(AAR) rcs $@ $(addprefix $(OUT)/android/,$(SRCS:.cpp=.o))
clean:
	rm -rf $(OUT)
.PHONY: all android clean
