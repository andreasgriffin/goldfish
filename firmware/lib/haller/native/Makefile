# The engine Haller in C (haller.h), loaded through ctypes by seedsigner.helpers.haller. SeedSigner OS
# cross-compiles it with the image.
#   make                 libhaller.so, the library of SeedSigner
#   make tools           libhaller_tools.so: the same sources and tools/ (benches, tests); never shipped
# On a Raspberry Pi Zero:  make CFLAGS_ARCH="-mcpu=arm1176jzf-s -mfpu=vfp -mfloat-abi=hard"
# Portable C instead of the ARM SMLAD instruction or the x86 vector code:  add -DHW_GENERIC to CFLAGS_ARCH
# On x86 the vector code uses SSE2; AVX2 as well with CFLAGS_ARCH=-mavx2 (same outputs, bit for bit)
CFLAGS = -O3 -funroll-loops -ffp-contract=off -std=c99 -Wall -Wextra -fPIC $(CFLAGS_ARCH)

MATH_SOURCES = hw_math.c hw_exp.c hw_log.c hw_hypot.c hw_atan2.c hw_sin.c hw_cos.c
SOURCES = haller.c handwriting.c harness.c hw_read.c hw_search.c hw_maps.c hw_layout.c hw_numbers.c hw_find.c hw_words.c \
	hw_reading.c hw_bip39.c hw_verify.c hw_seed.c hw_settings_default.c $(MATH_SOURCES) $(EXTRA_SOURCES)
HEADERS = haller.h haller_internal.h handwriting.h harness.h hw_base.h hw_read.h hw_settings.h hw_math.h hw_u128.h \
	hw_tint.h
TOOLS = tools/haller_tools.c

libhaller.so: $(SOURCES) $(HEADERS)
	$(CC) $(CFLAGS) -shared -o $@ $(SOURCES) -lm

.PHONY: tools
tools: libhaller_tools.so
libhaller_tools.so: $(SOURCES) $(HEADERS) $(TOOLS)
	$(CC) $(CFLAGS) -shared -o $@ $(SOURCES) $(TOOLS) -lm

# bench build with the int8 networks (int8/hw8.h) in place of the engine's (tests only, never shipped):
#   make tools CFLAGS_ARCH=-DHW8_BENCH EXTRA_SOURCES="int8/hw8.c int8/hw8_bench.c"
# a variant of the tools library with other sizes of the parts of the memory of a reading (tests):
#   make variant NAME=small_memo SIZES="-DMEMO_BYTES=655360"  -> libhaller_tools_small_memo.so
.PHONY: variant
variant: $(SOURCES) $(HEADERS) $(TOOLS)
	$(CC) $(CFLAGS) $(SIZES) -shared -o libhaller_tools_$(NAME).so $(SOURCES) $(TOOLS) -lm

.PHONY: clean
clean:
	rm -f libhaller.so libhaller_tools*.so fuzz/fuzz_*_run $(addprefix fuzz/fuzz_,$(FUZZ_TARGETS))

# Fuzzing of the engine under AddressSanitizer and UBSan (float-to-int overflows included, any error stops the run):
#   make fuzz-gcc  -> fuzz/fuzz_<target>_run N : N pseudo-random inputs (gcc, no libFuzzer)
#   make fuzz      -> fuzz/fuzz_<target> [libFuzzer options] (clang with libFuzzer; CLANG=clang-19 to choose it)
FUZZ_TARGETS = word reader crop ink analysis box detector line search haller model
FUZZ_SOURCES = fuzz/fuzz.c tools/hw_inject.c $(SOURCES)
SANITIZE = -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all -fno-omit-frame-pointer
FUZZ_FLAGS = -O1 -g -ffp-contract=off -std=gnu99 -Wall -Wextra -DHW_GENERIC $(SANITIZE)
CLANG ?= clang
upper = $(shell echo $(1) | tr a-z A-Z)

# each target is rebuilt only when a source changed
.PHONY: fuzz-gcc fuzz
fuzz-gcc: $(addprefix fuzz/fuzz_,$(addsuffix _run,$(FUZZ_TARGETS)))
fuzz: $(addprefix fuzz/fuzz_,$(FUZZ_TARGETS))
fuzz/fuzz_%_run: $(FUZZ_SOURCES) $(HEADERS) tools/hw_inject.h
	gcc $(FUZZ_FLAGS) -DHW_FUZZ_$(call upper,$*) -DHW_FUZZ_STANDALONE -o $@ $(FUZZ_SOURCES) -lm
fuzz/fuzz_%: $(FUZZ_SOURCES) $(HEADERS) tools/hw_inject.h
	$(CLANG) $(FUZZ_FLAGS) -fsanitize=fuzzer -DHW_FUZZ_$(call upper,$*) -o $@ $(FUZZ_SOURCES) -lm
