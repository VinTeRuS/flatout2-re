# Self-contained build of the vlan library and its test tool. Output in ../../../build/vlan
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
OUT  := $(HERE)../../../build/vlan
MC   := $(HERE)../../../third_party/monocypher/monocypher.c
SRCS := vlan.cpp vlan_crypto.cpp vlan_mqtt.cpp
HDRS := vlan.h vlan_crypto.h vlan_mqtt.h vlan_parse.h
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread
NDK  := $(HOME)/Android/Sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/linux-x86_64/bin
ACXX := $(NDK)/aarch64-linux-android29-clang++
ACC  := $(NDK)/aarch64-linux-android29-clang
AAR  := $(NDK)/llvm-ar

all: $(OUT)/vlan-test android
$(OUT)/vlan-test: $(addprefix $(HERE),$(SRCS) vlan_test.cpp $(HDRS)) $(MC)
	mkdir -p $(OUT)
	$(CC) -O2 -Wall -Wextra -c $(MC) -o $(OUT)/monocypher.o
	$(CXX) $(CXXFLAGS) -o $@ $(addprefix $(HERE),$(SRCS) vlan_test.cpp) $(OUT)/monocypher.o

android: $(OUT)/android/libvlan.a
$(OUT)/android/libvlan.a: $(addprefix $(HERE),$(SRCS) $(HDRS)) $(MC)
	mkdir -p $(OUT)/android
	for s in $(SRCS); do $(ACXX) -std=c++17 -O2 -Wall -Wextra -fPIC -c $(HERE)$$s -o $(OUT)/android/$${s%.cpp}.o || exit 1; done
	$(ACC) -O2 -Wall -Wextra -fPIC -c $(MC) -o $(OUT)/android/monocypher.o
	$(AAR) rcs $@ $(addprefix $(OUT)/android/,$(SRCS:.cpp=.o)) $(OUT)/android/monocypher.o

# fuzzers (clang, desktop): make fuzz ; binaries in $(OUT)/fuzz
FUZZ_FLAGS := -std=c++17 -O1 -g -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined -DVLAN_FUZZ_NOAUTH -pthread
fuzz: $(OUT)/fuzz/fuzz_parse $(OUT)/fuzz/fuzz_frame
$(OUT)/fuzz/fuzz_parse: $(HERE)fuzz/fuzz_parse.cpp $(addprefix $(HERE),$(HDRS))
	mkdir -p $(OUT)/fuzz
	clang++ $(FUZZ_FLAGS) -o $@ $<
$(OUT)/fuzz/fuzz_frame: $(HERE)fuzz/fuzz_frame.cpp $(addprefix $(HERE),$(SRCS) $(HDRS)) $(MC)
	mkdir -p $(OUT)/fuzz
	clang -O1 -g -fsanitize=address,undefined -c $(MC) -o $(OUT)/fuzz/monocypher.o
	clang++ $(FUZZ_FLAGS) -o $@ $< $(HERE)vlan_crypto.cpp $(HERE)vlan_mqtt.cpp $(OUT)/fuzz/monocypher.o

# whole host/join test under sanitizers
asan: $(addprefix $(HERE),$(SRCS) vlan_test.cpp $(HDRS)) $(MC)
	mkdir -p $(OUT)/asan
	clang -O1 -g -fsanitize=address,undefined -c $(MC) -o $(OUT)/asan/monocypher.o
	clang++ -std=c++17 -O1 -g -Wall -Wextra -pthread -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $(OUT)/asan/vlan-test $(addprefix $(HERE),$(SRCS) vlan_test.cpp) $(OUT)/asan/monocypher.o

clean:
	$(RM) -r $(OUT)
.PHONY: all android clean fuzz asan
