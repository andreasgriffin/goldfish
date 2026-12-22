"""Bridge the explicit same-photo detector entry point to the board's weights."""
from pathlib import Path

from hw8_batch import replace

FIRMWARE = Path(__file__).resolve().parent.parent
SOURCE = FIRMWARE / "lib/haller/native/int8/hw8_bench.c"

BRIDGE = r'''
/* These functions exist only in the experimental generated hw8.c. The
 * ordinary hw8_detector_run still accepts two different captures. */
size_t hw8_detector_e3_size(const hw8_detector *det, int height, int width);
int hw8_detector_run_same_input(const hw8_detector *det, int height, int width, hw8_rows_fn rows,
                                hw8_maps_fn maps, void *ctx, void *work, size_t work_size,
                                void *cache, size_t cache_size);

size_t hw8_bench_detector_e3_size(int height, int width)
{
    load();
    return !use_student && use_det ? hw8_detector_e3_size(&det, height, width) : 0;
}

int hw8_bench_detector_run_same_rows(hw8_rows_fn rows, void *ctx, int height, int width, hw8_maps_fn maps, void *mctx,
                                     void *work, size_t work_size, void *cache, size_t cache_size)
{
    load();
    if (use_student || !use_det)
        return 0;
    if (shift_x || shift_y || shift_rand)
        return -1;
    const size_t need = hw8_detector_work_size(&det, height, width, NULL);
    device_ctx c = {rows, ctx, maps, mctx};
    if (!need || !work || work_size < need ||
        hw8_detector_run_same_input(&det, height, width, device_rows, device_maps, &c, work, work_size,
                                    cache, cache_size))
        return -1;
    return 1;
}

'''


def generate(destination):
    text = replace(SOURCE.read_text(encoding="utf-8"),
                   "int hw8_bench_detector_maps_rows(hw8_rows_fn rows,",
                   BRIDGE + "int hw8_bench_detector_maps_rows(hw8_rows_fn rows,")
    destination.parent.mkdir(parents=True, exist_ok=True)
    if not destination.exists() or destination.read_text(encoding="utf-8") != text:
        destination.write_text(text, encoding="utf-8")
    return destination


if __name__ == "__main__":
    import sys
    generate(Path(sys.argv[1]))
