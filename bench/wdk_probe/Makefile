# Tier 1 macOS -> Windows 11 ARM64 Kernel Driver (.sys) PE32+ Cross-Compile Probe
# Uses Homebrew LLVM clang + lld-link (no WDK headers needed for freestanding probe)

LLVM_BIN ?= /opt/homebrew/opt/llvm/bin
CLANG    ?= $(LLVM_BIN)/clang
LLD_LINK ?= $(shell command -v lld-link 2>/dev/null || echo /opt/homebrew/bin/lld-link)
PYTHON   ?= $(shell [ -x ../../.venv/bin/python3 ] && echo ../../.venv/bin/python3 || command -v python3)

BUILD_DIR := build
OBJ       := $(BUILD_DIR)/driver_probe.obj
SYS       := $(BUILD_DIR)/wdk_probe.sys

CFLAGS := --target=aarch64-pc-windows-msvc \
          -ffreestanding \
          -fno-stack-protector \
          -mno-stack-arg-probe \
          -O2 \
          -Wall -Wextra -Werror

LDFLAGS := /DRIVER \
           /SUBSYSTEM:NATIVE \
           /MACHINE:ARM64 \
           /ENTRY:DriverEntry \
           /NODEFAULTLIB \
           /DYNAMICBASE \
           /NXCOMPAT \
           /OPT:REF \
           /OPT:ICF \
           /RELEASE

.PHONY: all clean verify

all: $(SYS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(OBJ): driver_probe.c | $(BUILD_DIR)
	$(CLANG) $(CFLAGS) -c $< -o $@

$(SYS): $(OBJ)
	$(LLD_LINK) $(LDFLAGS) /OUT:$@ $<

verify: $(SYS)
	$(PYTHON) verify_pe_arm64.py $(SYS)

clean:
	rm -rf $(BUILD_DIR)
