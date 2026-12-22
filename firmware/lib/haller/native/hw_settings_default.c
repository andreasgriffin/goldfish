/*
 * Settings of the harness: every threshold of the search of the words and of their reading, with its
 * reason. The cases named are those of the regression bench (tests/handwriting_regression, its README.md;
 * "r-" cases are real photos, which are not published). Distances along or across the text are
 * in heights of word boxes unless stated otherwise; "output pixels" are the pixels of the maps of the
 * detector (half its input resolution). Floating-point values are written so that they convert exactly.
 */
#include "hw_settings.h"

/* the beam of the seed analysis; a board build may set a smaller one (-DHW_BEAM_WIDTH=64: 49 KB of analysis state
   for 24 words instead of 270 KB) */
#ifndef HW_BEAM_WIDTH
#define HW_BEAM_WIDTH 512
#endif

const hw_settings hw_settings_default = {

    /* ---------- decoding of the maps of the detector */
    /* output pixels per unit of the height map (channel 7) */
    .height_scale = 8.0,
    /* smaller word or number kernels (output pixels) are noise */
    .min_kernel_pixels = 2,

    /* ---------- channels of a reassigned detector */
    /* Decoding of the line channels (fingerprint, Word Check Code, text outside the list), as the words
     * : kernels of fewer output pixels are noise */
    .line_kernel_pixels = 12,
    /* a word box whose kernel lies on a line channel on more than this share belongs to it */
    .cover_share = 0.5,

    /* ---------- documents (cards, sheets) */
    /* card kernel = card area shrunk to this share around its center (training target) */
    .kernel_shrink = 0.88,
    /* output pixels of a card kernel component; smaller ones are stray kernels on lists (chosen on simulated pages
     * kept apart from the tests) */
    .min_card_kernel = 150,
    /* a document with fewer words is a blank card or noise (s-fingerprint-hypothesis-12/-24) */
    .min_group_words = 3,
    /* index of the document made of every word found, cards and free words together */
    .all = -2,
    /* words of another whole document making every word uncertain */
    .min_other_words = 6,

    /* ---------- zoom on the document */
    /* documents covering less than this share of the photo are detected again on their region (0.4 before the
     * detector of 2026-11-21) (r-landscape-zoom) */
    .zoom_share = 0.5,
    /* margin of that region, share of its size on each side */
    .zoom_margin = 0.15,

    /* ---------- card cut by the frame */
    /* frame closer than this after the text of a card reaching it: a further column may be out of the photo, numbers
     * included (COLUMN_GAP plus about the width of a number) (s-safety-half-card-high-trust,
     * s-card-numbers-beyond-frame) */
    .cut_after_gap = 2.5,
    /* writing of a card farther than this beyond its text: the card is cut there */
    .beyond_text = 0.3,
    /* line numbers beyond the text of fewer words than the longest seed, on its card (or across its rows without a
     * card), whose slot is hidden (out of the photo, or ending in one flat gray: outside the photo in a framed
     * picture): this many or more mark the layout incomplete, whether or not the card reaches the frame (0: off)
     * (s-safety-half-card-framed). A slot left empty on visible paper does not count: a 12-word seed written on a
     * 24-word card keeps its trust */
    .numbers_beyond = 2,
    /* the space for the word of such a slot: from the end of its number to this many word heights after it */
    .hidden_slot_length = 3.0,
    /* the photo may end inside the picture (a framed picture, one gray added outside the photo): a card whose text
     * is followed, within CUT_AFTER_GAP word heights, by one and the same flat gray on at least this share (in percent)
     * of its rows is cut after its text, as when the frame passes there (0: off)
     * (s-safety-half-card-framed-no-number) */
    .photo_edge_rows = 50,
    /* the same before the text of a card, within CUT_AFTER_GAP plus this many word heights (the line numbers written
     * before the words): its first number read must then be 1 (s-safety-half-card-framed-before) */
    .number_room = 1.5,

    /* ---------- lines and columns */
    /* two boxes closer than this across the text are on one line (r-numbered-bands, r-rows-of-five,
     * r-tight-numbered-columns, r-ink-reach-alarm and 13 others) */
    .same_line = 0.55,
    /* two boxes closer than this across the text are on one line even when stacked */
    .same_word = 0.3,
    /* boxes lower than this share of the median height are dropped when the count is wrong */
    .min_height_share = 0.6,
    /* empty width between two columns */
    .column_gap = 1.5,
    /* first or last line closer to the frame than this many line spacings: the list may go on beyond the photo, no
     * word is certain */
    .edge_lines = 0.6,
    /* a column of fewer lines mostly on the frame is text of another sheet; also the smallest column whose lines are
     * aligned by the ink extension (r-ink-reach-alarm, r-ink-reach-dinosaur, r-faint-pencil-slots,
     * r-title-over-columns-fingerprint and 5 others) */
    .min_column_lines = 3,

    /* ---------- grids, rows, bands (grouping) */
    /* gap along a row above which two pieces are two words of a grid (r-numbered-bands, r-rows-of-five,
     * r-tight-numbered-columns, s-numbered-bands and 3 others) */
    .grid_word_gap = 0.9,
    /* share of the rows of a grid holding its full number of words */
    .min_grid_rows_share = 0.75,
    /* gap between boxes (margins included) above which two pieces may be two words of aligned columns: a blank of
     * half a height */
    .piece_gap = 0.0,
    /* length of each part of a piece cut at the start of the next column (aligned_columns) */
    .min_cut_length = 1.2,
    /* largest step between the sorted starts of the words of a column (a slanted page drifts) */
    .alignment = 1.0,
    /* median length of the words of a column, numbers written against them included */
    .min_word_length = 2.0,
    /* words of each row but the last of words written in rows (row_words) */
    .min_row_words = 3,
    /* length of every word written in rows (three letters at least) */
    .min_row_word_length = 1.2,
    /* largest gap between two lines of every column at the same row, above this many median line spacings: the page
     * may be two bands read one after the other */
    .band_gap = 1.2,

    /* ---------- valid count reached too early */
    /* a word box left out by the slots of the numbers counts from this length (heights of the median box): a layout
     * of the lines with a larger valid count is then read (r-slanted-fingerprint, r-fingerprint-hypothesis) */
    .anchor_left_out_length = 1.0,
    /* gap between two pieces of a line that makes two words (GRID_WORD_GAP) (r-double-lines) */
    .double_lines_gap = 0.9,
    /* share of the lines of a column holding two words apart */
    .double_lines_share = 0.5,

    /* ---------- numbers, anchored slots, order */
    /* numbers of a document from which its slots are anchored on them (anchored_slots) */
    .min_anchor_numbers = 6,
    /* word probability in an empty slot above which it holds a missed word */
    .written = 0.5,
    /* length of a slot with no word found, in number heights */
    .slot_length = 8.0,
    /* words on the lines of their numbers needed to fit the drift of the lines */
    .min_drift_words = 6,
    /* largest slope of the lines from the text direction */
    .max_drift = 0.2,
    /* a word off every number line goes to a free slot this many times SAME_LINE away */
    .slot_slack = 1.8,
    /* start of a slot word after the end of its number, in number heights */
    .number_word_gap = 0.15,
    /* mean link probability (channel 9) along a number-word segment */
    .link_threshold = 0.3,
    /* option of the ablation of the detector outputs: False, a number is linked to a word by the geometry
     * only (the nearest line within NUMBER_GAP heights), the link channel is not read */
    .link_channel = 1,
    /* word heights between a number and its word, without link */
    .number_gap = 3.0,
    /* crop of a number around the center line of its box (horizontal, top, bottom) */
    .number_crop_margins = {0.4, 0.9, 0.9},
    /* largest line number read */
    .max_number = 33,
    /* a number reading is right with this probability, otherwise any value */
    .number_trust = 0.7,
    /* numbers read before an order may be decided by them (r-numbered-bands, r-rows-of-five,
     * r-tight-numbered-columns, s-numbered-bands and 3 others) */
    .min_numbers_read = 3,
    /* log-likelihood lead of the best order over the others */
    .order_margin = 9.210340371976184,
    /* probability of the value of a number read taken into account by the coherence check: numbers read that
     * contradict every order make the list incoherent */
    .number_sure = 0.9,
    /* Reading of the numbers by the word reader, for the order of a layout that leaves several: a number read with
     * this probability votes for the orders giving its word that position */
    .number_probability = 0.9,
    /* votes of the order written, the others having none */
    .min_number_votes = 3,

    /* ---------- word crops */
    /* Word crops around the box, in box heights (horizontal, top, bottom): first reading, taller band, wider band */
    .crop_variants = {{0.6, 0.85, 0.75}, {0.6, 1.1, 1.0}, {1.2, 0.8, 0.7}},
    .crop_variants_count = 3,

    /* ---------- boxes off the sheet, specks, crossed-out words */
    /* A word box whose background (OFF_SHEET_PERCENTILE of the gray levels of its crop) is darker than OFF_SHEET
     * times the median background of the words of its document is off the sheet, left out when the count is wrong
     * (real photos of the Pi, 2026-11-21: phantom words on the dark table at 0.02 to 0.11, words on paper at 0.79 or
     * more) */
    .off_sheet = 0.4,
    .off_sheet_percentile = 90.0,
    /* A word box at least MAX_HEIGHT_SHARE times taller than the median is an object around the sheet, left out when
     * the count is wrong (series of the Pi of 2026-11-21: an object at the top of the frame read as a word 2.5 times
     * taller) */
    .max_height_share = 2.0,
    /* Gray levels under the boxes are measured on the photo reduced this many times, on the box widened by
     * STATS_MARGIN heights above and below */
    .stats_reduce = 4,
    .stats_margin = 0.35,
    /* A word kernel of fewer than SPECK times the median pixels of the kernels of its document is a speck or text
     * seen through the sheet, left out when the count is wrong (same photo: 4 and 7 pixels against a median of 90) */
    .speck = 0.15,
    /* [2b] A word box with a share of dark pixels at least CROSSED_OUT times the median share of the words of the
     * photo may be a word scribbled over (real photo of the Pi, 2026-11-21: 0.66 for the line crossed out, 0.24 to
     * 0.40 for the 15 words; up to 2.7 times the median for short or bold words of other photos): left out, with the
     * number written against it, by a second search made when the first reading is neither verified nor valid
     */
    .crossed_out = 1.8,

    /* ---------- writing too small (message to the user) */
    /* No word box found but at least SMALL_PIXELS output pixels of word probability SMALL_WORD_PROBABILITY or more,
     * of a median height under SMALL_HEIGHT output pixels: words too small to be found (real photo of the Pi,
     * 2026-11-21) */
    .small_word_probability = 0.2,
    .small_pixels = 4,
    .small_height = 4.8,

    /* ---------- extension of the lines by their ink */
    /* The word map may cover only part of a word (first or last letters lost: real photos of the site, 2026-11-22).
     * Each line is extended on either side while strokes follow one another, up to the next box of its row, the next
     * column or INK_REACH heights. Protected by r-ink-reach-*, r-faint-pencil-slots, r-title-over-columns-*,
     * s-ink-reach-one-column, s-ink-reach-word-cut-short.
     * farthest a line is extended on either side */
    .ink_reach = 6.0,
    /* largest gap between two strokes of one word (GRID_WORD_GAP: between words) */
    .ink_gap = 0.8,
    /* strokes are looked for this many heights on either side of the center line */
    .ink_band = 0.3,
    /* height of a line in the strip analysed, in pixels (the photo is reduced to it) */
    .ink_strip = 16,
    /* ink: darker than this share of the way from the background to the darkest strokes */
    .ink_level = 0.5,
    /* gray levels between background and strokes below which nothing is done */
    .ink_contrast = 24.0,
    /* horizontal runs longer than this are ruled or printed lines, not strokes */
    .ink_rule = 2.0,
    /* a column of the strip dark on this share of its rows is the edge of the sheet or a shadow: a line is never
     * extended across it */
    .ink_dark = 0.95,
    /* a stroke covers at least this much of the central band, across the text */
    .ink_thick = 0.15,
    /* columns closer than this to a dark column are no strokes */
    .ink_edge = 0.5,
    /* strokes whose mean height differs by more than this from those of the line belong to another line */
    .ink_shift = 0.35,
    /* a line of a column of MIN_COLUMN_LINES or more does not start more than this before the median start of the
     * lines of its column */
    .ink_align = 0.5,
    /* a line grows before its start by this much at least (a number missed by the detector is shorter than lost
     * letters) */
    .ink_min_lead = 1.0,
    /* a line grows after its end by this much at least (a letter) */
    .ink_min_growth = 0.5,
    /* ink at least this long in an empty numbered slot may be a word (anchored_slots) */
    .ink_min_word = 1.0,

    /* ---------- [2b] fingerprint line among the word boxes */
    /* Crops of a line given to the fingerprint judge, first one accepted: first reading, lower band */
    .fingerprint_crops = {{0.6, 0.85, 0.75}, {0.6, 0.6, 0.5}},
    .fingerprint_crops_count = 2,
    /* Lines outside the words tried as the fingerprint: at least this long (8 hexadecimal digits are longer), the
     * longest ones first, at most this many */
    .fingerprint_max_lines = 3,
    /* INK_GAP for a line tried as the fingerprint (digits written apart: "0c5 23866") */
    .ink_digit_gap = 1.8,
    /* the last piece of the first or last line of a column, this far from the word or more, is tried as the
     * fingerprint ("12. GUARD 2cd9b02c") */
    /* A number box ending at most this far before the start of a line tried as the fingerprint, or starting at most
     * this far after its end, is taken in with it (its first or last digits read as a number), the line alone tried
     * next */
    .fingerprint_number_gap = 0.6,
    /* A first or last row of a list holding at most this many pieces is tried as the fingerprint when the other words
     * make a valid count ("FP: 1a2b 3c4d"); the same bound for the rows of the search without extra lines */
    .max_extra_row_pieces = 3,
    /* Frame of a line tried as the fingerprint fitted to its ink (fingerprint_lines.fit): the center line follows the
     * slope of the strokes (a fingerprint written rising or falling), the line grows along it by strokes that follow
     * one another slopes below this (about 1.1 degree) leave the direction of the line unchanged */
    .fp_fit_min_slope = 0.02,
    /* slopes above this are not followed (another line in the strip) */
    .fp_fit_max_slope = 0.2,
    /* strokes of the line: within this of its center line (then of the fitted one) */
    .fp_fit_band = 0.6,
    /* farthest the line grows on either side */
    .fp_fit_reach = 1.5,
    /* largest gap between two strokes when it grows */
    .fp_fit_gap = 0.6,
    /* a side grows only by this much or more */
    .fp_fit_min_growth = 0.3,
    /* half height of the strip analysed, less half a height */
    .fp_fit_max_extent = 1.2,

    /* ---------- reading of the words */
    /* readings kept per word (the following ones are negligible) */
    .candidates = 30,
    /* While the seed is not valid, at most MAX_REREADS words, least probable first, are read again on their other
     * crop variants; both readings are combined, a word missing from one of them getting FUSION_FLOOR there. 8 with
     * the multitask reader, chosen on the tuning pages only (4 with the two networks of Haller-1) */
    .max_rereads = 8,
    .fusion_floor = -9.210340371976182,
    /* Word scores of the reader are divided by a temperature so that they are calibrated log-likelihoods for
     * the analysis of the seed. Chosen on the tuning pages only . */
    .temperature = 2.2,
    /* Cost, per frame, of a digit or a space in the prefix of a word, for the words of the
     * layout only. The multitask reader reads the first letter of a word as a digit or a space more often than the
     * networks of Haller-1 (S, O, I, G, B, Z, D read as 5, 0, 1, 6, 8, 2, 0); a free prefix then absorbs it and a
     * shorter word wins. Chosen on the tuning words and pages only . */
    .prefix_cost = 3.0,
    /* Words abbreviated to their first 4 letters: a layout on which at least
     * ABBREVIATED_MIN_WORDS words, and ABBREVIATED_SHARE of its words, read better as an abbreviation than as any
     * word written in full by ABBREVIATION_EVIDENCE is an abbreviated list, read again with ABBREVIATED_PAGE_PENALTY.
     * Chosen on the tuning pages only (2026-11-22) (s-abbreviated-card-12, s-abbreviated-card-24) */
    .abbreviated_page_penalty = 0.0,
    .abbreviation_evidence = 3.0,
    .abbreviated_min_words = 3,
    .abbreviated_share = 0.25,

    /* ---------- lines read as a fingerprint, a label or no word */
    /* A line is a fingerprint if the log-ratio of the likelihoods of both grammars (optional
     * prefix and 8 hexadecimal digits against the best BIP39 word, or any other text less OTHER_TEXT_PENALTY) is at
     * least FINGERPRINT_LLR. Chosen on the tuning pages only . */
    .fingerprint_llr = 17.0,
    .other_text_penalty = 38.0,
    /* [2b] Loose margin: with no line passing FINGERPRINT_LLR, the one line whose ratio is at least
     * LOOSE_FINGERPRINT_LLR is left out as a fingerprint hypothesis, kept as read if its fingerprint matches no seed
     * (every word uncertain, low trust) (r-fingerprint-hypothesis, s-fingerprint-hypothesis-12/-24) */
    .loose_fingerprint_llr = 0.0,

    /* ---------- bound of the seeds compared with a fingerprint */
    /* The fingerprint line is checked against the FINGERPRINT_CANDIDATES most probable valid seeds, over the whole
     * reading of a photo: a wrong seed is verified by chance with a probability of
     * at most 3 x 3.3e-7 = 1e-6 per photo. Safety bound: never raised (s-safety-neighbor-seed-15,
     * max_seeds_compared). */
    .fingerprint_candidates = 3,
    /* Seeds of the first search compared at once, before a second search may be made; the others are compared at the
     * end with those of the second search (chosen on the 19 frozen benches, 2026-11-22) */
    .first_search_checks = 2,
    /* The fingerprint line is read as cut, and without FINGERPRINT_TRIM of its height at the top, then at the bottom;
     * the probability of a fingerprint is the mean of the three (a single cut is too sensitive to its edges)
     * (r-fingerprint-label-2048) */
    .fingerprint_trim = 0.02,

    /* ---------- guards of a valid seed */
    /* least probability of a valid seed that passed the guards */
    .min_detector_seed_probability = 0.9,
    /* a word box of this score or more ... */
    .left_out_score = 0.8,
    /* ... and at least this long, left out of the reading, makes every word uncertain */
    .left_out_length = 1.0,
    /* a word whose free reading holds this many digits after its first letter is never certain ("24 words", a date,
     * a fingerprint after the word); one digit and the loose fingerprint margin likewise (s-fingerprint-on-last-row) */
    .digit_words = 2,

    /* ---------- trust levels (gauge) */
    .min_medium_seed_probability = 0.5,
    /* A word of the seed whose best BIP39 word scores WORD_FIT_LOW or more below the free reading of the reader
     * (nats, space merged into the blank) is read where the reader sees no BIP39 word (a date, "1/2", a derivation
     * path read as a row of words): the seed is not trusted above TRUST_LOW. Diagnosis (trap pages, parasites): words of
     * the parasite lines -29 to -66, words of the list -6 at most; -25 lowers 1 real photo (wrong) and 19 right
     * simulated tuning pages (-15: 70; -30: 13, -40: 3 with Medium at 2/9 on trap pages). */
    .word_fit_low = -25.0,

    /* ---------- expected durations on a Pi Zero (progress), seconds */
    /* network and decoding of the maps */
    .detector_cost = 1.8,
    /* reading of a line number */
    .number_cost = 0.15,
    /* loading of the reader */
    /* reading of a word (crop, normalization, network, decoder) */
    .word_cost = 0.3,
    /* re-reading of a word on its other crops */
    .reread_cost = 0.6,
    /* fingerprint of one seed (PBKDF2, 2048 rounds) and its check */
    .fingerprint_cost = 0.1,

    /* ---------- decoder */
    /* Outputs of a multitask reader: with SPACE_GRAMMAR, the space is allowed in the prefix of the word only (see
     * above); without it, the space is merged into the blank (merge_space) before the decoder, as for the other
     * readings. */
    .space_grammar = 1,
    /* Abbreviated forms (see above); ABBREVIATIONS False reads full words only. */
    .abbreviations = 1,
    .abbreviation_penalty = 9.0,

    /* ---------- fingerprint */
    /* Probability of a fingerprint given the line, among all strings of 8 hexadecimal digits, above which it matches.
     * Chance match of a wrong seed: at most 1 / (MIN_MATCH_PROBABILITY * 2^32) = 3.3e-7 per seed checked, and at most
     * FINGERPRINT_CANDIDATES (3) times that, 1.0e-6, per photo: at most 3 (seed, line) pairs are compared over the
     * whole reading of a photo, its two searches included. A
     * pair is counted once per line read, so that the bound holds whichever lines the searches read. Chosen on
     * 2026-11-21 as the lowest threshold whose bound per photo is at most 1e-6, for the number of candidates that
     * verified the most right seeds on the tuning pages (simulated lists with a fingerprint kept apart from the
     * tests, and the development half of the real photos). */
    .min_match_probability = 0.0007,
    /* A digit missed or one too many in the reading of the line (a digit taken for a line number and left out of the
     * crop, two strokes read as two digits): with SHIFTS, the probability of a fingerprint is a mixture of the line
     * read as LENGTH digits and as LENGTH - 1 or LENGTH + 1 digits, each shift with prior SHIFT_PRIOR (see
     * FingerprintReading.probabilities) */
    .shifts = 1,
    .shift_prior = 0.05,

    /* ---------- Word Check Code */
    /* Probability of the code of a seed given the line, among the 2^24 codes, above which it matches: above 0.5, at
     * most one code can match. */
    .code_match_probability = 0.5,
    /* A line is read as a code if code_llr reaches CODE_LLR: its likelihood as a label and 6 letters exceeds by
     * CODE_LLR that of its best BIP39 word, that of a fingerprint, and that of the free reading less
     * CODE_OTHER_TEXT_PENALTY (set on the tuning pages). */
    .code_llr = 10.0,
    .code_other_text_penalty = 25.0,
    /* Read the Word Check Code written below the words: False leaves every reading as it was */
    .check_code = 1,
    /* Lines tried below the last word, at these multiples of the line pitch */
    .code_line_steps = {1.0, 1.4},
    .code_line_steps_count = 2,
    /* Width of the line tried below the last word, in heights of that word (6 letters and a space) */
    .code_line_width = 5.0,
    /* Shortest line read as the code, in heights of its ink (normalized crop): shorter lines are left without reading
     * them (codes found on the tuning pages of the check code: 1.97 heights at least, a code of 6 lowercase letters written
     * without a space; 2.0 lost that page) */
    .code_min_length = 1.6,
    /* Lines of the code read again widened along their line, in heights of their crop, for a seed verified by its
     * fingerprint, until the code of the seed matches on one of them: a line read as a code on both sides by
     * code_widen_both (a letter cut off by the frame of the line); a line read nearly as a code
     * (code_widen_llr <= llr < code_llr) on each side by code_widen_side (a group of three letters left out of the
     * frame, the space between the groups having split it) */
    .code_widen_both = 0.5,
    .code_widen_side = 1.5,
    .code_widen_llr = 0.0,
    /* Readings of lines compared with the seed at most, per photo (each one a chance for the code of a wrong seed to
     * match: the bound of a skipped check grows with their number) */
    .code_max_compared = 12,

    /* ---------- checksum */
    .min_seed_probability = 0.5,
    .min_plausible_seed = 0.1,
    /* Readings of a word considered: probability at least MIN_ALTERNATIVE, at most MAX_READINGS per word; at most
     * BEAM_WIDTH combinations are followed, and none less probable than the best one by a factor of MAX_LOG_RATIO.
     * The share of the combinations left out counts as passing the checksum by chance. On the test photos, 512
     * combinations give the same results as 4096, ten times faster. Multitask reader: 8
     * readings of probability at least 0.001 per word, chosen on the tuning pages only (4 and 0.01 with
     * the two networks of Haller-1, whose second reading caught the words left out of the beam). */
    .min_alternative = 0.001,
    .max_readings = 8,
    .beam_width = HW_BEAM_WIDTH,
    .max_log_ratio = 13.815510557964274,
    /* A chosen word whose probability given the checksum is below MIN_CONFIDENT_WORD is uncertain. A seed less
     * probable than MIN_SEED_PROBABILITY is not declared valid: if none of its words is uncertain, the least probable
     * one becomes so. Below MIN_PLAUSIBLE_SEED, the seed is often a chance agreement of misread words with the
     * checksum: every word not confirmed by the user is uncertain, as for an invalid seed. Chosen on simulated photos
     * kept apart from the test photos: no wrong seed declared valid, as many right ones as possible. */
    .min_confident_word = 0.95,
    /* sums of the probabilities of the analysis compensated (Neumaier), as sum() of Python 3.12 and later */
    .compensated_sum = 1,

    /* ---------- documents */
    .seed_lengths = {12.0, 15.0, 18.0, 21.0, 24.0},
    .seed_lengths_count = 5,
};
