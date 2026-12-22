"""Generate a detector input-cache overlay without editing the vendor tree.

The high-level source is a single immutable photo (unlike the lower-level
hw8 two-capture API). Borrow only unused search space beyond the map store or the idle memo tail.
"""
from pathlib import Path

from hw8_batch import replace

FIRMWARE = Path(__file__).resolve().parent.parent
SOURCE = FIRMWARE / "lib/haller/native/hw_search.c"

CACHE_HELPER = r'''
#ifdef HW8_IN_PLACE
/* The detector is synchronous and only fills its already allocated map
 * store. The cache's lifetime ends before decoding/box allocations start.
 * Use an arena copy so no permanent reservation is made. hw_take updates
 * the original high-water mark for the normal secret-data wipe. */
static uint8_t *detector_temp(hw_ctx *ctx, int width, int height, size_t bytes,
                              const uint8_t *earlier, size_t earlier_bytes)
{
    if (!bytes) return NULL;
    hw_arena temporary = ctx->search;
    const size_t maps = hw_maps_size(height / 2, width / 2, HW_MAPS_CAPACITY(height / 2, width / 2));
    bytes = (bytes + 7) & ~(size_t)7;
    earlier_bytes = (earlier_bytes + 7) & ~(size_t)7;
    if (temporary.failed || maps > temporary.left)
        return NULL;
    const size_t search_skip = earlier && earlier == temporary.next + maps ? earlier_bytes : 0;
    if (search_skip <= temporary.left - maps && bytes <= temporary.left - maps - search_skip) {
        hw_take(&temporary, maps + search_skip);
        return hw_take(&temporary, bytes);
    }
    /* Borrow only the unallocated memo tail, never live memo entries.
     * If the first temporary lives there, reserve its lifetime too. */
    temporary = ctx->arena;
    const size_t memo_skip = earlier && earlier == temporary.next ? earlier_bytes : 0;
    if (temporary.failed || !temporary.next || memo_skip > temporary.left || bytes > temporary.left - memo_skip)
        return NULL;
    hw_take(&temporary, memo_skip);
    return hw_take(&temporary, bytes);
}

static uint8_t *detector_input_cache(hw_ctx *ctx, int width, int height, int w, int h)
{
    return detector_temp(ctx, width, height, (size_t)w * h, NULL, 0);
}

/* Only this high-level source represents a single immutable photo. */
size_t hw8_bench_detector_e3_size(int height, int width);
int hw8_bench_detector_run_same_rows(int (*rows)(void *, int, int, int, uint8_t *), void *ctx, int height, int width,
                                    void (*maps)(void *, int, int, const float *), void *mctx, void *work,
                                    size_t work_size, void *cache, size_t cache_size);
#endif
'''


def render(text):
    text = replace(text, "    int w, h, ox, oy, width, fill;\n} input_rows;",
                   "    int w, h, ox, oy, width, fill;\n    uint8_t *cached;\n} input_rows;")
    text = replace(text,
        "        if (yy >= 0 && yy < r->h && hw_resample_stream_row(&r->rs, yy, row + r->ox))\n"
        "            return -1;",
        "        if (yy >= 0 && yy < r->h) {\n"
        "            if (r->cached)\n"
        "                memcpy(row + r->ox, r->cached + (size_t)yy * r->w, (size_t)r->w);\n"
        "            else if (hw_resample_stream_row(&r->rs, yy, row + r->ox))\n"
        "                return -1;\n"
        "        }")
    text = replace(text, "static int input_row(void *ctx, int pass,",
                   CACHE_HELPER + "\nstatic int input_row(void *ctx, int pass,")
    text = replace(text, "    input_rows src;\n    void *rs_work",
                   "    input_rows src;\n    src.cached = NULL;\n"
                   "#ifdef HW8_IN_PLACE\n"
                   "    src.cached = detector_input_cache(ctx, width, height, (int)w, (int)h);\n"
                   "#endif\n"
                   "    void *rs_work")
    text = replace(text,
        "    uint8_t *line = hw_take(&a, (size_t)w);\n    if (!line)\n        return HW_FAIL;",
        "    uint8_t *line = src.cached ? src.cached : hw_take(&a, (size_t)w);\n"
        "    if (!line)\n        return HW_FAIL;")
    text = replace(text,
        "    hw_maps *store = hw_maps_new(&ctx->search, ctx, d->mh, d->mw, HW_MAPS_CAPACITY(d->mh, d->mw));",
        "#if defined(HW_STREAM_INPUT) && defined(HW8_IN_PLACE)\n"
        "    const size_t e3_bytes = hw8_bench_detector_e3_size(height, width);\n"
        "    uint8_t *e3 = detector_temp(ctx, width, height, e3_bytes, src.cached, (size_t)w * h);\n"
        "#endif\n"
        "    hw_maps *store = hw_maps_new(&ctx->search, ctx, d->mh, d->mw, HW_MAPS_CAPACITY(d->mh, d->mw));")
    text = replace(text, "    for (int y = 0; y < h; y++) {\n        if (hw_resample_stream_row(&src.rs, y, line))",
                   "    for (int y = 0; y < h; y++) {\n"
                   "        if (src.cached) line = src.cached + (size_t)y * w;\n"
                   "        if (hw_resample_stream_row(&src.rs, y, line))")
    text = replace(text,
        "    const size_t nsize = hw8_bench_detector_work(height, width) + 8;\n    void *nwork = hw_take(&a, nsize);",
        "    /* The resampler is dead after filling the cache; its scratch can\n"
        "       be reused without touching the caller's scratch budget. */\n"
        "    if (src.cached) a = hw_scratch(ctx);\n"
        "    const size_t need = hw8_bench_detector_work(height, width) + 8;\n"
        "    const size_t nsize = src.cached ? a.left & ~(size_t)7 : need;\n"
        "    if (nsize < need) return HW_FAIL;\n"
        "    void *nwork = hw_take(&a, nsize);")
    text = replace(text,
        "    if (hw8_bench_detector_run_rows(input_row, &src, height, width, sink_row, &sink, nwork, nsize) <= 0)\n"
        "        return HW_FAIL;",
        "    const int detector_rc = hw8_bench_detector_run_same_rows(input_row, &src, height, width, sink_row, &sink,\n"
        "                                                            nwork, nsize, e3, e3_bytes);\n"
        "    if (e3) hw_wipe(e3, e3_bytes);\n"
        "    if (src.cached) hw_wipe(src.cached, (size_t)w * h);\n"
        "    if (detector_rc <= 0)\n        return HW_FAIL;")
    return text


def generate(destination):
    text = render(SOURCE.read_text(encoding="utf-8"))
    destination.parent.mkdir(parents=True, exist_ok=True)
    if not destination.exists() or destination.read_text(encoding="utf-8") != text:
        destination.write_text(text, encoding="utf-8")
    return destination


if __name__ == "__main__":
    import sys
    generate(Path(sys.argv[1]))
