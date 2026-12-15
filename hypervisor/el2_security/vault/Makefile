ifeq ($(origin CC),default)
CC := clang
endif
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS := -fsanitize=address,undefined

TARGET := build/test_vault
SRCS := test_vault.c hv_win_vault.c
HDRS := hv_win_vault.h

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
