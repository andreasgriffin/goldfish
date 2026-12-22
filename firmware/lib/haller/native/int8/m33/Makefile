# Cortex-M33 builds of the int8 networks, run under QEMU (machine mps2-an505) with semihosting; host build of the same
# program for the reference hashes.
#   make m33 WEIGHTS=/path/int8.bin [HEAP=120K]   hw8_m33.elf   (arm-none-eabi-gcc on the PATH)
#   make host                                     hw8_m33_host  (reads weights.bin in the working directory)
#   qemu-system-arm -M mps2-an505 -nographic -semihosting-config enable=on,target=native -kernel hw8_m33.elf
# Same code generation options as the RP2350 build of the Pico SDK: Cortex-M33 with the DSP and single-precision FPU
# extensions, float ABI softfp.
ARCH = -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16
CFLAGS = -O2 -ffp-contract=off -std=c99 -Wall -Wextra -ffunction-sections -fdata-sections
HEAP ?= 120K
SRC = hw8_m33.c ../hw8.c

m33: hw8_m33.elf
hw8_m33.elf: $(SRC) m33_start.c weights.S link.ld ../hw8.h
	arm-none-eabi-gcc $(ARCH) $(CFLAGS) -DHW8_M33 -DHW8_WEIGHTS_FILE='"$(WEIGHTS)"' --specs=nano.specs \
	  --specs=rdimon.specs -nostartfiles -T link.ld -Wl,--defsym=HEAP_SIZE=$(HEAP) -Wl,--gc-sections \
	  -Wl,--print-memory-usage -o $@ $(SRC) m33_start.c weights.S

host: hw8_m33_host
hw8_m33_host: $(SRC) ../hw8.h
	$(CC) -O2 -ffp-contract=off -std=c99 -Wall -Wextra -o $@ $(SRC)

.PHONY: m33 host clean
clean:
	rm -f hw8_m33.elf hw8_m33_host
