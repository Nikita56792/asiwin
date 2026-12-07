# Multi-SoC AppleCamera ISP Driver — Host ASan/UBSan Tests & ARM64 Freestanding Check
CC       := clang
BUILD    := build
CORE_DIR := core
TEST_DIR := tests

CORE_SRCS := \
	$(CORE_DIR)/apple_isp_core.c \
	$(CORE_DIR)/apple_isp_fw.c \
	$(CORE_DIR)/apple_isp_cisp.c

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion \
               -O1 -g -fsanitize=address,undefined -I$(CORE_DIR)

ARM64_WIN_CFLAGS := --target=aarch64-pc-windows-msvc -ffreestanding -fno-builtin \
                    -mgeneral-regs-only -std=c11 \
                    -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion \
                    -O2 -I$(CORE_DIR)

TEST_BIN   := $(BUILD)/test_apple_camera
ARM64_OBJS := $(patsubst $(CORE_DIR)/%.c,$(BUILD)/arm64_%.obj,$(CORE_SRCS))

.PHONY: all test host-test cross-check clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(TEST_BIN): $(CORE_SRCS) $(TEST_DIR)/test_apple_camera.c | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(TEST_DIR)/test_apple_camera.c -o $@

host-test: $(TEST_BIN)
	./$(TEST_BIN)

$(BUILD)/arm64_%.obj: $(CORE_DIR)/%.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

cross-check: $(ARM64_OBJS)
	@file $(ARM64_OBJS)
	@for obj in $(ARM64_OBJS); do \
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
	@echo "[PASS] Freestanding aarch64-pc-windows-msvc compile check (0 warnings, 0 undefined libc, 0 FPU)"

test: host-test cross-check

clean:
	rm -rf $(BUILD)
