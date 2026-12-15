ifeq ($(origin CC),default)
CC := clang
endif
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS := -fsanitize=address,undefined

TARGET := build/test_ans_firewall
SRCS := test_ans_firewall.c hv_win_ans_firewall.c
HDRS := hv_win_ans_firewall.h

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
