# Host C11 ASan+UBSan verification suite for Wave 12 Phase 2 fTPM BitLocker & HMAC-DRBG
CC ?= clang
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
          -fno-omit-frame-pointer -DHV_WIN_HOST_TEST

SRCS := test_ftpm_bitlocker.c hv_win_drbg.c hv_win_tpm_bitlocker.c
HDRS := hv_win_drbg.h hv_win_tpm_bitlocker.h
TARGET := build/test_ftpm_bitlocker

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
