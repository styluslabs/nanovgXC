// nanovg_sw_simd.h - optional SIMD code for nanovg_sw
// Usage: #define NVGSW_SIMD before including nanovg_sw.h w/ NANOVG_SW_IMPLEMENTATION; nanovg_sw.h then includes this
//  file (in its implementation section - it uses nanovg_sw's internal types and functions)
// Provides (if available for the target - defines SWNVG_SIMD_ROWS):
// - swnvg__blendRowSRGB(dst, cover, count, src): blend row of count pixels w/ coverage cover[i], w/o sRGB-aware
//  blending; same result as swnvg__blendSRGB for each pixel w/ cover > 0 (pixels w/ cover == 0 unchanged).  Used for
//  solid color fills and atlas text: sRGB off, 1080p/4K single thread vs per-pixel: big translucent fills 0.55x,
//  text 0.5-0.85x, small paths 0.8x, handwriting pages ~0.95x
// Implementations: SSE2 (x86-64; also MSVC).  TODO: NEON
// Why intrinsics: compilers don't vectorize the per-pixel blend loop usefully - GCC only at -O3, Clang only
//  partially, and most blending (edges, strokes) is short runs where vectorized loops don't pay off (see
//  HANDOFF-perf.md)

#ifndef NANOVG_SW_SIMD_H
#define NANOVG_SW_SIMD_H

#ifndef NANOVG_SW_IMPLEMENTATION
#error "nanovg_sw_simd.h is included by nanovg_sw.h - #define NVGSW_SIMD instead of including it"
#endif

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#define SWNVG_SIMD_ROWS 1
// exact x/255 for 0 <= x <= 255*255 (16-bit lanes)
static SWNVG_INLINE __m128i swnvg__div255x8(__m128i x)
{
  return _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(x, _mm_set1_epi16(1)), _mm_srli_epi16(x, 8)), 8);
}

// 4 pixels per iteration, 16-bit lanes; alpha uses the same formula as color w/ src alpha = 255:
//  (srca*255 + ia*dsta)/255 = srca + (ia*dsta)/255
static SWNVG_INLINE void swnvg__blendRowSRGB(unsigned char* dst, const unsigned char* cover, int count,
    const SWNVGsrc* src)
{
  int i = 0;
  // fully covered w/ opaque color (interior of opaque fills): just store color
  unsigned int full = src->a == 255 ? 0xFFFFFFFFu : 0;
  __m128i spx = _mm_set1_epi32((int)(src->r | src->g << 8 | src->b << 16 | 0xFF000000u));
  __m128i zero = _mm_setzero_si128();
  __m128i c255 = _mm_set1_epi16(255);
  __m128i ca = _mm_set1_epi16((short)src->a);
  __m128i sc = _mm_setr_epi16(src->r, src->g, src->b, 255, src->r, src->g, src->b, 255);
  for(; i + 4 <= count; i += 4) {
    unsigned int c4;
    memcpy(&c4, cover + i, 4);
    if(!c4) continue;
    if(c4 == full) {
      _mm_storeu_si128((__m128i*)(dst + 4*i), spx);
      continue;
    }
    __m128i d = _mm_loadu_si128((const __m128i*)(dst + 4*i));
    __m128i cv = _mm_cvtsi32_si128((int)c4);
    cv = _mm_unpacklo_epi8(cv, cv);
    cv = _mm_unpacklo_epi16(cv, cv);  // each coverage byte repeated 4x (once per channel)
    __m128i slo = swnvg__div255x8(_mm_mullo_epi16(_mm_unpacklo_epi8(cv, zero), ca));  // srca, pixels 0,1
    __m128i shi = swnvg__div255x8(_mm_mullo_epi16(_mm_unpackhi_epi8(cv, zero), ca));  // pixels 2,3
    __m128i olo = swnvg__div255x8(_mm_add_epi16(_mm_mullo_epi16(slo, sc),
        _mm_mullo_epi16(_mm_sub_epi16(c255, slo), _mm_unpacklo_epi8(d, zero))));
    __m128i ohi = swnvg__div255x8(_mm_add_epi16(_mm_mullo_epi16(shi, sc),
        _mm_mullo_epi16(_mm_sub_epi16(c255, shi), _mm_unpackhi_epi8(d, zero))));
    _mm_storeu_si128((__m128i*)(dst + 4*i), _mm_packus_epi16(olo, ohi));
  }
  for(; i < count; ++i) {
    if(cover[i])
      swnvg__blendSRGB(dst + 4*i, cover[i], src);
  }
}
#endif

#endif // NANOVG_SW_SIMD_H
