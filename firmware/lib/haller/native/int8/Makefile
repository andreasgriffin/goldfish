# int8 Haller-2 networks for microcontrollers (hw8.h). Host builds for tests and benches; the RP2350 build is in pico/.
#   make            libhw8.so: hw8.c and the host entry points (hw8_host.c), for hw8_ref.py check
#   make selftest   hw8_selftest_host: hashes of every output bit on fixed pseudo-random inputs; a build for another
#                   target (32-bit ARM with the DSP instructions, the RP2350 program of pico/) must print the same hashes
CFLAGS = -O3 -ffp-contract=off -std=c99 -Wall -Wextra -fPIC $(CFLAGS_ARCH)

libhw8.so: hw8.c hw8_host.c hw8.h
	$(CC) $(CFLAGS) -shared -o $@ hw8.c hw8_host.c

selftest: hw8_selftest_host
hw8_selftest_host: hw8.c hw8_selftest.c hw8.h
	$(CC) $(CFLAGS) -o $@ hw8.c hw8_selftest.c

.PHONY: clean selftest
clean:
	rm -f libhw8.so hw8_selftest_*
