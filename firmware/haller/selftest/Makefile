# Self test of the int8 Haller-2 networks (selftest.h), run from firmware/haller/selftest.
#   make host       build/selftest_host WEIGHTS [H W [split]]   (cc)
#   make engine     build/hw8_selftest: the engine's own self test, same pictures, same hashes
#   make m33        build/selftest_m33.elf for a Cortex-M33 under QEMU (arm-none-eabi-gcc with newlib-nano and rdimon)
# run_qemu.sh builds and runs the M33 program and compares its hashes with expected.txt. Weights: ../weights.py.
NATIVE = ../../lib/haller/native/int8
WEIGHTS ?= ../../.pio/haller/haller-2-board.bin
OUT ?= build
CFLAGS = -O2 -ffp-contract=off -std=c99 -Wall -Wextra -DHW8_GROUP=2 -I$(NATIVE)
# code generation of the RP2350 build: Cortex-M33 with the DSP and single-precision FPU extensions, float ABI softfp
ARCH = -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16

host: $(OUT)/selftest_host
$(OUT)/selftest_host: host.c selftest.c selftest.h $(NATIVE)/hw8.c $(NATIVE)/hw8.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ host.c selftest.c $(NATIVE)/hw8.c

engine: $(OUT)/hw8_selftest
$(OUT)/hw8_selftest: $(NATIVE)/hw8.c $(NATIVE)/hw8_selftest.c $(NATIVE)/hw8.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $(NATIVE)/hw8.c $(NATIVE)/hw8_selftest.c

m33: $(OUT)/selftest_m33.elf
$(OUT)/selftest_m33.elf: m33_main.c selftest.c selftest.h ../../src/haller_selftest/weights.S $(NATIVE)/hw8.c $(NATIVE)/hw8.h \
		$(NATIVE)/m33/m33_start.c $(NATIVE)/m33/link.ld $(WEIGHTS)
	mkdir -p $(OUT)
	arm-none-eabi-gcc $(ARCH) $(CFLAGS) -ffunction-sections -fdata-sections -DHW8_M33 \
	  -DHW8_WEIGHTS_FILE='"$(abspath $(WEIGHTS))"' --specs=nano.specs --specs=rdimon.specs -nostartfiles \
	  -T $(NATIVE)/m33/link.ld -Wl,--defsym=HEAP_SIZE=16K -Wl,--gc-sections -Wl,--print-memory-usage \
	  -o $@ m33_main.c selftest.c $(NATIVE)/hw8.c $(NATIVE)/m33/m33_start.c ../../src/haller_selftest/weights.S

.PHONY: host engine m33 clean
clean:
	rm -rf $(OUT)
