# SPDX-License-Identifier: MIT
# Host ASan+UBSan unit tests (including real AppleAgx.sys agx_drm_bridge ABI integration),
# Windows ARM64 cross-compile check, and manifest/script validation

ifeq ($(origin CC),default)
CC := clang
endif

BUILD_DIR   := build
KMD_ROOT    := ../apple-agx
WINSYS_SRCS := winsys/agx_device_win32.c
ICD_SRCS    := icd/apple_agx_vk_icd.c
KMD_BRIDGE_SRCS := $(KMD_ROOT)/core/agx_hw_profile.c \
                   $(KMD_ROOT)/core/agx_power_governor.c \
                   $(KMD_ROOT)/core/agx_uat_packer.c \
                   $(KMD_ROOT)/render3d/agx_fw_queue.c \
                   $(KMD_ROOT)/render3d/agx_drm_bridge.c
TEST_SRC    := tests/test_apple_agx_vk.c

INC_FLAGS    := -Iwinsys -Iicd -I$(KMD_ROOT)/core -I$(KMD_ROOT)/render3d
COMMON_FLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion -O2 $(INC_FLAGS)
ASAN_FLAGS   := $(COMMON_FLAGS) -pthread -fsanitize=address,undefined -fno-omit-frame-pointer
CROSS_FLAGS  := --target=aarch64-pc-windows-msvc -ffreestanding -DAGX_VK_FREESTANDING_CROSS=1 \
                -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wsign-conversion -O2 $(INC_FLAGS)

TEST_BIN     := $(BUILD_DIR)/test_apple_agx_vk
CROSS_OBJS   := $(BUILD_DIR)/win_arm64_agx_device_win32.obj \
                $(BUILD_DIR)/win_arm64_apple_agx_vk_icd.obj

HDR_DEPS     := $(KMD_ROOT)/render3d/agx_drm_uapi.h \
                winsys/asahi_drm_win32_uapi.h \
                winsys/agx_device_win32.h \
                icd/apple_agx_vk_icd.h

.PHONY: all test cross-check validate-assets clean

all: test

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(TEST_BIN): $(WINSYS_SRCS) $(ICD_SRCS) $(KMD_BRIDGE_SRCS) $(TEST_SRC) $(HDR_DEPS) | $(BUILD_DIR)
	$(CC) $(ASAN_FLAGS) $(WINSYS_SRCS) $(ICD_SRCS) $(KMD_BRIDGE_SRCS) $(TEST_SRC) -o $@

$(BUILD_DIR)/win_arm64_agx_device_win32.obj: winsys/agx_device_win32.c $(HDR_DEPS) | $(BUILD_DIR)
	$(CC) $(CROSS_FLAGS) -c $< -o $@

$(BUILD_DIR)/win_arm64_apple_agx_vk_icd.obj: icd/apple_agx_vk_icd.c $(HDR_DEPS) | $(BUILD_DIR)
	$(CC) $(CROSS_FLAGS) -c $< -o $@

cross-check: $(CROSS_OBJS)
	@echo "[CROSS-CHECK] agx_device_win32.c and apple_agx_vk_icd.c compiled cleanly for aarch64-pc-windows-msvc (-Wall -Wextra -Werror -Wpedantic)"

validate-assets:
	python3 -m json.tool icd/apple_agx_icd.json > /dev/null
	PYTHONDONTWRITEBYTECODE=1 python3 -m py_compile scripts/build_mesa_honeykrisp_win.py
	PYTHONDONTWRITEBYTECODE=1 python3 scripts/build_mesa_honeykrisp_win.py --dry-run > /dev/null
	@echo "[ASSETS] apple_agx_icd.json and build_mesa_honeykrisp_win.py validated cleanly"

test: $(TEST_BIN) cross-check validate-assets
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD_DIR)
