# PlatformIO pre-script of the envs haller_selftest, sim_haller and rp2350_haller: makes the board weights
# (haller/weights.py: download from the haller-2 release, hash checks, conversion) and gives their paths to weights.S
# (HW8_WEIGHTS_FILE, the 8-bit networks; HALLER_MODEL_FILE, the release's blob); for the self test, puts the hot kernels in SRAM.
# The 3.5-inch overlay retains only the small inner DSP routine in SRAM.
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
# Full hot-kernel placement is suitable for the self test but not for the
# normal signer: it exceeded the 3.5-inch heap floor by over 11 KiB.
if env.subst("$PIOENV") == "haller_selftest":  # noqa: F821
    env.Append(CCFLAGS=["'-DHW8_HOT=__attribute__((section(\".time_critical.hw8\")))'"])  # noqa: F821

# Keep the upstream vendor tree intact. The 3.5-inch experiment uses an
# explicit generated overlay, also used by sim_haller for end-to-end tests.
if env.subst("$PIOENV") in ("rp2350_touch_lcd_3_5", "rp2350_touch_lcd_3_5_profile", "sim_haller"):  # noqa: F821
    native = firmware / "lib" / "haller" / "native"
    overlays = {"int8/hw8.c": "hw8_batch.py", "hw_search.c": "hw8_input_cache.py",
                "int8/hw8_bench.c": "hw8_same_input.py"}
    for source, script_name in overlays.items():
        subprocess.run([sys.executable, str(firmware / "haller" / script_name),
                        str(out / "batch" / source)], check=True)

    def batch_hw8(build_env, node):
        if node.name not in ("hw8.c", "hw_search.c", "hw8_bench.c"):
            return node
        source = Path(node.srcnode().get_abspath()).resolve()
        for relative in overlays:
            if source == (native / relative).resolve():
                print("Haller experiment: " + relative)
                return build_env.File(str(out / "batch" / relative))
        return node

    env.AddBuildMiddleware(batch_hw8)  # noqa: F821
