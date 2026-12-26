SDK_DIR  := MacKernelSDK
SYSROOT  := $(shell xcrun --sdk macosx --show-sdk-path)
OUT      := build
KEXT     := $(OUT)/HuaweiSMC.kext
BIN      := $(KEXT)/Contents/MacOS/HuaweiSMC

COMMON := -arch x86_64 -mmacosx-version-min=10.13 -isysroot $(SYSROOT) \
          -I$(SDK_DIR)/Headers -ILilu/Lilu -IVirtualSMC \
          -DPRODUCT_NAME=HuaweiSMC -DMODULE_VERSION=0.7.2 \
          -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
          -fno-builtin -fno-common -fno-stack-protector \
          -mkernel -fapple-kext -O2 -Wall -Wno-unused-parameter -Wno-deprecated-declarations -Wno-mismatched-tags

CXXFLAGS := $(COMMON) -std=c++17 -fno-rtti -fno-exceptions
CFLAGS   := $(COMMON)

LINK := clang++ -arch x86_64 -mmacosx-version-min=10.13 -isysroot $(SYSROOT) \
        -nostdlib -Xlinker -kext -L$(SDK_DIR)/Library/x86_64 \
        -lkmodc++ -lkmod -lcc_kext

all: $(BIN) $(KEXT)/Contents/Info.plist

$(OUT)/HuaweiSMC.o: src/HuaweiSMC.cpp src/WakeLog.hpp
	@mkdir -p $(OUT)
	clang++ $(CXXFLAGS) -c $< -o $@

$(OUT)/kmod_info.o: src/kmod_info.c
	@mkdir -p $(OUT)
	clang $(CFLAGS) -c $< -o $@

$(BIN): $(OUT)/HuaweiSMC.o $(OUT)/kmod_info.o
	@mkdir -p $(dir $@)
	$(LINK) $^ -o $@ || $(LINK) -Wl,-ld_classic $^ -o $@

$(KEXT)/Contents/Info.plist: src/Info.plist
	@mkdir -p $(dir $@)
	cp $< $@

clean:
	rm -rf $(OUT)

.PHONY: all clean
