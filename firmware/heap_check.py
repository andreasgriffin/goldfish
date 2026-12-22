# PlatformIO post-build script for the board: fails the build when the heap
# left after the static data is smaller than include/heap_budget.h promises
# (APP_HEAP_BYTES for the app, which the simulator gives it exactly, plus
# CORE_HEAP_BYTES for the Arduino core). Static data that grows past that has
# to lower APP_HEAP_BYTES, and the simulator then shows whether the app still
# fits: no more finding out on a board, as "Out of memory".
import os
import re
import subprocess

Import("env")  # noqa: F821


def budget(name):
    """The value of a #define in include/heap_budget.h: bytes, or (N * 1024)."""
    path = os.path.join(env["PROJECT_DIR"], "include", "heap_budget.h")  # noqa: F821
    m = re.search(r"^#define %s\s+\(?\s*(\d+)\s*(?:\*\s*(\d+)\s*)?\)?\s*$" % name, open(path).read(), re.M)
    if not m:
        print("Error: %s in %s isn't a number of bytes or (N * 1024)" % (name, path))
        env.Exit(1)  # noqa: F821
    return int(m.group(1)) * int(m.group(2) or 1)


def check(target, source, env):
    cc = env.subst("$CC")
    head, _, tail = cc.rpartition("gcc")   # arm-none-eabi-gcc -> arm-none-eabi-nm, wherever it lives
    nm = head + "nm" + tail
    syms = {}
    elf = env.subst("$BUILD_DIR/${PROGNAME}.elf")
    hot = {}
    required = ("platform_parallel", "haller_core1_worker", "wide_2xg")
    for line in subprocess.check_output([nm, "-C", elf], text=True).splitlines():
        parts = line.split(maxsplit=2)
        if len(parts) == 3 and parts[2] in ("end", "__HeapLimit"):
            syms[parts[2]] = int(parts[0], 16)
        if len(parts) == 3 and parts[1].lower() in ("t", "w"):
            name = parts[2]
            for kernel in required:
                if name == kernel or name.startswith((kernel + ".", kernel + "(")):
                    hot[name] = int(parts[0], 16)
    if env.subst("$PIOENV") in ("rp2350_touch_lcd_3_5", "rp2350_touch_lcd_3_5_profile"):
        # The measured heap floor rules out moving all hot kernels. These
        # three deliberately retained routines must still link into SRAM.
        missing = [k for k in required if not any(
            n == k or n.startswith((k + ".", k + "(")) for n in hot)]
        misplaced = [n for n, addr in hot.items() if not 0x20000000 <= addr < 0x20080000]
        if missing or misplaced:
            print("Error: SRAM kernels missing %s or outside SRAM %s" % (missing, misplaced))
            env.Exit(1)
        print("SRAM kernels: " + ", ".join("%s=0x%08x" % (n, addr) for n, addr in hot.items()))
    heap = syms["__HeapLimit"] - syms["end"]
    need = budget("APP_HEAP_BYTES") + budget("CORE_HEAP_BYTES")
    print("Heap: %d bytes (app %d + core %d needed, %d to spare)"
          % (heap, budget("APP_HEAP_BYTES"), budget("CORE_HEAP_BYTES"), heap - need))
    if heap < need:
        print("Error: static data leaves %d bytes of heap, %d short of include/heap_budget.h" % (heap, need - heap))
        # no image to flash by hand from the BOOT drive (the next build links again)
        for ext in ("uf2", "bin", "elf"):
            path = env.subst("$BUILD_DIR/${PROGNAME}.") + ext
            if os.path.exists(path):
                os.remove(path)
        env.Exit(1)


env.AddPostAction("buildprog", check)  # every build, also when nothing was relinked  # noqa: F821
