# PlatformIO pre-script of the envs haller_selftest, sim_haller and rp2350_haller: makes the board weights
# (haller/weights.py: download from the haller-2 release, hash checks, conversion) and gives their paths to weights.S
# (HW8_WEIGHTS_FILE, the 8-bit networks; HALLER_MODEL_FILE, the release's blob); for the self test, puts the hot
# kernels in SRAM.
# weights.py needs numpy: run by the first of PlatformIO's Python, python3 or `uv run --with numpy` that has it.
import shutil
import subprocess
import sys
from pathlib import Path

Import("env")  # noqa: F821  (SCons)

firmware = Path(env.subst("$PROJECT_DIR"))  # noqa: F821
script, out = firmware / "haller" / "weights.py", firmware / ".pio" / "haller"
candidates = [[sys.executable], ["python3"]] + ([["uv", "run", "--quiet", "--with", "numpy", "python"]]
                                                 if shutil.which("uv") else [])
for py in candidates:
    if subprocess.run(py + ["-c", "import numpy"], capture_output=True).returncode == 0:
        r = subprocess.run(py + [str(script), "--out", str(out)], capture_output=True, text=True)
        if r.returncode:
            sys.exit(r.stderr.strip() or "haller/weights.py failed")
        board = r.stdout.strip().splitlines()[-1]
        break
else:
    sys.exit("haller/weights.py needs numpy (python3 with numpy, or uv)")

env.Append(CPPDEFINES=[("HW8_WEIGHTS_FILE", '\\"%s\\"' % board)])  # noqa: F821
env.Append(CPPDEFINES=[("HALLER_MODEL_FILE", '\\"%s\\"' % (out / "haller-2.bin"))])  # noqa: F821
if env.subst("$PIOENV") == "haller_selftest":  # noqa: F821
    env.Append(CCFLAGS=["'-DHW8_HOT=__attribute__((section(\".time_critical.hw8\")))'"])  # noqa: F821
elif env.subst("$PIOENV") == "rp2350_touch_lcd_3_5":  # noqa: F821
    # Controlled A/B: the PR #10 normal target's 8 KiB weight block,
    # camera, timing, and every other build option are left unchanged.
    # The upstream engine is vendored unchanged. Generate an experiment-only
    # translation unit, placing only the shared inner DSP loop in SRAM.
    # The rest of hw8.c (including the reader math) stays byte-for-byte intact.
    original = firmware / "lib" / "haller" / "native" / "int8" / "hw8.c"
    generated = out / "sram_ab" / "hw8.c"
    original_text = original.read_text(encoding="utf-8")
    declaration = "HW8_HOT static void wide_2xg("
    if original_text.count(declaration) != 1:
        sys.exit("Haller SRAM A/B: upstream inner kernel declaration changed")
    ab_text = original_text.replace(
        declaration,
        'HW8_HOT __attribute__((section(".time_critical.hw8_inner"), noinline, noclone)) '
        "static void wide_2xg(",
        1,
    )
    generated.parent.mkdir(parents=True, exist_ok=True)
    if not generated.exists() or generated.read_text(encoding="utf-8") != ab_text:
        generated.write_text(ab_text, encoding="utf-8")

    def ab_hw8(build_env, node):
        if node.name == "hw8.c" and Path(node.srcnode().get_abspath()).resolve() == original.resolve():
            print("Haller SRAM A/B: placing wide_2xg in SRAM")
            return build_env.File(str(generated))
        return node

    env.AddBuildMiddleware(ab_hw8)  # noqa: F821
