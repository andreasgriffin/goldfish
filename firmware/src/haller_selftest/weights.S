/* the board weights blob, kept in flash and read in place (aligned, as hw8_open needs) */
    .section .rodata.hw8_weights, "a"
    .balign 16
    .global hw8_weights, hw8_weights_end
hw8_weights:
    .incbin HW8_WEIGHTS_FILE
hw8_weights_end:
