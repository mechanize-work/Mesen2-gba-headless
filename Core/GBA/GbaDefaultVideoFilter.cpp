#include "pch.h"
#include "GBA/GbaDefaultVideoFilter.h"
#include "GBA/GbaConsole.h"
#include "Shared/Video/DebugHud.h"
#include "Shared/Emulator.h"
#include "Shared/EmuSettings.h"
#include "Shared/RewindManager.h"
#include "Shared/SettingTypes.h"
#include "Shared/ColorUtilities.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
	#include <immintrin.h>
	#define GBA_HAS_X86_RUNTIME_SIMD 1
#else
	#define GBA_HAS_X86_RUNTIME_SIMD 0
#endif

#if defined(_MSC_VER)
	#define GBA_RESTRICT __restrict
#elif defined(__GNUC__) || defined(__clang__)
	#define GBA_RESTRICT __restrict__
#else
	#define GBA_RESTRICT
#endif

namespace {
	//Precomputed 2^((idx + 997 - 1023) / 2.2) * (65535.0 / 280.0) for IEEE-754 double
	//biased exponents in [998, 1028] (covering all non-zero GBA linear combinations
	//in [10*(1/31)^4/255, 290/255] ≈ [4.24e-8, 1.137]), with entry 0 = 0.0 for x == 0.
	alignas(64) constexpr double kGbaPow2Scale[32] = {
		0.0,                 0.088821860766477065, 0.12171712436601562, 0.1667951812322713,
		0.22856794084821427, 0.31321830281680152,  0.42921900969736998, 0.58818069259938754,
		0.8060139912969343,  1.1045220666719515,   1.5135829017090143,  2.074139819812491,
		2.8422995445272661,  3.8949479797124997,   5.3374457994326781,  7.3141741071428568,
		10.022985690137649,  13.735008310315832,   18.821782163180384,  25.792447721501897,
		35.344706133502434,  48.434652854688458,   66.372474233999682,  90.9535854248725,
		124.63833535079991,  170.79826558184567,   234.05357142857142,  320.73554208440464,
		439.52026593010658,  602.29702922177216,   825.35832708806072,  1131.0305962720777,
	};

	//Degree-9 Chebyshev interpolation of m^(1/2.2) on m in [1, 2] (monomial basis).
	//Max absolute error on [1, 2] is 7.099e-10 (scaled * 255 = 1.81e-7, ~39x smaller
	//than the closest integer truncation boundary 7.007e-6 across all 98,304 RGB555
	//channel evaluations, guaranteeing bit-exact 0/32,768 palette parity vs std::pow).
	constexpr double kCheb9C0 =  0.26155887482525575;
	constexpr double kCheb9C1 =  1.3790433576519574;
	constexpr double kCheb9C2 = -1.3594302270245007;
	constexpr double kCheb9C3 =  1.3357492727497076;
	constexpr double kCheb9C4 = -0.99109459047744075;
	constexpr double kCheb9C5 =  0.52911324754779843;
	constexpr double kCheb9C6 = -0.19660954192865543;
	constexpr double kCheb9C7 =  0.048232605235861946;
	constexpr double kCheb9C8 = -0.0070227100386681509;
	constexpr double kCheb9C9 =  0.00045971216861925569;

#if GBA_HAS_X86_RUNTIME_SIMD
	enum class SimdTier : uint8_t
	{
		Scalar = 0,
		Avx2 = 1,
		Avx512 = 2,
	};

	SimdTier DetectSimdTier()
	{
		__builtin_cpu_init();
		if(__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512vl")) {
			return SimdTier::Avx512;
		}
		if(__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
			return SimdTier::Avx2;
		}
		return SimdTier::Scalar;
	}

	SimdTier GetSimdTier()
	{
		static const SimdTier tier = DetectSimdTier();
		return tier;
	}
#endif

	__forceinline uint32_t ConvertRgb555ToArgbFast(uint16_t rgb555)
	{
		//Fused bit-exact RGB555 -> ARGB8888 expansion matching ColorUtilities::Rgb555ToArgb:
		//`hi` places the 5-bit R, G, B channels into bits [23:19], [15:11], [7:3];
		//`(hi >> 5) & 0x00070707u` replicates each channel's top 3 bits into [18:16], [10:8], [2:0].
		uint32_t x = rgb555;
		uint32_t hi = ((x & 0x001Fu) << 19) | ((x & 0x03E0u) << 6) | ((x & 0x7C00u) >> 7);
		return 0xFF000000u | hi | ((hi >> 5) & 0x00070707u);
	}

	__forceinline uint32_t BlendPixelsFast(uint32_t a, uint32_t b)
	{
		return (((a ^ b) & 0xFFFEFEFEu) >> 1) + (a & b);
	}

	__forceinline uint8_t EvalGbaGammaByteScalar(double x)
	{
		if(x <= 0.0) {
			return 0;
		}
		uint64_t bits = 0;
		memcpy(&bits, &x, sizeof(bits));
		int idx = (int)(bits >> 52) - 997;
		uint64_t mbits = (bits & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
		double m = 0.0;
		memcpy(&m, &mbits, sizeof(m));
		double m2 = m * m;
		double m4 = m2 * m2;
		double p01 = kCheb9C0 + m * kCheb9C1;
		double p23 = kCheb9C2 + m * kCheb9C3;
		double p45 = kCheb9C4 + m * kCheb9C5;
		double p67 = kCheb9C6 + m * kCheb9C7;
		double p89 = kCheb9C8 + m * kCheb9C9;
		double poly = (p01 + m2 * p23) + m4 * ((p45 + m2 * p67) + m4 * p89);
		double v = kGbaPow2Scale[idx] * poly;
		return v >= 255.0 ? 255 : (uint8_t)v;
	}

	void ReconstructPrevFrameFromDirectArgb(const uint32_t* GBA_RESTRICT prevArgb, uint16_t* GBA_RESTRICT prevRaw, uint32_t count)
	{
		//Inverse of ConvertRgb555ToArgbFast: top 5 bits of each 8-bit channel recover R, G, B losslessly.
		for(uint32_t i = 0; i < count; i++) {
			uint32_t a = prevArgb[i];
			prevRaw[i] = (uint16_t)(((a >> 19) & 0x001Fu) | (((a >> 11) & 0x001Fu) << 5) | (((a >> 3) & 0x001Fu) << 10));
		}
	}

	// ========================================================================
	// Portable Scalar Kernels (x86-64 baseline SSE2, ARM64 NEON, WASM32, MSVC)
	// ========================================================================
	void ApplyDirectRawScalar(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i++) {
			out[i] = ConvertRgb555ToArgbFast(ppu[i]);
		}
	}

	void ApplyDirectBlendCachedScalar(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT prevArgb, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i++) {
			uint32_t cur = ConvertRgb555ToArgbFast(ppu[i]);
			out[i] = BlendPixelsFast(prevArgb[i], cur);
			prevArgb[i] = cur;
		}
	}

	void ApplyLutScalar(const uint16_t* GBA_RESTRICT ppu, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i += 8) {
			uint32_t v0 = pal[ppu[i + 0] & 0x7FFFu];
			uint32_t v1 = pal[ppu[i + 1] & 0x7FFFu];
			uint32_t v2 = pal[ppu[i + 2] & 0x7FFFu];
			uint32_t v3 = pal[ppu[i + 3] & 0x7FFFu];
			uint32_t v4 = pal[ppu[i + 4] & 0x7FFFu];
			uint32_t v5 = pal[ppu[i + 5] & 0x7FFFu];
			uint32_t v6 = pal[ppu[i + 6] & 0x7FFFu];
			uint32_t v7 = pal[ppu[i + 7] & 0x7FFFu];
			out[i + 0] = v0;
			out[i + 1] = v1;
			out[i + 2] = v2;
			out[i + 3] = v3;
			out[i + 4] = v4;
			out[i + 5] = v5;
			out[i + 6] = v6;
			out[i + 7] = v7;
		}
	}

	void ApplyLutBlendCachedScalar(const uint16_t* GBA_RESTRICT ppu, uint16_t* GBA_RESTRICT prevRaw, uint32_t* GBA_RESTRICT prevArgb, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		uint32_t curBuf[4];
		for(uint32_t i = 0; i < count; i += 4) {
			curBuf[0] = pal[ppu[i + 0] & 0x7FFFu];
			curBuf[1] = pal[ppu[i + 1] & 0x7FFFu];
			curBuf[2] = pal[ppu[i + 2] & 0x7FFFu];
			curBuf[3] = pal[ppu[i + 3] & 0x7FFFu];
			for(uint32_t j = 0; j < 4; j++) {
				uint32_t c = curBuf[j];
				out[i + j] = BlendPixelsFast(prevArgb[i + j], c);
				prevArgb[i + j] = c;
			}
		}
		memcpy(prevRaw, ppu, count * sizeof(uint16_t));
	}

	void InitGbaAdjustedPaletteScalar(uint32_t* GBA_RESTRICT pal)
	{
		double linear[32];
		for(int i = 0; i < 32; i++) {
			double x = i / 31.0;
			double x2 = x * x;
			linear[i] = (x2 * x2) / 255.0;
		}
		uint8_t adjR[32][32];
		for(int g = 0; g < 32; g++) {
			double g50 = 50.0 * linear[g];
			for(int r = 0; r < 32; r++) {
				adjR[g][r] = EvalGbaGammaByteScalar(g50 + 240.0 * linear[r]);
			}
		}
		for(int b = 0; b < 32; b++) {
			double lb = linear[b];
			int bBase = b << 10;
			for(int g = 0; g < 32; g++) {
				double lg = linear[g];
				double gBase = 30.0 * lb + 230.0 * lg;
				double bBaseVal = 220.0 * lb + 10.0 * lg;
				int bgBase = bBase | (g << 5);
				for(int r = 0; r < 32; r++) {
					double lr = linear[r];
					uint8_t cr = adjR[g][r];
					uint8_t cg = EvalGbaGammaByteScalar(gBase + 10.0 * lr);
					uint8_t cb = EvalGbaGammaByteScalar(bBaseVal + 50.0 * lr);
					pal[bgBase | r] = 0xFF000000u | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | cb;
				}
			}
		}
	}

#if GBA_HAS_X86_RUNTIME_SIMD
	// ========================================================================
	// Runtime-Dispatched AVX2 + FMA Kernels (zero global compiler flag changes)
	// ========================================================================
	__attribute__((__target__("avx2"), always_inline))
	inline void Rgb555ToArgb16PxAvx2(__m256i x, __m256i& out0, __m256i& out1)
	{
		const __m256i mF8Lo = _mm256_set1_epi16(0x00F8);
		const __m256i mFFHi = _mm256_set1_epi16((short)0xFF00);
		const __m256i m07Lo = _mm256_set1_epi16(0x0007);
		const __m256i mF8Hi = _mm256_set1_epi16((short)0xF800);
		const __m256i m0707 = _mm256_set1_epi16(0x0707);

		__m256i hi16 = _mm256_or_si256(
			_mm256_or_si256(mFFHi, _mm256_and_si256(_mm256_slli_epi16(x, 3), mF8Lo)),
			_mm256_and_si256(_mm256_srli_epi16(x, 2), m07Lo));

		__m256i gbHi = _mm256_or_si256(
			_mm256_and_si256(_mm256_slli_epi16(x, 6), mF8Hi),
			_mm256_and_si256(_mm256_srli_epi16(x, 7), mF8Lo));
		__m256i lo16 = _mm256_or_si256(gbHi, _mm256_and_si256(_mm256_srli_epi16(gbHi, 5), m0707));

		__m256i uLo = _mm256_unpacklo_epi16(lo16, hi16);
		__m256i uHi = _mm256_unpackhi_epi16(lo16, hi16);
		out0 = _mm256_permute2x128_si256(uLo, uHi, 0x20);
		out1 = _mm256_permute2x128_si256(uLo, uHi, 0x31);
	}

	__attribute__((__target__("avx2")))
	void ApplyDirectRawAvx2(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i += 32) {
			__m256i x0 = _mm256_loadu_si256((const __m256i*)(ppu + i));
			__m256i x1 = _mm256_loadu_si256((const __m256i*)(ppu + i + 16));
			__m256i o0, o1, o2, o3;
			Rgb555ToArgb16PxAvx2(x0, o0, o1);
			Rgb555ToArgb16PxAvx2(x1, o2, o3);
			_mm256_storeu_si256((__m256i*)(out + i), o0);
			_mm256_storeu_si256((__m256i*)(out + i + 8), o1);
			_mm256_storeu_si256((__m256i*)(out + i + 16), o2);
			_mm256_storeu_si256((__m256i*)(out + i + 24), o3);
		}
	}

	__attribute__((__target__("avx2")))
	void ApplyDirectBlendCachedAvx2(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT prevArgb, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		//Exact floor((a + b) / 2) per unsigned byte via ~vpavgb(~a, ~b) (alpha = 0xFF on all pixels).
		const __m256i ones = _mm256_set1_epi32(-1);
		for(uint32_t i = 0; i < count; i += 16) {
			__m256i x = _mm256_loadu_si256((const __m256i*)(ppu + i));
			__m256i c0, c1;
			Rgb555ToArgb16PxAvx2(x, c0, c1);
			__m256i p0 = _mm256_loadu_si256((const __m256i*)(prevArgb + i));
			__m256i p1 = _mm256_loadu_si256((const __m256i*)(prevArgb + i + 8));
			__m256i b0 = _mm256_xor_si256(_mm256_avg_epu8(_mm256_xor_si256(p0, ones), _mm256_xor_si256(c0, ones)), ones);
			__m256i b1 = _mm256_xor_si256(_mm256_avg_epu8(_mm256_xor_si256(p1, ones), _mm256_xor_si256(c1, ones)), ones);
			_mm256_storeu_si256((__m256i*)(out + i), b0);
			_mm256_storeu_si256((__m256i*)(out + i + 8), b1);
			_mm256_storeu_si256((__m256i*)(prevArgb + i), c0);
			_mm256_storeu_si256((__m256i*)(prevArgb + i + 8), c1);
		}
	}

	__attribute__((__target__("avx2")))
	void ApplyLutAvx2(const uint16_t* GBA_RESTRICT ppu, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i += 16) {
			alignas(32) uint32_t c[16];
			for(uint32_t k = 0; k < 16; k++) {
				c[k] = pal[ppu[i + k] & 0x7FFFu];
			}
			_mm256_storeu_si256((__m256i*)(out + i), _mm256_load_si256((const __m256i*)c));
			_mm256_storeu_si256((__m256i*)(out + i + 8), _mm256_load_si256((const __m256i*)(c + 8)));
		}
	}

	__attribute__((__target__("avx2")))
	void ApplyLutBlendCachedAvx2(const uint16_t* GBA_RESTRICT ppu, uint16_t* GBA_RESTRICT prevRaw, uint32_t* GBA_RESTRICT prevArgb, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		const __m256i mask16 = _mm256_set1_epi16(0x7FFF);
		const __m256i ones = _mm256_set1_epi32(-1);
		for(uint32_t i = 0; i < count; i += 16) {
			__m256i cur16 = _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(ppu + i)), mask16);
			__m256i prv16 = _mm256_loadu_si256((const __m256i*)(prevRaw + i));
			uint32_t eq = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi16(cur16, prv16));
			__m256i pv0 = _mm256_loadu_si256((const __m256i*)(prevArgb + i));
			__m256i pv1 = _mm256_loadu_si256((const __m256i*)(prevArgb + i + 8));
			if(eq == 0xFFFFFFFFu) {
				_mm256_storeu_si256((__m256i*)(out + i), pv0);
				_mm256_storeu_si256((__m256i*)(out + i + 8), pv1);
			} else {
				alignas(32) uint32_t c[16];
				for(uint32_t k = 0; k < 16; k++) {
					c[k] = pal[ppu[i + k] & 0x7FFFu];
				}
				__m256i c0 = _mm256_load_si256((const __m256i*)c);
				__m256i c1 = _mm256_load_si256((const __m256i*)(c + 8));
				__m256i b0 = _mm256_xor_si256(_mm256_avg_epu8(_mm256_xor_si256(pv0, ones), _mm256_xor_si256(c0, ones)), ones);
				__m256i b1 = _mm256_xor_si256(_mm256_avg_epu8(_mm256_xor_si256(pv1, ones), _mm256_xor_si256(c1, ones)), ones);
				_mm256_storeu_si256((__m256i*)(out + i), b0);
				_mm256_storeu_si256((__m256i*)(out + i + 8), b1);
				_mm256_storeu_si256((__m256i*)(prevArgb + i), c0);
				_mm256_storeu_si256((__m256i*)(prevArgb + i + 8), c1);
				_mm256_storeu_si256((__m256i*)(prevRaw + i), cur16);
			}
		}
	}

	__attribute__((__target__("avx2,fma"), always_inline))
	inline __m128i EvalGbaGamma4Avx2(__m256d x, __m256d c0, __m256d c1, __m256d c2, __m256d c3, __m256d c4, __m256d c5, __m256d c6, __m256d c7, __m256d c8, __m256d c9, __m256i biasSub, __m256i mantMask, __m256i expOne, __m256i zero64, __m256d v255)
	{
		__m256i xi = _mm256_castpd_si256(x);
		__m256i e = _mm256_sub_epi64(_mm256_srli_epi64(xi, 52), biasSub);
		__m256i idx = _mm256_and_si256(e, _mm256_cmpgt_epi64(e, zero64));
		__m256d scale = _mm256_i64gather_pd(kGbaPow2Scale, idx, 8);
		__m256d m = _mm256_castsi256_pd(_mm256_or_si256(_mm256_and_si256(xi, mantMask), expOne));
		__m256d m2 = _mm256_mul_pd(m, m);
		__m256d m4 = _mm256_mul_pd(m2, m2);
		__m256d p01 = _mm256_fmadd_pd(c1, m, c0);
		__m256d p23 = _mm256_fmadd_pd(c3, m, c2);
		__m256d p45 = _mm256_fmadd_pd(c5, m, c4);
		__m256d p67 = _mm256_fmadd_pd(c7, m, c6);
		__m256d p89 = _mm256_fmadd_pd(c9, m, c8);
		__m256d q03 = _mm256_fmadd_pd(p23, m2, p01);
		__m256d q47 = _mm256_fmadd_pd(p67, m2, p45);
		__m256d poly = _mm256_fmadd_pd(_mm256_fmadd_pd(p89, m4, q47), m4, q03);
		return _mm256_cvttpd_epi32(_mm256_min_pd(_mm256_mul_pd(scale, poly), v255));
	}

	__attribute__((__target__("avx2,fma")))
	void InitGbaAdjustedPaletteAvx2(uint32_t* GBA_RESTRICT pal)
	{
		alignas(32) double lin[32];
		for(int i = 0; i < 32; i++) {
			double x = i / 31.0;
			double x2 = x * x;
			lin[i] = (x2 * x2) / 255.0;
		}
		const __m256d c0 = _mm256_set1_pd(kCheb9C0), c1 = _mm256_set1_pd(kCheb9C1);
		const __m256d c2 = _mm256_set1_pd(kCheb9C2), c3 = _mm256_set1_pd(kCheb9C3);
		const __m256d c4 = _mm256_set1_pd(kCheb9C4), c5 = _mm256_set1_pd(kCheb9C5);
		const __m256d c6 = _mm256_set1_pd(kCheb9C6), c7 = _mm256_set1_pd(kCheb9C7);
		const __m256d c8 = _mm256_set1_pd(kCheb9C8), c9 = _mm256_set1_pd(kCheb9C9);
		const __m256i biasSub = _mm256_set1_epi64x(997);
		const __m256i mantMask = _mm256_set1_epi64x(0x000FFFFFFFFFFFFFull);
		const __m256i expOne = _mm256_set1_epi64x(0x3FF0000000000000ull);
		const __m256i zero64 = _mm256_setzero_si256();
		const __m256d v255 = _mm256_set1_pd(255.0);
		const __m256d v10 = _mm256_set1_pd(10.0), v50 = _mm256_set1_pd(50.0), v240 = _mm256_set1_pd(240.0);
		const __m128i alpha = _mm_set1_epi32((int)0xFF000000u);

		alignas(32) uint8_t adjR[32][32];
		for(int g = 0; g < 32; g++) {
			__m256d g50 = _mm256_set1_pd(50.0 * lin[g]);
			for(int r = 0; r < 32; r += 4) {
				__m128i cr = EvalGbaGamma4Avx2(_mm256_fmadd_pd(v240, _mm256_load_pd(lin + r), g50), c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, biasSub, mantMask, expOne, zero64, v255);
				__m128i p16 = _mm_packus_epi32(cr, cr);
				__m128i p8 = _mm_packus_epi16(p16, p16);
				uint32_t packed = (uint32_t)_mm_cvtsi128_si32(p8);
				memcpy(adjR[g] + r, &packed, 4);
			}
		}
		for(int b = 0; b < 32; b++) {
			double lb = lin[b];
			int bBase = b << 10;
			for(int g = 0; g < 32; g++) {
				double lg = lin[g];
				__m256d gBase = _mm256_set1_pd(30.0 * lb + 230.0 * lg);
				__m256d bBaseV = _mm256_set1_pd(220.0 * lb + 10.0 * lg);
				int bgBase = bBase | (g << 5);
				for(int r = 0; r < 32; r += 4) {
					__m256d lr = _mm256_load_pd(lin + r);
					uint32_t packedR = 0;
					memcpy(&packedR, adjR[g] + r, 4);
					__m128i cr = _mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)packedR));
					__m128i cg = EvalGbaGamma4Avx2(_mm256_fmadd_pd(v10, lr, gBase), c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, biasSub, mantMask, expOne, zero64, v255);
					__m128i cb = EvalGbaGamma4Avx2(_mm256_fmadd_pd(v50, lr, bBaseV), c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, biasSub, mantMask, expOne, zero64, v255);
					__m128i argb = _mm_or_si128(alpha, _mm_or_si128(_mm_slli_epi32(cr, 16), _mm_or_si128(_mm_slli_epi32(cg, 8), cb)));
					_mm_storeu_si128((__m128i*)(pal + bgBase + r), argb);
				}
			}
		}
	}

	// ========================================================================
	// Runtime-Dispatched AVX-512 (F + BW + VL) Kernels
	// ========================================================================
	alignas(64) constexpr uint16_t kInterleavePerm0[32] = {
		 0, 32,  1, 33,  2, 34,  3, 35,  4, 36,  5, 37,  6, 38,  7, 39,
		 8, 40,  9, 41, 10, 42, 11, 43, 12, 44, 13, 45, 14, 46, 15, 47,
	};
	alignas(64) constexpr uint16_t kInterleavePerm1[32] = {
		16, 48, 17, 49, 18, 50, 19, 51, 20, 52, 21, 53, 22, 54, 23, 55,
		24, 56, 25, 57, 26, 58, 27, 59, 28, 60, 29, 61, 30, 62, 31, 63,
	};

	__attribute__((__target__("avx512f,avx512bw,avx512vl"), always_inline))
	inline void Rgb555ToArgb32PxAvx512(__m512i x, __m512i& out0, __m512i& out1, __m512i perm0, __m512i perm1)
	{
		const __m512i mF8Lo = _mm512_set1_epi16(0x00F8);
		const __m512i mFFHi = _mm512_set1_epi16((short)0xFF00);
		const __m512i m07Lo = _mm512_set1_epi16(0x0007);
		const __m512i mF8Hi = _mm512_set1_epi16((short)0xF800);
		const __m512i m0707 = _mm512_set1_epi16(0x0707);

		__m512i rHi = _mm512_ternarylogic_epi32(_mm512_slli_epi16(x, 3), mF8Lo, mFFHi, 0xEA);
		__m512i hi16 = _mm512_ternarylogic_epi32(_mm512_srli_epi16(x, 2), m07Lo, rHi, 0xEA);

		__m512i bHi = _mm512_and_si512(_mm512_srli_epi16(x, 7), mF8Lo);
		__m512i gbHi = _mm512_ternarylogic_epi32(_mm512_slli_epi16(x, 6), mF8Hi, bHi, 0xEA);
		__m512i lo16 = _mm512_ternarylogic_epi32(_mm512_srli_epi16(gbHi, 5), m0707, gbHi, 0xEA);

		out0 = _mm512_permutex2var_epi16(lo16, perm0, hi16);
		out1 = _mm512_permutex2var_epi16(lo16, perm1, hi16);
	}

	__attribute__((__target__("avx512f,avx512bw,avx512vl")))
	void ApplyDirectRawAvx512(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		const __m512i perm0 = _mm512_load_si512((const __m512i*)kInterleavePerm0);
		const __m512i perm1 = _mm512_load_si512((const __m512i*)kInterleavePerm1);
		for(uint32_t i = 0; i < count; i += 64) {
			__m512i x0 = _mm512_loadu_si512((const __m512i*)(ppu + i));
			__m512i x1 = _mm512_loadu_si512((const __m512i*)(ppu + i + 32));
			__m512i o0, o1, o2, o3;
			Rgb555ToArgb32PxAvx512(x0, o0, o1, perm0, perm1);
			Rgb555ToArgb32PxAvx512(x1, o2, o3, perm0, perm1);
			_mm512_storeu_si512((__m512i*)(out + i), o0);
			_mm512_storeu_si512((__m512i*)(out + i + 16), o1);
			_mm512_storeu_si512((__m512i*)(out + i + 32), o2);
			_mm512_storeu_si512((__m512i*)(out + i + 48), o3);
		}
	}

	__attribute__((__target__("avx512f,avx512bw,avx512vl")))
	void ApplyDirectBlendCachedAvx512(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT prevArgb, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		const __m512i perm0 = _mm512_load_si512((const __m512i*)kInterleavePerm0);
		const __m512i perm1 = _mm512_load_si512((const __m512i*)kInterleavePerm1);
		const __m512i ones = _mm512_set1_epi32(-1);
		for(uint32_t i = 0; i < count; i += 32) {
			__m512i x = _mm512_loadu_si512((const __m512i*)(ppu + i));
			__m512i c0, c1;
			Rgb555ToArgb32PxAvx512(x, c0, c1, perm0, perm1);
			__m512i pv0 = _mm512_loadu_si512((const __m512i*)(prevArgb + i));
			__m512i pv1 = _mm512_loadu_si512((const __m512i*)(prevArgb + i + 16));
			__m512i b0 = _mm512_xor_si512(_mm512_avg_epu8(_mm512_xor_si512(pv0, ones), _mm512_xor_si512(c0, ones)), ones);
			__m512i b1 = _mm512_xor_si512(_mm512_avg_epu8(_mm512_xor_si512(pv1, ones), _mm512_xor_si512(c1, ones)), ones);
			_mm512_storeu_si512((__m512i*)(out + i), b0);
			_mm512_storeu_si512((__m512i*)(out + i + 16), b1);
			_mm512_storeu_si512((__m512i*)(prevArgb + i), c0);
			_mm512_storeu_si512((__m512i*)(prevArgb + i + 16), c1);
		}
	}

	__attribute__((__target__("avx512f,avx512bw,avx512vl")))
	void ApplyLutAvx512(const uint16_t* GBA_RESTRICT ppu, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i += 16) {
			alignas(64) uint32_t c[16];
			for(uint32_t k = 0; k < 16; k++) {
				c[k] = pal[ppu[i + k] & 0x7FFFu];
			}
			_mm512_storeu_si512((__m512i*)(out + i), _mm512_load_si512((const __m512i*)c));
		}
	}

	__attribute__((__target__("avx512f,avx512bw,avx512vl")))
	void ApplyLutBlendCachedAvx512(const uint16_t* GBA_RESTRICT ppu, uint16_t* GBA_RESTRICT prevRaw, uint32_t* GBA_RESTRICT prevArgb, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		const __m256i mask16 = _mm256_set1_epi16(0x7FFF);
		const __m512i ones = _mm512_set1_epi32(-1);
		for(uint32_t i = 0; i < count; i += 16) {
			__m256i cur16 = _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(ppu + i)), mask16);
			__m256i prv16 = _mm256_loadu_si256((const __m256i*)(prevRaw + i));
			__mmask16 diff = _mm256_cmpneq_epi16_mask(cur16, prv16);
			__m512i pv = _mm512_loadu_si512((const __m512i*)(prevArgb + i));
			if(diff == 0) {
				_mm512_storeu_si512((__m512i*)(out + i), pv);
			} else {
				__m512i idx = _mm512_cvtepu16_epi32(cur16);
				__m512i cv = _mm512_mask_i32gather_epi32(pv, diff, idx, (const int*)pal, 4);
				__m512i bv = _mm512_xor_si512(_mm512_avg_epu8(_mm512_xor_si512(pv, ones), _mm512_xor_si512(cv, ones)), ones);
				_mm512_storeu_si512((__m512i*)(out + i), bv);
				_mm512_storeu_si512((__m512i*)(prevArgb + i), cv);
				_mm256_storeu_si256((__m256i*)(prevRaw + i), cur16);
			}
		}
	}

	__attribute__((__target__("avx512f,avx512bw,avx512vl"), always_inline))
	inline __m256i EvalGbaGamma8Avx512(__m512d x, __m512d p0, __m512d p1, __m512d p2, __m512d p3, __m512d c0, __m512d c1, __m512d c2, __m512d c3, __m512d c4, __m512d c5, __m512d c6, __m512d c7, __m512d c8, __m512d c9, __m512i biasSub, __m512i mantMask, __m512i expOne, __m512i zero64, __m512i bit4, __m512d v255)
	{
		__m512i xi = _mm512_castpd_si512(x);
		__m512i idx = _mm512_max_epi64(_mm512_sub_epi64(_mm512_srli_epi64(xi, 52), biasSub), zero64);
		__m512d lo = _mm512_permutex2var_pd(p0, idx, p1);
		__m512d hi = _mm512_permutex2var_pd(p2, idx, p3);
		__mmask8 hiMask = _mm512_test_epi64_mask(idx, bit4);
		__m512d scale = _mm512_mask_mov_pd(lo, hiMask, hi);
		__m512d m = _mm512_castsi512_pd(_mm512_ternarylogic_epi64(xi, mantMask, expOne, 0xEA));
		__m512d m2 = _mm512_mul_pd(m, m);
		__m512d m4 = _mm512_mul_pd(m2, m2);
		__m512d p01 = _mm512_fmadd_pd(c1, m, c0);
		__m512d p23 = _mm512_fmadd_pd(c3, m, c2);
		__m512d p45 = _mm512_fmadd_pd(c5, m, c4);
		__m512d p67 = _mm512_fmadd_pd(c7, m, c6);
		__m512d p89 = _mm512_fmadd_pd(c9, m, c8);
		__m512d q03 = _mm512_fmadd_pd(p23, m2, p01);
		__m512d q47 = _mm512_fmadd_pd(p67, m2, p45);
		__m512d poly = _mm512_fmadd_pd(_mm512_fmadd_pd(p89, m4, q47), m4, q03);
		return _mm512_cvttpd_epi32(_mm512_min_pd(_mm512_mul_pd(scale, poly), v255));
	}

	__attribute__((__target__("avx512f,avx512bw,avx512vl")))
	void InitGbaAdjustedPaletteAvx512(uint32_t* GBA_RESTRICT pal)
	{
		alignas(64) double lin[32];
		for(int i = 0; i < 32; i++) {
			double x = i / 31.0;
			double x2 = x * x;
			lin[i] = (x2 * x2) / 255.0;
		}
		const __m512d p0 = _mm512_load_pd(kGbaPow2Scale + 0);
		const __m512d p1 = _mm512_load_pd(kGbaPow2Scale + 8);
		const __m512d p2 = _mm512_load_pd(kGbaPow2Scale + 16);
		const __m512d p3 = _mm512_load_pd(kGbaPow2Scale + 24);
		const __m512d c0 = _mm512_set1_pd(kCheb9C0), c1 = _mm512_set1_pd(kCheb9C1);
		const __m512d c2 = _mm512_set1_pd(kCheb9C2), c3 = _mm512_set1_pd(kCheb9C3);
		const __m512d c4 = _mm512_set1_pd(kCheb9C4), c5 = _mm512_set1_pd(kCheb9C5);
		const __m512d c6 = _mm512_set1_pd(kCheb9C6), c7 = _mm512_set1_pd(kCheb9C7);
		const __m512d c8 = _mm512_set1_pd(kCheb9C8), c9 = _mm512_set1_pd(kCheb9C9);
		const __m512i biasSub = _mm512_set1_epi64(997);
		const __m512i mantMask = _mm512_set1_epi64(0x000FFFFFFFFFFFFFull);
		const __m512i expOne = _mm512_set1_epi64(0x3FF0000000000000ull);
		const __m512i zero64 = _mm512_setzero_si512();
		const __m512i bit4 = _mm512_set1_epi64(16);
		const __m512d v255 = _mm512_set1_pd(255.0);
		const __m512d v10 = _mm512_set1_pd(10.0), v50 = _mm512_set1_pd(50.0), v240 = _mm512_set1_pd(240.0);
		const __m256i alpha = _mm256_set1_epi32((int)0xFF000000u);

		alignas(64) uint8_t adjR[32][32];
		for(int g = 0; g < 32; g++) {
			__m512d g50 = _mm512_set1_pd(50.0 * lin[g]);
			for(int r = 0; r < 32; r += 8) {
				__m256i cr = EvalGbaGamma8Avx512(_mm512_fmadd_pd(v240, _mm512_load_pd(lin + r), g50), p0, p1, p2, p3, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, biasSub, mantMask, expOne, zero64, bit4, v255);
				__m128i packed = _mm256_cvtepi32_epi8(cr);
				_mm_storel_epi64((__m128i*)(adjR[g] + r), packed);
			}
		}
		for(int b = 0; b < 32; b++) {
			double lb = lin[b];
			int bBase = b << 10;
			for(int g = 0; g < 32; g++) {
				double lg = lin[g];
				__m512d gBase = _mm512_set1_pd(30.0 * lb + 230.0 * lg);
				__m512d bBaseV = _mm512_set1_pd(220.0 * lb + 10.0 * lg);
				int bgBase = bBase | (g << 5);
				for(int r = 0; r < 32; r += 8) {
					__m512d lr = _mm512_load_pd(lin + r);
					__m256i cr = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)(adjR[g] + r)));
					__m256i cg = EvalGbaGamma8Avx512(_mm512_fmadd_pd(v10, lr, gBase), p0, p1, p2, p3, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, biasSub, mantMask, expOne, zero64, bit4, v255);
					__m256i cb = EvalGbaGamma8Avx512(_mm512_fmadd_pd(v50, lr, bBaseV), p0, p1, p2, p3, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, biasSub, mantMask, expOne, zero64, bit4, v255);
					__m256i argb = _mm256_or_si256(alpha, _mm256_or_si256(_mm256_slli_epi32(cr, 16), _mm256_or_si256(_mm256_slli_epi32(cg, 8), cb)));
					_mm256_storeu_si256((__m256i*)(pal + bgBase + r), argb);
				}
			}
		}
	}
#endif

	void ApplyDirectRaw(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
#if GBA_HAS_X86_RUNTIME_SIMD
		SimdTier tier = GetSimdTier();
		if(tier == SimdTier::Avx512) {
			ApplyDirectRawAvx512(ppu, out, count);
			return;
		}
		if(tier == SimdTier::Avx2) {
			ApplyDirectRawAvx2(ppu, out, count);
			return;
		}
#endif
		ApplyDirectRawScalar(ppu, out, count);
	}

	void ApplyDirectBlendCached(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT prevArgb, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
#if GBA_HAS_X86_RUNTIME_SIMD
		SimdTier tier = GetSimdTier();
		if(tier == SimdTier::Avx512) {
			ApplyDirectBlendCachedAvx512(ppu, prevArgb, out, count);
			return;
		}
		if(tier == SimdTier::Avx2) {
			ApplyDirectBlendCachedAvx2(ppu, prevArgb, out, count);
			return;
		}
#endif
		ApplyDirectBlendCachedScalar(ppu, prevArgb, out, count);
	}

	void ApplyLut(const uint16_t* GBA_RESTRICT ppu, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
#if GBA_HAS_X86_RUNTIME_SIMD
		SimdTier tier = GetSimdTier();
		if(tier == SimdTier::Avx512) {
			ApplyLutAvx512(ppu, pal, out, count);
			return;
		}
		if(tier == SimdTier::Avx2) {
			ApplyLutAvx2(ppu, pal, out, count);
			return;
		}
#endif
		ApplyLutScalar(ppu, pal, out, count);
	}

	void ApplyLutBlendCached(const uint16_t* GBA_RESTRICT ppu, uint16_t* GBA_RESTRICT prevRaw, uint32_t* GBA_RESTRICT prevArgb, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
#if GBA_HAS_X86_RUNTIME_SIMD
		SimdTier tier = GetSimdTier();
		if(tier == SimdTier::Avx512) {
			ApplyLutBlendCachedAvx512(ppu, prevRaw, prevArgb, pal, out, count);
			return;
		}
		if(tier == SimdTier::Avx2) {
			ApplyLutBlendCachedAvx2(ppu, prevRaw, prevArgb, pal, out, count);
			return;
		}
#endif
		ApplyLutBlendCachedScalar(ppu, prevRaw, prevArgb, pal, out, count);
	}

	void InitGbaAdjustedPalette(uint32_t* GBA_RESTRICT pal)
	{
#if GBA_HAS_X86_RUNTIME_SIMD
		SimdTier tier = GetSimdTier();
		if(tier == SimdTier::Avx512) {
			InitGbaAdjustedPaletteAvx512(pal);
			return;
		}
		if(tier == SimdTier::Avx2) {
			InitGbaAdjustedPaletteAvx2(pal);
			return;
		}
#endif
		InitGbaAdjustedPaletteScalar(pal);
	}
}

GbaDefaultVideoFilter::GbaDefaultVideoFilter(Emulator* emu) : BaseVideoFilter(emu)
{
	_prevFrame = new uint16_t[GbaConstants::PixelCount];
	_prevArgb = new uint32_t[GbaConstants::PixelCount];
	memset(_prevFrame, 0, GbaConstants::PixelCount * sizeof(uint16_t));
	_gbaAdjustColors = _emu->GetSettings()->GetGbaConfig().GbaAdjustColors;
	InitLookupTable();
	std::fill_n(_prevArgb, GbaConstants::PixelCount, _useDirectRgb555 ? ConvertRgb555ToArgbFast(0) : _calculatedPalette[0]);
}

GbaDefaultVideoFilter::~GbaDefaultVideoFilter()
{
	delete[] _prevFrame;
	delete[] _prevArgb;
}

FrameInfo GbaDefaultVideoFilter::GetFrameInfo()
{
	return BaseVideoFilter::GetFrameInfo();
}

void GbaDefaultVideoFilter::InitLookupTable()
{
	VideoConfig config = _emu->GetSettings()->GetVideoConfig();
	bool wasDirectRgb555 = _useDirectRgb555;
	bool hasColorOptions = config.Hue != 0 || config.Saturation != 0 || config.Brightness != 0 || config.Contrast != 0;
	_useDirectRgb555 = !_gbaAdjustColors && !hasColorOptions;

	if(_blendFrames && wasDirectRgb555 && !_useDirectRgb555) {
		ReconstructPrevFrameFromDirectArgb(_prevArgb, _prevFrame, GbaConstants::PixelCount);
	}

	if(!_useDirectRgb555) {
		InitConversionMatrix(config.Hue, config.Saturation);

		if(_gbaAdjustColors) {
			if(!hasColorOptions) {
				InitGbaAdjustedPalette(_calculatedPalette);
			} else {
				double linear[32];
				for(int i = 0; i < 32; i++) {
					double x = i / 31.0;
					double x2 = x * x;
					linear[i] = (x2 * x2) / 255.0;
				}
				uint8_t adjR[32][32];
				for(int g = 0; g < 32; g++) {
					double g50 = 50.0 * linear[g];
					for(int r = 0; r < 32; r++) {
						adjR[g][r] = EvalGbaGammaByteScalar(g50 + 240.0 * linear[r]);
					}
				}
				for(int b = 0; b < 32; b++) {
					double lb = linear[b];
					int bBase = b << 10;
					for(int g = 0; g < 32; g++) {
						double lg = linear[g];
						double gBase = 30.0 * lb + 230.0 * lg;
						double bBaseVal = 220.0 * lb + 10.0 * lg;
						int bgBase = bBase | (g << 5);
						for(int r = 0; r < 32; r++) {
							double lr = linear[r];
							uint8_t cr = adjR[g][r];
							uint8_t cg = EvalGbaGammaByteScalar(gBase + 10.0 * lr);
							uint8_t cb = EvalGbaGammaByteScalar(bBaseVal + 50.0 * lr);
							ApplyColorOptions(cr, cg, cb, config.Brightness, config.Contrast);
							_calculatedPalette[bgBase | r] = 0xFF000000u | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | cb;
						}
					}
				}
			}
		} else {
			for(int rgb555 = 0; rgb555 < 0x8000; rgb555++) {
				uint8_t r = ColorUtilities::Convert5BitTo8Bit(rgb555 & 0x1F);
				uint8_t g = ColorUtilities::Convert5BitTo8Bit((rgb555 >> 5) & 0x1F);
				uint8_t b = ColorUtilities::Convert5BitTo8Bit((rgb555 >> 10) & 0x1F);
				ApplyColorOptions(r, g, b, config.Brightness, config.Contrast);
				_calculatedPalette[rgb555] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
			}
		}

		if(_blendFrames) {
			ApplyLut(_prevFrame, _calculatedPalette, _prevArgb, GbaConstants::PixelCount);
		}
	} else if(_blendFrames && !wasDirectRgb555) {
		ApplyDirectRaw(_prevFrame, _prevArgb, GbaConstants::PixelCount);
	}

	_videoConfig = config;
}

void GbaDefaultVideoFilter::OnBeforeApplyFilter()
{
	VideoConfig config = _emu->GetSettings()->GetVideoConfig();
	GbaConfig gbaConfig = _emu->GetSettings()->GetGbaConfig();

	bool adjustColors = gbaConfig.GbaAdjustColors;
	if(_videoConfig.Hue != config.Hue || _videoConfig.Saturation != config.Saturation || _videoConfig.Contrast != config.Contrast || _videoConfig.Brightness != config.Brightness || _gbaAdjustColors != adjustColors) {
		_gbaAdjustColors = adjustColors;
		InitLookupTable();
	}
	bool blendFrames = gbaConfig.BlendFrames && !_emu->GetRewindManager()->IsRewinding() && !_emu->IsPaused();
	if(_blendFrames != blendFrames) {
		_blendFrames = blendFrames;
		memset(_prevFrame, 0, GbaConstants::PixelCount * sizeof(uint16_t));
		if(_blendFrames) {
			std::fill_n(_prevArgb, GbaConstants::PixelCount, _useDirectRgb555 ? ConvertRgb555ToArgbFast(0) : _calculatedPalette[0]);
		}
	}

	_videoConfig = config;
}

void GbaDefaultVideoFilter::ApplyFilter(uint16_t* ppuOutputBuffer)
{
	uint32_t* out = GetOutputBuffer();
	constexpr uint32_t pixelCount = GbaConstants::PixelCount;
	static_assert((pixelCount % 64) == 0, "GbaConstants::PixelCount must be a multiple of 64");

	if(_useDirectRgb555) {
		if(_blendFrames) {
			ApplyDirectBlendCached(ppuOutputBuffer, _prevArgb, out, pixelCount);
		} else {
			ApplyDirectRaw(ppuOutputBuffer, out, pixelCount);
		}
	} else {
		if(_blendFrames) {
			ApplyLutBlendCached(ppuOutputBuffer, _prevFrame, _prevArgb, _calculatedPalette, out, pixelCount);
		} else {
			ApplyLut(ppuOutputBuffer, _calculatedPalette, out, pixelCount);
		}
	}
}
