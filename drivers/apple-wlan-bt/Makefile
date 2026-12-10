# SPDX-License-Identifier: MIT
# Multi-SoC Apple Broadcom BCM4387 / BCM4388 / BCM4378 WLAN + BT PCIe Core:
# Tier 1 Host ASan/UBSan Unit Tests + ARM64 Windows MSVC PE/COFF Freestanding Check

ifeq ($(origin CC), default)
CC := clang
endif
BUILD ?= build

CORE_HDRS := core/brcm_soc.h core/brcm_fw_loader.h core/brcm_msgbuf.h core/brcm_bt_pcie.h win/apple_pcie_dart_hvc.h
CORE_SRCS := core/brcm_soc.c core/brcm_fw_loader.c core/brcm_msgbuf.c core/brcm_bt_pcie.c
DART_SRC  := win/apple_pcie_dart_hvc.c
TEST_SRC     := tests/test_apple_wlan_bt.c
TEST_BIN     := $(BUILD)/test_apple_wlan_bt
BT_DISC_SRC  := tests/test_apple_bt_discovery.c
BT_DISC_BIN  := $(BUILD)/test_apple_bt_discovery

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic -O1 -g \
               -fsanitize=address,undefined -fno-omit-frame-pointer \
               -DAPPLE_PCIE_DART_HOST_TEST=1 -Icore -Iwin

MSVC_CFLAGS := --target=aarch64-pc-windows-msvc -std=c11 -ffreestanding -fno-builtin \
               -mgeneral-regs-only -Wall -Wextra -Werror -Wpedantic -Icore -Iwin

MSVC_OBJS   := $(patsubst core/%.c,$(BUILD)/msvc/%.obj,$(CORE_SRCS)) \
               $(BUILD)/msvc/apple_pcie_dart_hvc.obj

.PHONY: all test msvc-check clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/msvc:
	@mkdir -p $(BUILD)/msvc

$(TEST_BIN): $(CORE_SRCS) $(DART_SRC) $(TEST_SRC) $(CORE_HDRS) | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(DART_SRC) $(TEST_SRC) -o $@

$(BT_DISC_BIN): $(CORE_SRCS) $(BT_DISC_SRC) $(CORE_HDRS) | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(BT_DISC_SRC) -o $@

$(BUILD)/msvc/%.obj: core/%.c $(CORE_HDRS) | $(BUILD)/msvc
	$(CC) $(MSVC_CFLAGS) -c $< -o $@

$(BUILD)/msvc/apple_pcie_dart_hvc.obj: $(DART_SRC) $(CORE_HDRS) | $(BUILD)/msvc
	$(CC) $(MSVC_CFLAGS) -c $< -o $@

msvc-check: $(MSVC_OBJS)
	@for obj in $(MSVC_OBJS); do \
		if objdump -t "$$obj" | grep -E " (memcpy|memset|memmove|memcmp|strlen|strcmp|malloc|free|printf|sprintf|__chkstk)$$" >/dev/null; then \
			echo "[FAIL] Undefined libc symbol found in $$obj"; \
			objdump -t "$$obj" | grep -E " (memcpy|memset|memmove|memcmp|strlen|strcmp|malloc|free|printf|sprintf|__chkstk)$$"; \
			exit 1; \
		fi; \
		if objdump -d "$$obj" | grep -E "\t(f[a-z]+|ld1|st1|dup|movi|fmov|fmul|fadd|fsub|fdiv|scvtf|fcvtzs)\t" >/dev/null; then \
			echo "[FAIL] FPU/NEON instruction found in $$obj"; \
			exit 1; \
		fi; \
	done
	@echo "[OK] ARM64 Windows MSVC PE/COFF freestanding compilation succeeded for all core modules (0 libc, 0 FPU)."

test: $(TEST_BIN) $(BT_DISC_BIN) msvc-check
	./$(TEST_BIN)
	./$(BT_DISC_BIN)

clean:
	rm -rf $(BUILD)
