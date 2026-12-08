# Multi-SoC AppleInput Driver — Tier 1 Host Unit Tests & ARM64 Freestanding Check
CC      := clang
BUILD   := build
CORE_DIR := core
TEST_DIR := tests

CORE_SRCS := \
	$(CORE_DIR)/asi_spi_hid.c \
	$(CORE_DIR)/asi_dockchannel_mtp.c \
	$(CORE_DIR)/asi_hid_ptp.c \
	$(CORE_DIR)/asi_actuator_accel.c

HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I$(CORE_DIR)
ARM64_WIN_CFLAGS := --target=aarch64-pc-windows-msvc -ffreestanding -mgeneral-regs-only -std=c11 -Wall -Wextra -Werror -O2 -I$(CORE_DIR)

TEST_BIN := $(BUILD)/test_apple_input
ARM64_OBJS := $(patsubst $(CORE_DIR)/%.c,$(BUILD)/arm64_%.obj,$(CORE_SRCS))

.PHONY: all test host-test cross-check clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(TEST_BIN): $(CORE_SRCS) $(TEST_DIR)/test_apple_input.c | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(TEST_DIR)/test_apple_input.c -o $@

host-test: $(TEST_BIN)
	./$(TEST_BIN)

$(BUILD)/arm64_%.obj: $(CORE_DIR)/%.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

cross-check: $(ARM64_OBJS)
	@echo "[PASS] Freestanding aarch64-pc-windows-msvc compile check (0 warnings, 0 errors)"

test: host-test cross-check

clean:
	rm -rf $(BUILD)
