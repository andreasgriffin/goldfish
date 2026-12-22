/* Haller's page model is only linked into firmware/native builds. The browser simulator
   retains the compact int8 word-reader weights, but does not build the whole-page reader. */
#ifndef __EMSCRIPTEN__
    .section .rodata.haller_model,"a"
    .balign 16
    .global haller_model_blob, haller_model_blob_end
haller_model_blob:
    .incbin HALLER_MODEL_FILE
haller_model_blob_end:
    .size haller_model_blob, haller_model_blob_end - haller_model_blob
    .size haller_model_blob_end, 0
#endif

#ifdef __EMSCRIPTEN__
    .section .rodata.haller_int8,"",@
#else
    .section .rodata.haller_int8,"a"
#endif
    .balign 16
    .global haller_int8_blob, haller_int8_blob_end, hw8_weights, hw8_weights_end
haller_int8_blob:
hw8_weights:
    .incbin HW8_WEIGHTS_FILE
haller_int8_blob_end:
hw8_weights_end:
    .size haller_int8_blob, haller_int8_blob_end - haller_int8_blob
    .size hw8_weights, hw8_weights_end - hw8_weights
    .size haller_int8_blob_end, 0
    .size hw8_weights_end, 0
