# SPDX-License-Identifier: MIT
# Dynamic Multi-SoC ACPI Table Generator & DSDT ASL Builder

CC         = clang
IASL       = iasl
PYTHON     = python3

CFLAGS     := -std=c11 -Wall -Wextra -Werror -Iinclude -Isrc -O2
FREESTAND  := $(CFLAGS) -ffreestanding

LIB_SRCS   := src/common.c src/madt.c src/pptt.c src/gtdt.c src/fadt.c \
              src/mcfg.c src/dbg2.c src/spcr.c src/tpm2.c src/profiles.c src/dsdt_gen.c
HEADERS    := include/asi_acpi.h src/internal.h

BUILD      := build
LIB_OBJS   := $(patsubst src/%.c,$(BUILD)/obj/%.o,$(LIB_SRCS))
CLI_BIN    := $(BUILD)/asi-acpigen
TEST_BIN   := $(BUILD)/test_asi_acpi

PROFILES   := t6041-16c t6041-14c t6040-14c t6040-12c t8132-10c t8112-8c t6021-12c t8103-8c qemu-m4max

.PHONY: all lib test emit clean

all: $(CLI_BIN)

$(BUILD)/obj/%.o: src/%.c $(HEADERS)
	@mkdir -p $(BUILD)/obj
	$(CC) $(FREESTAND) -c $< -o $@

lib: $(LIB_OBJS)

$(CLI_BIN): $(LIB_OBJS) src/main.c $(HEADERS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LIB_OBJS) src/main.c -o $@

$(TEST_BIN): $(LIB_OBJS) tests/test_asi_acpi.c $(HEADERS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LIB_OBJS) tests/test_asi_acpi.c -o $@

emit: $(CLI_BIN)
	@set -e; \
	for p in $(PROFILES); do \
		mkdir -p $(BUILD)/out/$$p; \
		./$(CLI_BIN) emit -p $$p -d $(BUILD)/out/$$p; \
		$(IASL) -ve -p $(BUILD)/out/$$p/DSDT $(BUILD)/out/$$p/DSDT.asl >/dev/null; \
	done

test: $(TEST_BIN) $(CLI_BIN)
	@set -e; \
	echo "=== Running freestanding C11 unit tests ==="; \
	./$(TEST_BIN); \
	echo "=== Listing supported SoC profiles ==="; \
	./$(CLI_BIN) list; \
	for p in $(PROFILES); do \
		mkdir -p $(BUILD)/out/$$p; \
		./$(CLI_BIN) emit -p $$p -d $(BUILD)/out/$$p >/dev/null; \
		$(PYTHON) tests/verify_acpi.py --profile $$p --dir $(BUILD)/out/$$p --quiet; \
	done; \
	echo "=== Verifying CLI override modes (NTASP timers, HVC/SMC, TPM2, CAM0, MED0, ANE0, S0ix, DP Alt-Mode) ==="; \
	mkdir -p $(BUILD)/out/override $(BUILD)/out/override-tpm $(BUILD)/out/override-s0ix-t8112 $(BUILD)/out/override-s0ix-t6041 $(BUILD)/out/override-s0ix-t6040 $(BUILD)/out/override-s0ix-t8132 $(BUILD)/out/override-atc0-unsafe $(BUILD)/out/override-vuart $(BUILD)/out/override-wave32-t8112; \
	./$(CLI_BIN) gtdt -p t6041-16c --timers ntasp -o $(BUILD)/out/override/GTDT.acpi; \
	./$(CLI_BIN) fadt -p t6041-16c --psci hvc -o $(BUILD)/out/override/FADT.acpi; \
	./$(CLI_BIN) emit -p t8112-8c --enable-tpm --enable-cam -d $(BUILD)/out/override-tpm >/dev/null; \
	./$(CLI_BIN) emit -p t8112-8c --enable-cam --enable-media --enable-ane -d $(BUILD)/out/override-wave32-t8112 >/dev/null; \
	./$(CLI_BIN) emit -p t8112-8c --enable-s0ix --enable-cppc --enable-dp-altmode -d $(BUILD)/out/override-s0ix-t8112 >/dev/null; \
	./$(CLI_BIN) emit -p t6041-16c --enable-s0ix --enable-cppc --enable-cam --enable-media --enable-ane --enable-dp-altmode -d $(BUILD)/out/override-s0ix-t6041 >/dev/null; \
	./$(CLI_BIN) emit -p t6040-14c --enable-s0ix --enable-cppc --enable-cam --enable-media --enable-ane --enable-dp-altmode -d $(BUILD)/out/override-s0ix-t6040 >/dev/null; \
	./$(CLI_BIN) emit -p t8132-10c --enable-s0ix --enable-cppc --enable-cam --enable-media --enable-ane --enable-dp-altmode -d $(BUILD)/out/override-s0ix-t8132 >/dev/null; \
	./$(CLI_BIN) emit -p t8112-8c --enable-dp-altmode --enable-atc0-unsafe -d $(BUILD)/out/override-atc0-unsafe >/dev/null; \
	./$(CLI_BIN) emit -p t8112-8c --enable-vuart -d $(BUILD)/out/override-vuart >/dev/null; \
	$(PYTHON) -c 'import struct; d=open("$(BUILD)/out/override/GTDT.acpi","rb").read(); assert sum(d)&0xff==0 and struct.unpack_from("<I",d,56)[0]==17 and struct.unpack_from("<I",d,64)[0]==18'; \
	$(PYTHON) -c 'import struct; d=open("$(BUILD)/out/override/FADT.acpi","rb").read(); assert sum(d)&0xff==0 and struct.unpack_from("<H",d,129)[0]==3'; \
	$(PYTHON) -c 'import struct; d=open("$(BUILD)/out/override-tpm/TPM2.acpi","rb").read(); assert d[:4]==b"TPM2" and len(d)==64 and d[8]==4 and (sum(d)&0xff)==0 and struct.unpack_from("<HHQI",d,36)==(0,0,0xF4000040,7) and d[52:64]==bytes(12)'; \
	$(PYTHON) -c 'import struct; s=open("$(BUILD)/out/override-vuart/SPCR.acpi","rb").read(); d=open("$(BUILD)/out/override-vuart/DBG2.acpi","rb").read(); assert s[:4]==b"SPCR" and len(s)==80 and s[8]==2 and (sum(s)&0xff)==0 and s[36]==3 and struct.unpack_from("<Q",s,44)[0]==0xF400C000 and struct.unpack_from("<I",s,54)[0]==717 and struct.unpack_from("<HH",s,64)==(0xFFFF,0xFFFF); assert d[:4]==b"DBG2" and (sum(d)&0xff)==0 and struct.unpack_from("<H",d,58)[0]==3 and struct.unpack_from("<Q",d,70)[0]==0xF400C000'; \
	$(IASL) -ve -p $(BUILD)/out/override-tpm/DSDT $(BUILD)/out/override-tpm/DSDT.asl >/dev/null; \
	$(PYTHON) tests/verify_acpi.py --profile t8112-8c --dir $(BUILD)/out/override-wave32-t8112 --expect-cam --expect-media --expect-ane --quiet; \
	$(PYTHON) tests/verify_acpi.py --profile t8112-8c --dir $(BUILD)/out/override-s0ix-t8112 --expect-s0ix --expect-cppc --expect-dp-altmode --quiet; \
	$(PYTHON) tests/verify_acpi.py --profile t6041-16c --dir $(BUILD)/out/override-s0ix-t6041 --expect-s0ix --expect-cppc --expect-cam --expect-media --expect-ane --expect-dp-altmode --quiet; \
	$(PYTHON) tests/verify_acpi.py --profile t6040-14c --dir $(BUILD)/out/override-s0ix-t6040 --expect-s0ix --expect-cppc --expect-cam --expect-media --expect-ane --expect-dp-altmode --quiet; \
	$(PYTHON) tests/verify_acpi.py --profile t8132-10c --dir $(BUILD)/out/override-s0ix-t8132 --expect-s0ix --expect-cppc --expect-cam --expect-media --expect-ane --expect-dp-altmode --quiet; \
	$(PYTHON) tests/verify_acpi.py --profile t8112-8c --dir $(BUILD)/out/override-atc0-unsafe --expect-dp-altmode --expect-atc0-unsafe --quiet; \
	echo "ALL TESTS PASSED (9/9 profiles + C unit tests + CLI overrides)"

clean:
	rm -rf $(BUILD)
