/*
 * haller_tools.c: what the benches and the tests read beside haller.h, built into
 * libhaller_tools.so only, never into the library of a host: the settings of a context, to change one threshold on a
 * bench, the analysis behind a result (probability of the seed, of each word given the checksum), the outputs of the
 * networks for their reference vectors.
 */
#include <stdlib.h>

#include "../haller_internal.h"

hw_settings *haller_tools_settings(haller_ctx *ctx)
{
    return &ctx->settings;
}

size_t haller_tools_settings_size(void)
{
    return sizeof(hw_settings);
}

/* The probability of the seed proposed in `r` given the readings and the checksum, and of each of its words
 * (word_probability: r->count values). HALLER_OK, or HALLER_ERR_* on error. */
int haller_tools_analysis(haller_ctx *ctx, const haller_result *r, double *seed_probability, double *word_probability)
{
    if (!ctx || !r || !seed_probability || !word_probability || r->count <= 0)
        return HALLER_ERR_ARGUMENT;
    hw_analysis a;
    const int error = haller_review_analysis(ctx, r, -1, &a);
    if (error)
        return error;
    int32_t mnemonic[HALLER_MAX_WORDS], marked;
    hw_analysis_result(a.state, mnemonic, seed_probability, &marked);
    for (int k = 0; k < r->count; k++)
        word_probability[k] = hw_analysis_word_probability(a.state, k, mnemonic[k]);
    return HALLER_OK;
}

/* The logits of the reader of `model` on an ink strip (HW_INPUT_HEIGHT x width bytes): classes x (width / 4) floats in
 * `logits`; its number of classes, or HALLER_ERR_*. For the reference vectors of the weights (tests). */
int haller_tools_reader_logits(const haller_model *model, const uint8_t *ink, int width, float *logits)
{
    if (!model || !ink || !logits || width < 4)
        return HALLER_ERR_ARGUMENT;
    void *work = malloc(hw_network_work_size(model->engine.net, width));
    if (!work)
        return HALLER_ERR_MEMORY;
    const int frames = hw_network_logits(model->engine.net, ink, width, work, logits);
    free(work);
    return frames > 0 ? model->engine.classes : HALLER_ERR_ARGUMENT;
}

/* The maps of the detector of `model` on an input of HW_DETECTOR_WIDTH x HW_DETECTOR_HEIGHT bytes:
 * HW_DETECTOR_OUTPUTS x (height / 2) x (width / 2) floats in `maps`. */
int haller_tools_detector_maps(const haller_model *model, const uint8_t *pixels, float *maps)
{
    if (!model || !pixels || !maps)
        return HALLER_ERR_ARGUMENT;
    void *work = malloc(hw_detector_work_size(model->engine.detector));
    if (!work)
        return HALLER_ERR_MEMORY;
    hw_detector_maps(model->engine.detector, pixels, work, maps);
    free(work);
    return HALLER_OK;
}
