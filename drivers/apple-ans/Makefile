# SPDX-License-Identifier: MIT
# Multi-SoC AppleAns NVMe Core: Tier 1 Host Unit Tests + ARM64 MSVC PE/COFF Check

ifeq ($(origin CC), default)
CC := clang
endif
BUILD    ?= build

CORE_SRCS := core/ans_soc.c core/ans_sart.c core/ans_rtkit.c core/ans_nvmmu.c core/ans_scsi.c
CORE_HDRS := core/ans_soc.h core/ans_sart.h core/ans_rtkit.h core/ans_nvmmu.h core/ans_scsi.h
TEST_SRC  := tests/test_apple_ans.c
TEST_BIN  := $(BUILD)/test_apple_ans

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic -O1 -g \
               -fsanitize=address,undefined -fno-omit-frame-pointer \
               -Icore

MSVC_CFLAGS := --target=aarch64-pc-windows-msvc -std=c11 -ffreestanding \
               -mgeneral-regs-only -fno-builtin -O2 \
               -Wall -Wextra -Werror -Wpedantic -Icore

MSVC_OBJS   := $(patsubst core/%.c,$(BUILD)/msvc/%.obj,$(CORE_SRCS))

.PHONY: all test msvc-check clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/msvc:
	@mkdir -p $(BUILD)/msvc

$(TEST_BIN): $(CORE_SRCS) $(TEST_SRC) $(CORE_HDRS) | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(TEST_SRC) -o $@

$(BUILD)/msvc/%.obj: core/%.c $(CORE_HDRS) | $(BUILD)/msvc
	$(CC) $(MSVC_CFLAGS) -c $< -o $@

msvc-check: $(MSVC_OBJS)
	@echo "[OK] ARM64 Windows MSVC PE/COFF freestanding compilation succeeded for all core modules."

test: $(TEST_BIN) msvc-check
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD)
