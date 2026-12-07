# SPDX-License-Identifier: BSD-2-Clause-Patent
# Multi-SoC ApplePower Core: Tier 1 Host Unit Tests + ARM64 MSVC PE/COFF Check

ifeq ($(origin CC), default)
CC := clang
endif
BUILD ?= build

CORE_HDRS := core/apple_dvfs_pep.h core/apple_smc_core.h core/apple_sleep_core.h core/apple_atc_phy.h core/apple_ucm_pd.h core/apple_spmi_ace3.h
CORE_SRCS := core/apple_dvfs_pep.c core/apple_smc_core.c core/apple_sleep_core.c core/apple_atc_phy.c core/apple_ucm_pd.c core/apple_spmi_ace3.c
TEST_SRC  := tests/test_apple_power.c
TEST_BIN  := $(BUILD)/test_apple_power

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion -O1 -g \
               -fsanitize=address,undefined -fno-omit-frame-pointer \
               -Icore -Iinclude

MSVC_CFLAGS := --target=aarch64-pc-windows-msvc -std=c11 -ffreestanding -fno-builtin -mgeneral-regs-only \
               -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion -Icore -Iinclude

MSVC_OBJS := $(patsubst core/%.c,$(BUILD)/msvc/%.obj,$(CORE_SRCS))

.PHONY: all test msvc-check clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/msvc:
	@mkdir -p $(BUILD)/msvc

$(TEST_BIN): $(CORE_SRCS) $(CORE_HDRS) $(TEST_SRC) include/apple_power_ioctl.h win/asiwin_vlink_ioctl.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(TEST_SRC) -o $@

$(BUILD)/msvc/%.obj: core/%.c $(CORE_HDRS) | $(BUILD)/msvc
	$(CC) $(MSVC_CFLAGS) -c $< -o $@

msvc-check: $(MSVC_OBJS)
	@echo "[OK] ARM64 Windows MSVC PE/COFF freestanding compilation succeeded for all core modules."

test: $(TEST_BIN) msvc-check
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD)
