# Host C11 ASan+UBSan verification suite for Wave 12 Phase 3 Blackbox RAMOOPS & Ed25519 A/B Rollback
CC ?= clang
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
          -fno-omit-frame-pointer -DHV_WIN_HOST_TEST

SRCS := test_blackbox_ab.c hv_win_blackbox_ab.c
HDRS := hv_win_blackbox_ab.h
TARGET := build/test_blackbox_ab

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
