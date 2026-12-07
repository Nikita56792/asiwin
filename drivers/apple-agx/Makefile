# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host Tier 1 unit tests, XDR blit benchmark, and ARM64 Windows freestanding cross-check

ifeq ($(origin CC),default)
CC := clang
endif
BUILD_DIR      := build
CORE_SRCS      := core/agx_edid.c core/agx_hw_profile.c core/agx_power_governor.c core/agx_uat_packer.c core/dcp_color_blit.c
RENDER3D_SRCS  := render3d/agx_fw_queue.c render3d/agx_directflip.c render3d/agx_shader_abi.c render3d/agx_wddm_sched.c render3d/agx_drm_bridge.c
UMD_SRCS       := umd/agx_dwm_shaders.c umd/agx_d3d12_umd.c
TEST_SRC       := tests/test_apple_agx.c
TEST_3D_SRC    := tests/test_apple_agx_3d.c

COMMON_FLAGS   := -std=c11 -Wall -Wextra -Werror -O2 -Icore -Irender3d -Iumd
ASAN_FLAGS     := $(COMMON_FLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer
CROSS_FLAGS      := --target=aarch64-pc-windows-msvc -D_KERNEL_MODE=1 -ffreestanding -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion -O2 -Icore -Irender3d -Iumd
CROSS_KERN_FLAGS := $(CROSS_FLAGS) -mgeneral-regs-only

TEST_BIN       := $(BUILD_DIR)/test_apple_agx
TEST_3D_BIN    := $(BUILD_DIR)/test_apple_agx_3d
BENCH_BIN      := $(BUILD_DIR)/bench_apple_agx
CROSS_CORE     := $(patsubst core/%.c,$(BUILD_DIR)/win_arm64_core_%.obj,$(CORE_SRCS))
CROSS_RENDER3D := $(patsubst render3d/%.c,$(BUILD_DIR)/win_arm64_render3d_%.obj,$(RENDER3D_SRCS))
CROSS_UMD      := $(patsubst umd/%.c,$(BUILD_DIR)/win_arm64_umd_%.obj,$(UMD_SRCS))
CROSS_OBJS     := $(CROSS_CORE) $(CROSS_RENDER3D) $(CROSS_UMD)

.PHONY: all test bench cross-check clean

all: test

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(TEST_BIN): $(CORE_SRCS) $(TEST_SRC) | $(BUILD_DIR)
	$(CC) $(ASAN_FLAGS) $(CORE_SRCS) $(TEST_SRC) -o $@

$(TEST_3D_BIN): $(CORE_SRCS) $(RENDER3D_SRCS) $(UMD_SRCS) $(TEST_3D_SRC) | $(BUILD_DIR)
	$(CC) $(ASAN_FLAGS) $(CORE_SRCS) $(RENDER3D_SRCS) $(UMD_SRCS) $(TEST_3D_SRC) -o $@

$(BENCH_BIN): $(CORE_SRCS) $(TEST_SRC) | $(BUILD_DIR)
	$(CC) $(COMMON_FLAGS) $(CORE_SRCS) $(TEST_SRC) -o $@

$(BUILD_DIR)/win_arm64_core_%.obj: core/%.c | $(BUILD_DIR)
	$(CC) $(CROSS_KERN_FLAGS) -c $< -o $@

$(BUILD_DIR)/win_arm64_render3d_%.obj: render3d/%.c | $(BUILD_DIR)
	$(CC) $(CROSS_KERN_FLAGS) -c $< -o $@

$(BUILD_DIR)/win_arm64_umd_%.obj: umd/%.c | $(BUILD_DIR)
	$(CC) $(CROSS_FLAGS) -c $< -o $@

cross-check: $(CROSS_OBJS)
	@echo "[CROSS-CHECK] core/*.c, render3d/*.c, and umd/*.c compiled cleanly for aarch64-pc-windows-msvc (-ffreestanding -Wpedantic -Wshadow -Wsign-conversion)"

test: $(TEST_BIN) $(TEST_3D_BIN) cross-check
	./$(TEST_BIN)
	./$(TEST_3D_BIN)

bench: $(BENCH_BIN)
	./$(BENCH_BIN)

clean:
	rm -rf $(BUILD_DIR)
