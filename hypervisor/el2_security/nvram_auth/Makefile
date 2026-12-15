# Host C11 ASan+UBSan verification suite for Wave 12 Phase 2 EL2 Auth NVRAM (HVC 0xC6000040)
CC ?= clang
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
          -fno-omit-frame-pointer -DHV_WIN_HOST_TEST

SRCS := test_nvram_auth.c hv_win_nvram_auth.c
HDRS := hv_win_nvram_auth.h
TARGET := build/test_nvram_auth

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
