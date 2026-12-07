# Host C11 test suite for unified-m1n1-win Windows EL2 hypervisor modules
CC ?= clang
M1N1_HV_DIR ?= /Volumes/w11-dev/m1n1/unified-m1n1-win/src/hv

CFLAGS := -std=c11 -O2 -g -Wall -Wextra -Werror -DHV_WIN_HOST_TEST -I$(M1N1_HV_DIR)

SRCS := \
	test_hv_win.c \
	$(M1N1_HV_DIR)/hv_win_agx.c \
	$(M1N1_HV_DIR)/hv_win_aop.c \
	$(M1N1_HV_DIR)/hv_win_msi.c \
	$(M1N1_HV_DIR)/hv_win_pcie.c \
	$(M1N1_HV_DIR)/hv_win_psci.c \
	$(M1N1_HV_DIR)/hv_win_tpm.c \
	$(M1N1_HV_DIR)/hv_win_vgic.c \
	$(M1N1_HV_DIR)/hv_win_vmid.c \
	$(M1N1_HV_DIR)/hv_win_vuart.c \
	$(M1N1_HV_DIR)/hv_win_xhci.c

HDRS := \
	$(M1N1_HV_DIR)/hv_win.h \
	$(M1N1_HV_DIR)/hv_win_agx.h \
	$(M1N1_HV_DIR)/hv_win_aop.h \
	$(M1N1_HV_DIR)/hv_win_msi.h \
	$(M1N1_HV_DIR)/hv_win_pcie.h \
	$(M1N1_HV_DIR)/hv_win_psci.h \
	$(M1N1_HV_DIR)/hv_win_tpm.h \
	$(M1N1_HV_DIR)/hv_win_vgic.h \
	$(M1N1_HV_DIR)/hv_win_vmid.h \
	$(M1N1_HV_DIR)/hv_win_vuart.h \
	$(M1N1_HV_DIR)/hv_win_xhci.h

TARGET := build/test_hv_win

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -rf build
