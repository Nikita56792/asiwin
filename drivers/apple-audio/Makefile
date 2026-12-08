# Multi-SoC AppleAudio Driver — Tier 1 Host Tests & ARM64 Freestanding Check
CC       := clang
BUILD    := build
CORE_DIR := core
TEST_DIR := tests

CORE_SRCS := \
	$(CORE_DIR)/apple_admac.c \
	$(CORE_DIR)/apple_audio_iop.c \
	$(CORE_DIR)/apple_mca.c \
	$(CORE_DIR)/apple_codecs.c \
	$(CORE_DIR)/apple_speaker_dsp.c

HOST_CFLAGS      := -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I$(CORE_DIR)
ARM64_WIN_CFLAGS := --target=aarch64-pc-windows-msvc -ffreestanding -fno-builtin -mgeneral-regs-only -std=c11 -Wall -Wextra -Werror -O2 -I$(CORE_DIR)

TEST_BIN   := $(BUILD)/test_apple_audio
ARM64_OBJS := $(patsubst $(CORE_DIR)/%.c,$(BUILD)/arm64_%.obj,$(CORE_SRCS))

.PHONY: all test host-test cross-check clean

all: test

$(BUILD):
	@mkdir -p $(BUILD)

$(TEST_BIN): $(CORE_SRCS) $(TEST_DIR)/test_apple_audio.c | $(BUILD)
	$(CC) $(HOST_CFLAGS) $(CORE_SRCS) $(TEST_DIR)/test_apple_audio.c -lm -o $@

host-test: $(TEST_BIN)
	./$(TEST_BIN)

$(BUILD)/arm64_%.obj: $(CORE_DIR)/%.c | $(BUILD)
	$(CC) $(ARM64_WIN_CFLAGS) -c $< -o $@

cross-check: $(ARM64_OBJS)
	@file $(ARM64_OBJS)
	@echo "[PASS] Freestanding aarch64-pc-windows-msvc compile check (0 warnings, 0 errors)"

test: host-test cross-check

clean:
	rm -rf $(BUILD)
