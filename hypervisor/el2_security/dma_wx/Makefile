ifeq ($(origin CC),default)
CC := clang
endif
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS := -fsanitize=address,undefined

TARGET := build/test_dma_wx
SRCS := test_dma_wx.c hv_win_dma_wx.c
HDRS := hv_win_dma_wx.h

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
