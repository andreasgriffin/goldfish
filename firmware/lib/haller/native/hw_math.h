/*
 * Mathematical functions of the handwriting library, without the C math
 * library: the same bits on every machine, those
 * of the functions that numpy and Python call on the Raspberry Pi (glibc
 * 2.28, no FMA), except exp, expf and logf. To be compiled with
 * -ffp-contract=off.
 *
 * hw_exp, hw_log: correctly rounded (CORE-MATH). The log of glibc 2.28 is
 *   correctly rounded; its exp (IBM, without its slow path) differs by one
 *   ulp on about 0.08 % of the inputs, and no free implementation gives it.
 * hw_log1p, hw_log1pf: fdlibm as in glibc 2.28.
 * hw_expf, hw_logf: single precision only (no double), at most 3 and 2 ulp
 *   from the exact value; not the bits of glibc.
 * hw_fma, hw_scalbn: musl (exact operations).
 * hw_atan2: correctly rounded (CORE-MATH); the atan2 of glibc 2.28 on the Pi gives the same bits (200 000 pairs).
 * hw_hypot: correctly rounded (CORE-MATH), as math.hypot of Python 3.10 to 3.14 (which does not call the C library).
 * hw_sin, hw_cos: correctly rounded (CORE-MATH); the sin and cos of glibc 2.28 on the Pi differ by one ulp on about
 *   0.13 % of the inputs (as exp).
 * All are identical to the originals of CORE-MATH on 20 million inputs each and on their lists of hard cases; on
 * the list of atan2, the original stops on one case (y, x = 0x1.8000000000003p-51, 0x1.0000000000003p+0) where
 * hw_atan2 goes on and returns the correctly rounded value (checked against a 300 to 4 000-bit reference).
 */
#ifndef HW_MATH_H
#define HW_MATH_H

double hw_fma(double x, double y, double z);
double hw_scalbn(double x, int n);
double hw_exp(double x);
double hw_log(double x);
double hw_log1p(double x);
float hw_log1pf(float x);
float hw_expf(float x);
float hw_logf(float x);
double hw_atan2(double y, double x);
double hw_hypot(double x, double y);
double hw_sin(double x);
double hw_cos(double x);

#endif
