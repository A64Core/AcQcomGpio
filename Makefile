# Copyright (c) 2026, A64Core Contributors. All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause

KEXT_NAME := AcQcomGpio

SDK     ?= $(shell xcrun --show-sdk-path)
KDK_INC := $(SDK)/System/Library/Frameworks/Kernel.framework/Headers
CC      := clang
CXX     := clang++
CF      := $(shell if [ -x /opt/homebrew/opt/llvm/bin/clang-format ]; then echo /opt/homebrew/opt/llvm/bin/clang-format; else command -v clang-format; fi)

BUILD_DIR   := build
KEXT_BUNDLE := $(BUILD_DIR)/$(KEXT_NAME).kext
KEXT_BIN    := $(KEXT_BUNDLE)/Contents/MacOS/$(KEXT_NAME)
KEXT_PLIST  := $(KEXT_BUNDLE)/Contents/Info.plist

COMMON_FLAGS := \
	-arch arm64e \
	-mkernel \
	-DKERNEL \
	-DKERNEL_PRIVATE \
	-DDRIVER_PRIVATE \
	-DAPPLE \
	-DNeXT \
	-fno-builtin \
	-fno-common \
	-Os \
	-Wall -Wextra -Werror \
	-Wno-unused-parameter \
	-Isrc \
	-I$(KDK_INC) \
	-isysroot $(SDK)

CFLAGS   := $(COMMON_FLAGS)
CXXFLAGS := $(COMMON_FLAGS) -fapple-kext -fno-exceptions -fno-rtti
LDFLAGS  := -arch arm64e -mkernel -nostdlib -lkmodc++ -lkmod -lcc_kext -Xlinker -kext -isysroot $(SDK)

OBJS := $(BUILD_DIR)/$(KEXT_NAME).o $(BUILD_DIR)/kmod_info.o

.PHONY: all clean fmt fmt-check

all: $(KEXT_BIN) $(KEXT_PLIST)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/kmod_info.o: src/kmod_info.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(KEXT_BIN): $(OBJS)
	mkdir -p $(dir $@)
	$(CXX) $(LDFLAGS) $(OBJS) -o $@
	@ls -lh $@

$(KEXT_PLIST): Info.plist
	mkdir -p $(dir $@)
	cp -f $< $@

fmt:
	$(CF) -i src/*.cpp src/*.c

fmt-check:
	$(CF) --dry-run --Werror src/*.cpp src/*.c

clean:
	rm -rf $(BUILD_DIR)
