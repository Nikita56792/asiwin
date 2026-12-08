# AppleAne (Apple Neural Engine NPU / H13-H14-H16 / DART-T8110)
# Host ASan/UBSan Tests & ARM64 Windows Freestanding COFF Verification
CC       := clang
OBJDUMP  := $(shell command -v llvm-objdump || command -v objdump)
BUILD    := build
CORE_DIR := core
INC_DIR  := include
UMD_DIR  := umd
TEST_DIR := tests

CORE_SRCS := \
	$(CORE_DIR)/apple_ane_soc.c \
	$(CORE_DIR)/apple_ane_hw.c

UMD_SRCS := \
	$(UMD_DIR)/apple_ane_ep.c

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion \
               -O1 -g -fsanitize=address,undefined \
               -I$(INC_DIR) -I$(CORE_DIR) -I$(UMD_DIR)

ARM64_WIN_CFLAGS := --target=aarch64-pc-windows-msvc -ffreestanding -fno-builtin \
                    -mgeneral-regs-only -std=c11 \
                    -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion \
                    -O2 -I$(INC_DIR) -I$(CORE_DIR)

TEST_BIN   := $(BUILD)/test_apple_ane
ARM64_OBJS := $(BUILD)/arm64_apple_ane_soc.obj \
              $(BUILD)/arm64_apple_ane_hw.obj

.PHONY: all test host-test cross-check static-checks clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(TEST_BIN): $(CORE_SRCS) $(UMD_SRCS) $(TEST_DIR)/test_apple_ane.c | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(UMD_SRCS) $(TEST_DIR)/test_apple_ane.c -o $@

host-test: $(TEST_BIN)
	./$(TEST_BIN)

$(BUILD)/arm64_apple_ane_soc.obj: $(CORE_DIR)/apple_ane_soc.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

$(BUILD)/arm64_apple_ane_hw.obj: $(CORE_DIR)/apple_ane_hw.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

static-checks:
	@if grep -rn "_Static_assert" $(INC_DIR) $(CORE_DIR) win $(UMD_DIR) >/dev/null 2>&1; then \
		echo "[FAIL] Bare _Static_assert found (use MSVC-safe AANE_STATIC_ASSERT)"; \
		grep -rn "_Static_assert" $(INC_DIR) $(CORE_DIR) win $(UMD_DIR); \
		exit 1; \
	fi
	@echo "[PASS] Zero bare _Static_assert check"
	@if grep -rnE "\b(float|double)\b" $(CORE_DIR) win >/dev/null 2>&1; then \
		echo "[FAIL] Forbidden FPU keyword (float/double) found in kernel source"; \
		grep -rnE "\b(float|double)\b" $(CORE_DIR) win; \
		exit 1; \
	fi
	@echo "[PASS] Zero FPU keyword check in kernel sources"
	@if grep -rnE "\b(gets|strcpy|strcat|sprintf|vsprintf)\s*\(" $(CORE_DIR) win $(UMD_DIR) >/dev/null 2>&1; then \
		echo "[FAIL] Banned unsafe C call found"; \
		grep -rnE "\b(gets|strcpy|strcat|sprintf|vsprintf)\s*\(" $(CORE_DIR) win $(UMD_DIR); \
		exit 1; \
	fi
	@echo "[PASS] Zero banned unsafe C calls check"

cross-check: $(ARM64_OBJS) static-checks
	@file $(ARM64_OBJS)
	@for obj in $(ARM64_OBJS); do \
		if $(OBJDUMP) -t "$$obj" | grep -E " (memcpy|memset|memmove|memcmp|strlen|strcmp|malloc|free|printf|sprintf|__chkstk)$$" >/dev/null; then \
			echo "[FAIL] Undefined libc symbol found in $$obj"; \
			$(OBJDUMP) -t "$$obj" | grep -E " (memcpy|memset|memmove|memcmp|strlen|strcmp|malloc|free|printf|sprintf|__chkstk)$$"; \
			exit 1; \
		fi; \
		if $(OBJDUMP) -d "$$obj" | grep -E "\t(f[a-z]+|ld1|st1|dup|movi|fmov|fmul|fadd|fsub|fdiv|scvtf|fcvtzs)\t" >/dev/null; then \
			echo "[FAIL] FPU/NEON instruction found in $$obj"; \
			exit 1; \
		fi; \
	done
	@echo "[PASS] Freestanding aarch64-pc-windows-msvc compile check (0 warnings, 0 undefined libc, 0 FPU/NEON)"

test: host-test cross-check

clean:
	rm -rf $(BUILD)
