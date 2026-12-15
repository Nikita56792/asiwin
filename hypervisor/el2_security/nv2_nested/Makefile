# AsiWin Wave 13 — Apple M4 FEAT_NV2 Nested Hyper-V / VBS / HVCI / WSL2 Test Suite
ifeq ($(origin CC),default)
CC := clang
endif

CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
LDFLAGS := -fsanitize=address,undefined

CORE_SRCS := \
	hv_win_nv2_state.c \
	hv_win_nv2_s2.c \
	hv_win_nv2_gic_timer.c

CORE_HDRS := \
	hv_win_nv2_state.h \
	hv_win_nv2_s2.h \
	hv_win_nv2_gic_timer.h

TEST_SRCS := test_nv2_nested.c $(CORE_SRCS)
TARGET := build/test_nv2_nested

.PHONY: all test freestanding-check clean

all: $(TARGET)

$(TARGET): $(TEST_SRCS) $(CORE_HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(TEST_SRCS) $(LDFLAGS)

test: $(TARGET)
	./$(TARGET)

freestanding-check: $(CORE_SRCS) $(CORE_HDRS)
	@mkdir -p build/fs
	@for src in $(CORE_SRCS); do \
		$(CC) -std=c11 -ffreestanding -mgeneral-regs-only -O2 -Wall -Wextra -Werror -c $$src -o build/fs/$$src.o || exit 1; \
	done
	@echo "[PASS] Freestanding -mgeneral-regs-only EL2 check passed for all core NV2 modules."

clean:
	rm -rf build
