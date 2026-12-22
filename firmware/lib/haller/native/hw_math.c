/*
 * Mathematical functions of the handwriting library without the C math library: see hw_math.h. hw_exp and hw_log
 * are in hw_exp.c and hw_log.c.
 *
 * hw_fma, hw_scalbn: musl (src/math/fma.c, scalbn.c), MIT license:
 *   Copyright (c) 2005-2020 Rich Felker, et al.
 *   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 *   documentation files (the "Software"), to deal in the Software without restriction, including without limitation
 *   the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
 *   to permit persons to whom the Software is furnished to do so, subject to the following conditions: The above
 *   copyright notice and this permission notice shall be included in all copies or substantial portions of the
 *   Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT
 *   LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT
 *   SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 *   OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 *   DEALINGS IN THE SOFTWARE.
 * hw_log1p, hw_log1pf: fdlibm as in glibc 2.28 (sysdeps/ieee754/dbl-64/s_log1p.c, flt-32/s_log1pf.c):
 *   Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
 *   Developed at SunPro, a Sun Microsystems, Inc. business. Permission to use, copy, modify, and distribute this
 *   software is freely granted, provided that this notice is preserved.
 *   (log1p modified by Naohiko Shimizu/Tokai University, Japan 1997/08/25, for performance improvement on
 *   pipelined processors; log1pf conversion to float by Ian Lance Taylor, Cygnus Support.)
 * hw_expf, hw_logf: single precision only (Cody-Waite reduction and polynomials), written for this library.
 */
#include <float.h>
#include <stdint.h>
#include <string.h>

#include "hw_math.h"

/* musl code kept as written */
#pragma GCC diagnostic ignored "-Wparentheses"

/* ---------- hw_scalbn (musl) ---------- */

double hw_scalbn(double x, int n)
{
	union {double f; uint64_t i;} u;
	double y = x;

	if (n > 1023) {
		y *= 0x1p1023;
		n -= 1023;
		if (n > 1023) {
			y *= 0x1p1023;
			n -= 1023;
			if (n > 1023)
				n = 1023;
		}
	} else if (n < -1022) {
		/* make sure final n < -53 to avoid double
		   rounding in the subnormal range */
		y *= 0x1p-1022 * 0x1p53;
		n += 1022 - 53;
		if (n < -1022) {
			y *= 0x1p-1022 * 0x1p53;
			n += 1022 - 53;
			if (n < -1022)
				n = -1022;
		}
	}
	u.i = (uint64_t)(0x3ff+n)<<52;
	x = y * u.f;
	return x;
}

/* ---------- hw_fma (musl) ---------- */

#define ASUINT64(x) ((union {double f; uint64_t i;}){x}).i
#define ZEROINFNAN (0x7ff-0x3ff-52-1)

struct num { uint64_t m; int e; int sign; };

static struct num normalize(double x)
{
	uint64_t ix = ASUINT64(x);
	int e = ix>>52;
	int sign = e & 0x800;
	e &= 0x7ff;
	if (!e) {
		ix = ASUINT64(x*0x1p63);
		e = ix>>52 & 0x7ff;
		e = e ? e-63 : 0x800;
	}
	ix &= (1ull<<52)-1;
	ix |= 1ull<<52;
	ix <<= 1;
	e -= 0x3ff + 52 + 1;
	return (struct num){ix,e,sign};
}

static void mul(uint64_t *hi, uint64_t *lo, uint64_t x, uint64_t y)
{
	uint64_t t1,t2,t3;
	uint64_t xlo = (uint32_t)x, xhi = x>>32;
	uint64_t ylo = (uint32_t)y, yhi = y>>32;

	t1 = xlo*ylo;
	t2 = xlo*yhi + xhi*ylo;
	t3 = xhi*yhi;
	*lo = t1 + (t2<<32);
	*hi = t3 + (t2>>32) + (t1 > *lo);
}

double hw_fma(double x, double y, double z)
{
	/* normalize so top 10bits and last bit are 0 */
	struct num nx, ny, nz;
	nx = normalize(x);
	ny = normalize(y);
	nz = normalize(z);

	if (nx.e >= ZEROINFNAN || ny.e >= ZEROINFNAN)
		return x*y + z;
	if (nz.e >= ZEROINFNAN) {
		if (nz.e > ZEROINFNAN) /* z==0 */
			return x*y;
		return z;
	}

	/* mul: r = x*y */
	uint64_t rhi, rlo, zhi, zlo;
	mul(&rhi, &rlo, nx.m, ny.m);
	/* either top 20 or 21 bits of rhi and last 2 bits of rlo are 0 */

	/* align exponents */
	int e = nx.e + ny.e;
	int d = nz.e - e;
	/* shift bits z<<=kz, r>>=kr, so kz+kr == d, set e = e+kr (== ez-kz) */
	if (d > 0) {
		if (d < 64) {
			zlo = nz.m<<d;
			zhi = nz.m>>64-d;
		} else {
			zlo = 0;
			zhi = nz.m;
			e = nz.e - 64;
			d -= 64;
			if (d == 0) {
			} else if (d < 64) {
				rlo = rhi<<64-d | rlo>>d | !!(rlo<<64-d);
				rhi = rhi>>d;
			} else {
				rlo = 1;
				rhi = 0;
			}
		}
	} else {
		zhi = 0;
		d = -d;
		if (d == 0) {
			zlo = nz.m;
		} else if (d < 64) {
			zlo = nz.m>>d | !!(nz.m<<64-d);
		} else {
			zlo = 1;
		}
	}

	/* add */
	int sign = nx.sign^ny.sign;
	int samesign = !(sign^nz.sign);
	int nonzero = 1;
	if (samesign) {
		/* r += z */
		rlo += zlo;
		rhi += zhi + (rlo < zlo);
	} else {
		/* r -= z */
		uint64_t t = rlo;
		rlo -= zlo;
		rhi = rhi - zhi - (t < rlo);
		if (rhi>>63) {
			rlo = -rlo;
			rhi = -rhi-!!rlo;
			sign = !sign;
		}
		nonzero = !!rhi;
	}

	/* set rhi to top 63bit of the result (last bit is sticky) */
	if (nonzero) {
		e += 64;
		d = __builtin_clzll(rhi)-1;
		/* note: d > 0 */
		rhi = rhi<<d | rlo>>64-d | !!(rlo<<d);
	} else if (rlo) {
		d = __builtin_clzll(rlo)-1;
		if (d < 0)
			rhi = rlo>>1 | (rlo&1);
		else
			rhi = rlo<<d;
	} else {
		/* exact +-0 */
		return x*y + z;
	}
	e -= d;

	/* convert to double */
	int64_t i = rhi; /* i is in [1<<62,(1<<63)-1] */
	if (sign)
		i = -i;
	double r = i; /* |r| is in [0x1p62,0x1p63] */

	if (e < -1022-62) {
		/* result is subnormal before rounding */
		if (e == -1022-63) {
			double c = 0x1p63;
			if (sign)
				c = -c;
			if (r == c) {
				/* min normal after rounding, underflow depends
				   on arch behaviour which can be imitated by
				   a double to float conversion */
				float fltmin = 0x0.ffffff8p-63*FLT_MIN * r;
				return DBL_MIN/FLT_MIN * fltmin;
			}
			/* one bit is lost when scaled, add another top bit to
			   only round once at conversion if it is inexact */
			if (rhi << 53) {
				i = rhi>>1 | (rhi&1) | 1ull<<62;
				if (sign)
					i = -i;
				r = i;
				r = 2*r - c; /* remove top bit */

				/* raise underflow portably, such that it
				   cannot be optimized away */
				{
					double tiny = DBL_MIN/FLT_MIN * r;
					r += (double)(tiny*tiny) * (r-r);
				}
			}
		} else {
			/* only round once when scaled */
			d = 10;
			i = ( rhi>>d | !!(rhi<<64-d) ) << d;
			if (sign)
				i = -i;
			r = i;
		}
	}
	return hw_scalbn(r, e);
}

/* ---------- hw_log1p, hw_log1pf (fdlibm, glibc 2.28) ---------- */

static inline int32_t high_word(double x) { uint64_t u; memcpy(&u, &x, 8); return (int32_t)(u >> 32); }
static inline double with_high_word(double x, int32_t h)
{
  uint64_t u;
  memcpy(&u, &x, 8);
  u = (u & 0xffffffffu) | ((uint64_t)(uint32_t)h << 32);
  memcpy(&x, &u, 8);
  return x;
}
static inline int32_t float_word(float x) { int32_t u; memcpy(&u, &x, 4); return u; }
static inline float from_float_word(int32_t u) { float x; memcpy(&x, &u, 4); return x; }

static const double
  ln2_hi = 6.93147180369123816490e-01,  /* 3fe62e42 fee00000 */
  ln2_lo = 1.90821492927058770002e-10,  /* 3dea39ef 35793c76 */
  two54 = 1.80143985094819840000e+16,   /* 43500000 00000000 */
  Lp[] = { 0.0, 6.666666666666735130e-01, /* 3FE55555 55555593 */
	   3.999999999940941908e-01, /* 3FD99999 9997FA04 */
	   2.857142874366239149e-01, /* 3FD24924 94229359 */
	   2.222219843214978396e-01, /* 3FCC71C5 1D8E78AF */
	   1.818357216161805012e-01, /* 3FC74664 96CB03DE */
	   1.531383769920937332e-01, /* 3FC39A09 D078C69F */
	   1.479819860511658591e-01 }; /* 3FC2F112 DF3E5244 */

static const double zero = 0.0;

double
hw_log1p (double x)
{
  double hfsq, f, c = 0, s, z, R, u, z2, z4, z6, R1, R2, R3, R4;
  int32_t k, hx, hu = 0, ax;

  hx = high_word (x);
  ax = hx & 0x7fffffff;

  k = 1;
  if (hx < 0x3FDA827A)                          /* x < 0.41422  */
    {
      if (ax >= 0x3ff00000)           /* x <= -1.0 */
	{
	  if (x == -1.0)
	    return -two54 / zero;               /* log1p(-1)=-inf */
	  else
	    return (x - x) / (x - x);           /* log1p(x<-1)=NaN */
	}
      if (ax < 0x3e200000)           /* |x| < 2**-29 */
	{
	  if (ax < 0x3c900000)                  /* |x| < 2**-54 */
	    return x;
	  else
	    return x - x * x * 0.5;
	}
      if (hx > 0 || hx <= ((int32_t) 0xbfd2bec3))
	{
	  k = 0; f = x; hu = 1;
	}                       /* -0.2929<x<0.41422 */
    }
  else if (hx >= 0x7ff00000)
    return x + x;
  if (k != 0)
    {
      if (hx < 0x43400000)
	{
	  u = 1.0 + x;
	  hu = high_word (u);
	  k = (hu >> 20) - 1023;
	  c = (k > 0) ? 1.0 - (u - x) : x - (u - 1.0); /* correction term */
	  c /= u;
	}
      else
	{
	  u = x;
	  hu = high_word (u);
	  k = (hu >> 20) - 1023;
	  c = 0;
	}
      hu &= 0x000fffff;
      if (hu < 0x6a09e)
	{
	  u = with_high_word (u, hu | 0x3ff00000);   /* normalize u */
	}
      else
	{
	  k += 1;
	  u = with_high_word (u, hu | 0x3fe00000);   /* normalize u/2 */
	  hu = (0x00100000 - hu) >> 2;
	}
      f = u - 1.0;
    }
  hfsq = 0.5 * f * f;
  if (hu == 0)          /* |f| < 2**-20 */
    {
      if (f == zero)
	{
	  if (k == 0)
	    return zero;
	  else
	    {
	      c += k * ln2_lo; return k * ln2_hi + c;
	    }
	}
      R = hfsq * (1.0 - 0.66666666666666666 * f);
      if (k == 0)
	return f - R;
      else
	return k * ln2_hi - ((R - (k * ln2_lo + c)) - f);
    }
  s = f / (2.0 + f);
  z = s * s;
  R1 = z * Lp[1]; z2 = z * z;
  R2 = Lp[2] + z * Lp[3]; z4 = z2 * z2;
  R3 = Lp[4] + z * Lp[5]; z6 = z4 * z2;
  R4 = Lp[6] + z * Lp[7];
  R = R1 + z2 * R2 + z4 * R3 + z6 * R4;
  if (k == 0)
    return f - (hfsq - s * (hfsq + R));
  else
    return k * ln2_hi - ((hfsq - (s * (hfsq + R) + (k * ln2_lo + c))) - f);
}

static const float
ln2_hif =   6.9313812256e-01,	/* 0x3f317180 */
ln2_lof =   9.0580006145e-06,	/* 0x3717f7d1 */
two25 =    3.355443200e+07,	/* 0x4c000000 */
Lp1 = 6.6666668653e-01,	/* 3F2AAAAB */
Lp2 = 4.0000000596e-01,	/* 3ECCCCCD */
Lp3 = 2.8571429849e-01, /* 3E924925 */
Lp4 = 2.2222198546e-01, /* 3E638E29 */
Lp5 = 1.8183572590e-01, /* 3E3A3325 */
Lp6 = 1.5313838422e-01, /* 3E1CD04F */
Lp7 = 1.4798198640e-01; /* 3E178897 */

static const float zerof = 0.0;

float
hw_log1pf(float x)
{
	float hfsq,f,c = 0,s,z,R,u;
	int32_t k,hx,hu = 0,ax;

	hx = float_word(x);
	ax = hx&0x7fffffff;

	k = 1;
	if (hx < 0x3ed413d7) {			/* x < 0.41422  */
	    if(ax>=0x3f800000) {		/* x <= -1.0 */
		if(x==(float)-1.0) return -two25/zerof; /* log1p(-1)=-inf */
		else return (x-x)/(x-x);	/* log1p(x<-1)=NaN */
	    }
	    if(ax<0x31000000) {			/* |x| < 2**-29 */
		if (ax<0x24800000)		/* |x| < 2**-54 */
		    return x;
		else
		    return x - x*x*(float)0.5;
	    }
	    if(hx>0||hx<=((int32_t)0xbe95f61f)) {
		k=0;f=x;hu=1;}	/* -0.2929<x<0.41422 */
	}
	if (hx >= 0x7f800000) return x+x;
	if(k!=0) {
	    if(hx<0x5a000000) {
		u  = (float)1.0+x;
		hu = float_word(u);
		k  = (hu>>23)-127;
		/* correction term */
		c  = (k>0)? (float)1.0-(u-x):x-(u-(float)1.0);
		c /= u;
	    } else {
		u  = x;
		hu = float_word(u);
		k  = (hu>>23)-127;
		c  = 0;
	    }
	    hu &= 0x007fffff;
	    if(hu<0x3504f7) {
		u = from_float_word(hu|0x3f800000);/* normalize u */
	    } else {
		k += 1;
		u = from_float_word(hu|0x3f000000);	/* normalize u/2 */
		hu = (0x00800000-hu)>>2;
	    }
	    f = u-(float)1.0;
	}
	hfsq=(float)0.5*f*f;
	if(hu==0) {	/* |f| < 2**-20 */
	    if(f==zerof) {
		if(k==0) return zerof;
		else {c += k*ln2_lof; return k*ln2_hif+c;}
	    }
	    R = hfsq*((float)1.0-(float)0.66666666666666666*f);
	    if(k==0) return f-R; else
		     return k*ln2_hif-((R-(k*ln2_lof+c))-f);
	}
	s = f/((float)2.0+f);
	z = s*s;
	R = z*(Lp1+z*(Lp2+z*(Lp3+z*(Lp4+z*(Lp5+z*(Lp6+z*Lp7))))));
	if (k == 0)
	  return f - (hfsq - s * (hfsq + R));
	else
	  return k * ln2_hif - ((hfsq - (s * (hfsq + R) + (k * ln2_lof + c))) - f);
}

/* ---------- hw_expf, hw_logf (single precision) ---------- */

static inline uint32_t hwm_asuint(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float hwm_asfloat(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* expf and logf in single precision only, without double, so that a processor whose FPU has no double (ESP32-P4)
 * computes them as fast as the others, with the same bits. Error at most 3 ulp for expf, 2 ulp for logf (Cody-Waite
 * reduction, polynomials of degree 6 and 9). */
float hw_expf(float x)
{
    if (!(x == x))
        return x + x;
    if (x > 0x1.62e42ep6f)
        return hwm_asfloat(0x7f800000u);
    if (x < -0x1.9fe368p6f)
        return 0.0f;
    const float kf = (x * 0x1.715476p+0f + 0x1.8p23f) - 0x1.8p23f;   /* round(x / ln 2) */
    const int k = (int)kf;
    const float r = (x - kf * 0x1.62e400p-1f) - kf * 0x1.7f7d1cp-20f;   /* |r| <= ln 2 / 2 */
    float p = 0x1.6c16c2p-10f;   /* Taylor series of exp to degree 6 */
    p = p * r + 0x1.111112p-7f;
    p = p * r + 0x1.555556p-5f;
    p = p * r + 0x1.555556p-3f;
    p = p * r + 0.5f;
    p = p * r + 1.0f;
    p = p * r + 1.0f;
    /* p * 2^k in two factors, so that k from -150 to 128 neither overflows nor underflows on the way */
    const int k1 = k / 2, k2 = k - k1;
    return p * hwm_asfloat((uint32_t)(k1 + 127) << 23) * hwm_asfloat((uint32_t)(k2 + 127) << 23);
}

float hw_logf(float x)
{
    uint32_t ix = hwm_asuint(x);
    int sub = 0;
    if (ix == 0x3f800000u)
        return 0.0f;
    if (ix - 0x00800000u >= 0x7f800000u - 0x00800000u) {
        if (ix * 2 == 0)
            return hwm_asfloat(0xff800000u);   /* -inf */
        if (ix == 0x7f800000u)
            return x;
        if ((ix & 0x80000000u) || ix * 2 >= 0xff000000u)
            return (x - x) / (x - x);
        ix = hwm_asuint(x * 0x1p23f);   /* subnormal: scaled, exponent corrected below */
        sub = 23;
    }
    /* x = 2^e m, m in [sqrt(1/2), sqrt(2)) */
    int e = (int)(ix >> 23) - 127 - sub;
    uint32_t mi = (ix & 0x007fffffu) | 0x3f800000u;
    if (mi > 0x3fb504f3u) {
        mi -= 0x00800000u;
        e++;
    }
    const float f = hwm_asfloat(mi) - 1.0f, sd = f / (2.0f + f), s2 = sd * sd;
    /* log m = 2 atanh(sd) = 2 (sd + sd^3 / 3 + ... + sd^9 / 9), |sd| <= 0.1716 */
    float q = 0x1.c71c72p-4f;
    q = q * s2 + 0x1.24924ap-3f;
    q = q * s2 + 0x1.99999ap-3f;
    q = q * s2 + 0x1.555556p-2f;
    const float lm = 2.0f * sd + 2.0f * sd * s2 * q;
    const float ef = (float)e;
    return ef * 0x1.62e400p-1f + (ef * 0x1.7f7d1cp-20f + lm);
}


