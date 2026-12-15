ifeq ($(origin CC),default)
CC := clang
endif
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS := -fsanitize=address,undefined

TARGET := build/evil_guest_test
SRCS := \
	evil_guest_test.c \
	../ans_firewall/hv_win_ans_firewall.c \
	../vault/hv_win_vault.c \
	../dma_wx/hv_win_dma_wx.c

HDRS := \
	../ans_firewall/hv_win_ans_firewall.h \
	../vault/hv_win_vault.h \
	../dma_wx/hv_win_dma_wx.h

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
