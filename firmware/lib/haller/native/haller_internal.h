/*
 * haller_internal.h: the context and the model behind haller.h, for haller.c and for the tools of the benches
 * (tools/haller_tools.c), never for a host.
 */
#ifndef HALLER_INTERNAL_H
#define HALLER_INTERNAL_H
#include "haller.h"
#include "hw_read.h"

struct haller_model {
    hw_engine engine;
};

struct haller_ctx {
    hw_ctx hw;
    hw_settings settings;
    const haller_model *model;
    uint8_t *memory;              /* the block of the caller after this struct; with parts: the largest part */
    size_t size;
    /* haller_init_parts: the cache, the work of one call and the objects of the photo in three blocks of the caller
       (parts 1); haller_init: one block, parts 0 */
    int parts;
    int review_part;              /* parts: the largest block, which holds the memory of the review */
    uint8_t *part[3];
    size_t part_size[3];
    /* progress of the reading in course (display only) */
    haller_progress_fn fn;
    void *user;
    haller_fingerprint_fn fingerprint;   /* of the host (haller_set_fingerprint) */
    void *fingerprint_user;
    haller_progress progress;
    int64_t reported;             /* time of the last call (microseconds, monotonic) */
    int attempts, documents;
    double remaining;
    /* what the readings and corrections wrote in the block since haller_init: the highest end of the cache, of the
       work of one call, of the copy of the photo and of the objects of the photo (one end for both: they follow
       each other); haller_wipe clears up to them */
    hw_marks marks;
#ifdef HW_ROW_SOURCE
    hw_rowsrc rowsrc;             /* the row source of the reading in course (haller_read_rows) */
#endif
};

/* The analysis of the candidates kept in `r` (the words confirmed fixed, but the one at `free_position`, -1 for
 * none), in the memory of the review of `c`: what finish, haller_confirm and haller_choices compute on. */
int haller_review_analysis(haller_ctx *c, const haller_result *r, int free_position, hw_analysis *a);

#endif
