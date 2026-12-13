# Native Windows 11 ARM64 Keyboard Backlight Tray Slider & OSD (AsiKbdBacklight.exe)
# Cross-compiles cleanly on macOS using llvm-mingw (aarch64-w64-mingw32).

LLVM_MINGW ?= /Volumes/w11-dev/borealis-build/toolchains/llvm-mingw
CC         := $(LLVM_MINGW)/bin/aarch64-w64-mingw32-clang
WINDRES    := $(LLVM_MINGW)/bin/aarch64-w64-mingw32-windres
STRIP      := $(LLVM_MINGW)/bin/aarch64-w64-mingw32-strip
OBJDUMP    := $(LLVM_MINGW)/bin/aarch64-w64-mingw32-objdump

TARGET     := AsiKbdBacklight.exe
RES_OBJ    := AsiKbdBacklight.res
STAGE_DIR  := /Volumes/w11-dev/runs/m4-agents/final

CFLAGS     := -std=c11 -O2 -Wall -Wextra -Werror -municode -mwindows \
              -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN
LDFLAGS    := -mwindows -municode -Wl,--gc-sections
LIBS       := -luser32 -lgdi32 -lshell32 -lcomctl32

.PHONY: all stage verify clean

all: $(TARGET)

$(RES_OBJ): AsiKbdBacklight.rc AsiKbdBacklight.manifest
	$(WINDRES) -i AsiKbdBacklight.rc -O coff -o $@

$(TARGET): AsiKbdBacklight.c $(RES_OBJ)
	$(CC) $(CFLAGS) AsiKbdBacklight.c $(RES_OBJ) -o $@ $(LDFLAGS) $(LIBS)
	$(STRIP) --strip-unneeded $@

stage: $(TARGET)
	@mkdir -p $(STAGE_DIR)
	cp $(TARGET) $(STAGE_DIR)/$(TARGET)
	@echo "[STAGED] $(STAGE_DIR)/$(TARGET)"

verify: $(TARGET)
	file $(TARGET)
	shasum -a 256 $(TARGET)
	$(OBJDUMP) -p $(TARGET) | grep "DLL Name"

clean:
	rm -f $(TARGET) $(RES_OBJ)
