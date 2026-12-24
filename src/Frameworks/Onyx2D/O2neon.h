// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
// NEON for the span loops of premultiplied 8 bit pixels. Each routine handles whole blocks and returns how many
// pixels it did, the caller's scalar loop does the rest. Results are the same bytes as the scalar arithmetic.
#ifndef O2NEON_H
#define O2NEON_H
#if defined(__ARM_NEON) && defined(__LITTLE_ENDIAN__) && !defined(O2_NO_NEON)
#include <arm_neon.h>
#include <stdint.h>
#define O2_NEON 1

// x*y/255 rounded, the same as Mul8x2
static inline uint8x8_t o2n_muldiv255(uint8x8_t x,uint8x8_t y){
   uint16x8_t t=vmull_u8(x,y);
   return vraddhn_u16(t,vrshrq_n_u16(t,8));
}

// source over of premultiplied pixels
static inline uint8x8x4_t o2n_over(uint8x8x4_t s,uint8x8x4_t d){
   uint8x8_t inverse=vmvn_u8(s.val[3]);

   for(int c=0;c<4;c++)
    s.val[c]=vqadd_u8(s.val[c],o2n_muldiv255(d.val[c],inverse));
   return s;
}

// s*coverage/256 + d*(256-coverage)/256, coverage is 1 to 255
static inline uint8x8x4_t o2n_lerp(uint8x8x4_t s,uint8x8x4_t d,uint8x8_t coverage,uint8x8_t inverse){
   for(int c=0;c<4;c++)
    s.val[c]=vqadd_u8(vshrn_n_u16(vmull_u8(s.val[c],coverage),8),vshrn_n_u16(vmull_u8(d.val[c],inverse),8));
   return s;
}

// writes the result over dst, pixels with no source alpha leave dst alone
static inline int o2n_sover(const void *src,void *dst,int length){
   const uint8_t *s=src;
   uint8_t       *d=dst;
   int            done=0;

   for(;done+8<=length;done+=8,s+=32,d+=32){
    uint8x8x4_t sp=vld4_u8(s);
    uint64_t    alpha=vget_lane_u64(vreinterpret_u64_u8(sp.val[3]),0);

    if(alpha==0)
     continue;
    if(alpha==~0ull){
     vst4_u8(d,sp);
     continue;
    }
    uint8x8x4_t dp=vld4_u8(d);
    uint8x8x4_t r=o2n_over(sp,dp);
    uint8x8_t   empty=vceq_u8(sp.val[3],vdup_n_u8(0));

    for(int c=0;c<4;c++)
     r.val[c]=vbsl_u8(empty,dp.val[c],r.val[c]);
    vst4_u8(d,r);
   }
   return done;
}

// source over with partial coverage, the result goes to dst
static inline int o2n_sover_coverage(const void *src,void *dst,unsigned coverage,int length){
   const uint8_t *s=src;
   uint8_t       *d=dst;
   int            done=0;

   if(coverage==0 || coverage>255)
    return 0;
   uint8x8_t cov=vdup_n_u8(coverage),inverse=vdup_n_u8(256-coverage);

   for(;done+8<=length;done+=8,s+=32,d+=32){
    uint8x8x4_t dp=vld4_u8(d);

    vst4_u8(d,o2n_lerp(o2n_over(vld4_u8(s),dp),dp,cov,inverse));
   }
   return done;
}

// dst = src*coverage + dst*(1-coverage)
static inline int o2n_copy_coverage(const void *src,void *dst,unsigned coverage,int length){
   const uint8_t *s=src;
   uint8_t       *d=dst;
   int            done=0;

   if(coverage==0 || coverage>255)
    return 0;
   uint8x8_t cov=vdup_n_u8(coverage),inverse=vdup_n_u8(256-coverage);

   for(;done+8<=length;done+=8,s+=32,d+=32)
    vst4_u8(d,o2n_lerp(vld4_u8(s),vld4_u8(d),cov,inverse));
   return done;
}

// source over, the result replaces src, which is how the normal blend span works
static inline int o2n_blend_normal(void *src,const void *dst,int length){
   uint8_t       *s=src;
   const uint8_t *d=dst;
   int            done=0;

   for(;done+8<=length;done+=8,s+=32,d+=32)
    vst4_u8(s,o2n_over(vld4_u8(s),vld4_u8(d)));
   return done;
}

// one colour over a span
static inline int o2n_fill_over(void *dst,uint32_t pixel,int length){
   uint8_t    *d=dst;
   int         done=0;
   uint8x8x4_t s={{vdup_n_u8(pixel),vdup_n_u8(pixel>>8),vdup_n_u8(pixel>>16),vdup_n_u8(pixel>>24)}};

   for(;done+8<=length;done+=8,d+=32)
    vst4_u8(d,o2n_over(s,vld4_u8(d)));
   return done;
}

// one row of the image at half size, each pixel the mean of two from each of two rows
static inline int o2n_halve(const void *row0,const void *row1,void *dst,int length){
   const uint8_t *a=row0,*b=row1;
   uint8_t       *d=dst;
   int            done=0;

   for(;done+8<=length;done+=8,a+=64,b+=64,d+=32){
    uint8x16x4_t p=vld4q_u8(a),q=vld4q_u8(b);
    uint8x8x4_t  r;

    for(int c=0;c<4;c++)
     r.val[c]=vrshrn_n_u16(vpadalq_u8(vpaddlq_u8(p.val[c]),q.val[c]),2);
    vst4_u8(d,r);
   }
   return done;
}

// one bilinear pixel from two pairs of neighbours, weights are 1/256 ths, each product truncated as the scalar code does
static inline uint32_t o2n_bilinear(uint32x2_t top,uint32x2_t bottom,unsigned fu,unsigned fv){
   uint16x8_t weight=vcombine_u16(vdup_n_u16(256-fu),vdup_n_u16(fu));
   uint16x8_t t=vshrq_n_u16(vmulq_u16(vmovl_u8(vreinterpret_u8_u32(top)),weight),8);
   uint16x8_t b=vshrq_n_u16(vmulq_u16(vmovl_u8(vreinterpret_u8_u32(bottom)),weight),8);
   // left and right of each row added
   uint16x4_t c0=vmin_u16(vadd_u16(vget_low_u16(t),vget_high_u16(t)),vdup_n_u16(255));
   uint16x4_t c1=vmin_u16(vadd_u16(vget_low_u16(b),vget_high_u16(b)),vdup_n_u16(255));
   uint16x4_t r=vadd_u16(vshr_n_u16(vmul_n_u16(c0,256-fv),8),vshr_n_u16(vmul_n_u16(c1,fv),8));

   return vget_lane_u32(vreinterpret_u32_u8(vqmovn_u16(vcombine_u16(r,r))),0);
}

// a bilinear span that stays on two rows, u and du are image x in 1/256 ths
static inline void o2n_bilinear_row(const uint32_t *row0,const uint32_t *row1,int width,double u,double du,unsigned fv,uint32_t *out,int length){
   for(int i=0;i<length;i++,u+=du){
    int      fixed=u;
    int      x=fixed>>8;
    unsigned fu=fixed&0xFF;
    uint32x2_t top,bottom;

    if(x>=0 && x<width-1){
     top=vld1_u32(row0+x);
     bottom=vld1_u32(row1+x);
    }
    else {
     int left=x<0?0:(x>width-1?width-1:x);
     int right=x+1<0?0:(x+1>width-1?width-1:x+1);

     top=vset_lane_u32(row0[right],vdup_n_u32(row0[left]),1);
     bottom=vset_lane_u32(row1[right],vdup_n_u32(row1[left]),1);
    }
    out[i]=o2n_bilinear(top,bottom,fu,fv);
   }
}
#endif
#endif
