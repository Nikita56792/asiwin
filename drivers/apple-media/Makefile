# AppleMedia (AVD / AVE2 / AJP / APR) — Host ASan/UBSan Tests & ARM64 Freestanding Check
CC       := clang
OBJDUMP  := $(shell command -v llvm-objdump || command -v objdump)
BUILD    := build
CORE_DIR := core
MFT_DIR  := mft
INC_DIR  := include
TEST_DIR := tests

CORE_SRCS := \
	$(CORE_DIR)/apple_media_soc.c \
	$(CORE_DIR)/apple_avd.c \
	$(CORE_DIR)/apple_ave.c \
	$(CORE_DIR)/apple_apr.c

MFT_SRCS := \
	$(MFT_DIR)/apple_media_mft_core.c

MFT_COM_SRCS := \
	$(MFT_DIR)/apple_media_mft_com.c

ALL_FREESTANDING_SRCS := $(CORE_SRCS) $(MFT_SRCS)

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion \
               -O1 -g -fsanitize=address,undefined \
               -I$(INC_DIR) -I$(CORE_DIR) -I$(MFT_DIR)

ARM64_WIN_CFLAGS := --target=aarch64-pc-windows-msvc -ffreestanding -fno-builtin \
                    -mgeneral-regs-only -std=c11 \
                    -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion \
                    -O2 -I$(INC_DIR) -I$(CORE_DIR) -I$(MFT_DIR)

TEST_BIN   := $(BUILD)/test_apple_media
ARM64_OBJS := $(BUILD)/arm64_apple_media_soc.obj \
              $(BUILD)/arm64_apple_avd.obj \
              $(BUILD)/arm64_apple_ave.obj \
              $(BUILD)/arm64_apple_apr.obj \
              $(BUILD)/arm64_apple_media_mft_core.obj

.PHONY: all test host-test cross-check static-checks clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(TEST_BIN): $(ALL_FREESTANDING_SRCS) $(MFT_COM_SRCS) $(TEST_DIR)/test_apple_media.c | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(ALL_FREESTANDING_SRCS) $(MFT_COM_SRCS) $(TEST_DIR)/test_apple_media.c -o $@

host-test: $(TEST_BIN)
	./$(TEST_BIN)

$(BUILD)/arm64_apple_media_soc.obj: $(CORE_DIR)/apple_media_soc.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

$(BUILD)/arm64_apple_avd.obj: $(CORE_DIR)/apple_avd.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

$(BUILD)/arm64_apple_ave.obj: $(CORE_DIR)/apple_ave.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

$(BUILD)/arm64_apple_apr.obj: $(CORE_DIR)/apple_apr.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

$(BUILD)/arm64_apple_media_mft_core.obj: $(MFT_DIR)/apple_media_mft_core.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

static-checks:
	@if grep -rn "_Static_assert" $(INC_DIR) $(CORE_DIR) $(MFT_DIR) win >/dev/null 2>&1; then \
		echo "[FAIL] Bare _Static_assert found (use MSVC-safe AMED_STATIC_ASSERT)"; \
		grep -rn "_Static_assert" $(INC_DIR) $(CORE_DIR) $(MFT_DIR) win; \
		exit 1; \
	fi
	@echo "[PASS] Zero bare _Static_assert check"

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
	@echo "[PASS] Freestanding aarch64-pc-windows-msvc compile check (0 warnings, 0 undefined libc, 0 FPU)"

test: host-test cross-check

clean:
	rm -rf $(BUILD)
