#include "duckdb/common/crc.hpp"

// One CRC engine, three instantiations: CRC-32/IEEE (gzip), CRC32C
// (Castagnoli) and CRC-64/NVMe. Portable kernel: slicing-by-16 with
// compile-time tables - a CRC is a serial recurrence, so the only parallelism
// a core can exploit is independent dependency chains; the 16 lookups of one
// iteration are independent, and from MULTI_THRESHOLD on the buffer is split
// into contiguous blocks whose recurrences run interleaved in one loop and are
// merged with Combine. Combine itself: appending n zero bytes is linear over
// GF(2), so it is a matrix power - the "advance 2^k zero bytes" matrices are
// precomputed on first use (thread-safe magic static), and because init ==
// xorout it works directly on finalized values: crc(AB) = M^|B| * crc(A) ^
// crc(B). The portable code is plain C++17 with no includes beyond
// <cstddef>/<cstdint>, so the unit builds for any target, including wasm. On
// CPUs with CRC or carry-less-multiply instructions (aarch64 FEAT_CRC/PMULL,
// x86-64 SSE4.2/PCLMULQDQ) a hardware kernel is selected at runtime; every
// hardware path falls back to the portable code and is bit-identical to it
// (enforced by the [crc] tests). All thresholds and lane counts were measured;
// the benchmark table is in the PR text.

//===--------------------------------------------------------------------===//
// Hardware kernel support: compile-time gates and runtime CPU detection
//===--------------------------------------------------------------------===//

// aarch64: the CRC32/CRC32C instructions (FEAT_CRC) and the 64x64 carry-less
// multiply (FEAT_PMULL, the "aes" crypto extension). If the compile target has
// the feature (e.g. -march=...+crc, or Apple Silicon where it is baseline) the
// intrinsics are usable directly; otherwise gcc >= 10 / non-Apple clang >= 16
// compile them per-function via a target attribute and the CPU is probed at
// runtime. Everything else keeps the portable kernels.
#if defined(__aarch64__) && (defined(__clang__) || defined(__GNUC__)) && defined(__has_include)
#if (defined(__linux__) || defined(__APPLE__)) &&                                                                      \
    ((defined(__clang_major__) && !defined(__apple_build_version__) && __clang_major__ >= 16) ||                       \
     (!defined(__clang__) && defined(__GNUC__) && __GNUC__ >= 10))
#define DUCKDB_CRC_TARGET_ATTR 1
#endif
#if __has_include(<arm_acle.h>) && (defined(__ARM_FEATURE_CRC32) || defined(DUCKDB_CRC_TARGET_ATTR))
#define DUCKDB_CRC_AARCH64_CRC 1
#ifdef __ARM_FEATURE_CRC32
#define DUCKDB_CRC_TARGET_CRC
#else
#define DUCKDB_CRC_TARGET_CRC __attribute__((target("+crc")))
#endif
#endif
#if __has_include(<arm_neon.h>) && (defined(__ARM_FEATURE_AES) || defined(DUCKDB_CRC_TARGET_ATTR))
#define DUCKDB_CRC_AARCH64_PMULL 1
#ifdef __ARM_FEATURE_AES
#define DUCKDB_CRC_TARGET_PMULL
#else
#define DUCKDB_CRC_TARGET_PMULL __attribute__((target("+aes")))
#endif
#endif
#endif

// x86-64: the SSE4.2 crc32 instruction (Castagnoli polynomial only - so the
// hardware CRC-32/IEEE path exists on aarch64 only) and PCLMULQDQ. gcc/clang
// compile them per-function via target attributes and probe with
// __builtin_cpu_supports; MSVC is not covered yet (it needs no target
// attributes, but a different __cpuid-based probe) and keeps the portable
// kernels.
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__)) && defined(__has_include)
#if __has_include(<nmmintrin.h>)
#define DUCKDB_CRC_X86_SSE42 1
#ifdef __SSE4_2__
#define DUCKDB_CRC_TARGET_CRC
#else
#define DUCKDB_CRC_TARGET_CRC __attribute__((target("sse4.2")))
#endif
#endif
#if __has_include(<wmmintrin.h>) && __has_include(<smmintrin.h>)
#define DUCKDB_CRC_X86_PCLMUL 1
#if defined(__PCLMUL__) && defined(__SSE4_1__)
#define DUCKDB_CRC_TARGET_PMULL
#else
#define DUCKDB_CRC_TARGET_PMULL __attribute__((target("pclmul,sse4.1")))
#endif
#endif
#endif

// Umbrella gates the dispatch code looks at: "some hardware CRC32/CRC32C step
// exists" / "some 64x64 carry-less multiply exists".
#if defined(DUCKDB_CRC_AARCH64_CRC) || defined(DUCKDB_CRC_X86_SSE42)
#define DUCKDB_CRC_HW_CRC32 1
#endif
#if defined(DUCKDB_CRC_AARCH64_PMULL) || defined(DUCKDB_CRC_X86_PCLMUL)
#define DUCKDB_CRC_HW_CLMUL64 1
#endif

#ifdef DUCKDB_CRC_AARCH64_CRC
#include <arm_acle.h>
#endif
#ifdef DUCKDB_CRC_AARCH64_PMULL
#include <arm_neon.h>
#endif
#ifdef DUCKDB_CRC_X86_SSE42
#include <nmmintrin.h>
#endif
#ifdef DUCKDB_CRC_X86_PCLMUL
#include <smmintrin.h>
#include <wmmintrin.h>
#endif
#if defined(__linux__) && (defined(DUCKDB_CRC_AARCH64_CRC) || defined(DUCKDB_CRC_AARCH64_PMULL))
#include <sys/auxv.h>
// stable aarch64 Linux ABI constants
#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1 << 7)
#endif
#ifndef HWCAP_PMULL
#define HWCAP_PMULL (1 << 4)
#endif
#endif

namespace duckdb {
namespace {

//! True when a hardware CRC32/CRC32C step can be used on this CPU.
bool HasHwCrc32() {
	static const bool available = [] {
#if defined(DUCKDB_CRC_X86_SSE42)
		return bool(__builtin_cpu_supports("sse4.2"));
#elif !defined(DUCKDB_CRC_AARCH64_CRC)
		return false;
#elif defined(__ARM_FEATURE_CRC32)
		return true; // the compile target guarantees the feature
#elif defined(__linux__)
		return (getauxval(AT_HWCAP) & HWCAP_CRC32) != 0;
#else
		return true; // __APPLE__: FEAT_CRC is present on every Apple aarch64 core
#endif
	}();
	return available;
}

//! True when a 64x64 carry-less multiply can be used on this CPU.
bool HasHwPmull() {
	static const bool available = [] {
#if defined(DUCKDB_CRC_X86_PCLMUL)
		return bool(__builtin_cpu_supports("pclmul")) && bool(__builtin_cpu_supports("sse4.1"));
#elif !defined(DUCKDB_CRC_AARCH64_PMULL)
		return false;
#elif defined(__ARM_FEATURE_AES)
		return true; // the compile target guarantees the feature
#elif defined(__linux__)
		return (getauxval(AT_HWCAP) & HWCAP_PMULL) != 0;
#else
		return true; // __APPLE__: FEAT_PMULL is present on every Apple aarch64 core
#endif
	}();
	return available;
}

//===--------------------------------------------------------------------===//
// The engine
//===--------------------------------------------------------------------===//

constexpr uint32_t CRC32IEEE_POLY = 0xEDB88320u;           // CRC-32/IEEE (gzip, zlib), reflected
constexpr uint32_t CRC32C_POLY = 0x82F63B78u;              // Castagnoli, reflected
constexpr uint64_t CRC64NVME_POLY = 0x9A6C9329AC4BC9B5ull; // CRC-64/NVMe, reflected

// Measured lane counts for the portable multi-stream path: 2 streams win for
// the 32-bit registers, 3 for the 64-bit one, 4 lose for both. The combine
// overhead amortizes well before 1 KiB.
constexpr int MULTI_LANES_32 = 2;
constexpr int MULTI_LANES_64 = 3;
constexpr size_t MULTI_THRESHOLD = 1024;

//! Little-endian 64-bit load, written as shifts so it is endian-correct
//! everywhere; gcc and clang fold it to one load on little-endian targets.
inline uint64_t Load64LE(const unsigned char *p) {
	return uint64_t(p[0]) | (uint64_t(p[1]) << 8) | (uint64_t(p[2]) << 16) | (uint64_t(p[3]) << 24) |
	       (uint64_t(p[4]) << 32) | (uint64_t(p[5]) << 40) | (uint64_t(p[6]) << 48) | (uint64_t(p[7]) << 56);
}

//! One CRC: a register type T (the width) and a reflected polynomial. All
//! kernels work in the register domain (register = value ^ XOROUT at the
//! boundaries). INIT == XOROUT == all-ones for all three CRCs; it is what
//! makes `crc = Crc(crc, p, n)` over consecutive chunks a streaming API with 0
//! as the starting value, lets Combine work directly on finalized values, and
//! lets a fresh multi-stream lane start as the register of value 0.
template <typename T, T RPOLY>
struct CrcEngine {
	static constexpr T XOROUT = static_cast<T>(~T(0));
	static constexpr int BITS = int(sizeof(T) * 8);

	//! The slicing-by-16 tables, generated at compile time (16 KiB of .rodata
	//! for a 32-bit CRC, 32 KiB for a 64-bit one): table k advances a byte by
	//! k+1 zero bytes.
	struct Tables {
		T t[16][256];

		constexpr Tables() : t {} {
			for (uint32_t i = 0; i < 256; i++) {
				T c = T(i);
				for (int b = 0; b < 8; b++) {
					c = (c >> 1) ^ ((c & 1) ? RPOLY : 0);
				}
				t[0][i] = c;
			}
			for (int k = 1; k < 16; k++) {
				for (int i = 0; i < 256; i++) {
					t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
				}
			}
		}
	};
	static constexpr Tables TABLES {};

	static inline T RegIn(T crc) {
		return crc ^ XOROUT;
	}
	static inline T RegOut(T r) {
		return r ^ XOROUT;
	}

	static inline T Step16Reg(T r, const unsigned char *p) {
		const auto &t = TABLES.t;
		uint64_t a = Load64LE(p) ^ r; // for 32-bit registers the upper half of r is zero
		uint64_t b = Load64LE(p + 8);
		return t[15][a & 0xFF] ^ t[14][(a >> 8) & 0xFF] ^ t[13][(a >> 16) & 0xFF] ^ t[12][(a >> 24) & 0xFF] ^
		       t[11][(a >> 32) & 0xFF] ^ t[10][(a >> 40) & 0xFF] ^ t[9][(a >> 48) & 0xFF] ^ t[8][a >> 56] ^
		       t[7][b & 0xFF] ^ t[6][(b >> 8) & 0xFF] ^ t[5][(b >> 16) & 0xFF] ^ t[4][(b >> 24) & 0xFF] ^
		       t[3][(b >> 32) & 0xFF] ^ t[2][(b >> 40) & 0xFF] ^ t[1][(b >> 48) & 0xFF] ^ t[0][b >> 56];
	}

	//! Single-stream slicing-by-16.
	static T SlicedReg(T r, const unsigned char *p, size_t len) {
		while (len >= 16) {
			r = Step16Reg(r, p);
			p += 16;
			len -= 16;
		}
		while (len--) {
			r = TABLES.t[0][(r ^ *p++) & 0xFF] ^ (r >> 8);
		}
		return r;
	}

	// Combine machinery: m[k] advances a CRC state by 2^k zero bytes, so the
	// 64 matrices cover any uint64_t length, including bit 63.
	struct Mat {
		T col[BITS]; // col[j] = operator applied to basis vector 1<<j
	};

	static inline T Apply(const Mat &m, T v) {
		T s = 0;
		for (int j = 0; j < BITS; j++) {
			s ^= m.col[j] & (T(0) - ((v >> j) & 1));
		}
		return s;
	}

	struct ShiftMats {
		Mat m[64];

		ShiftMats() {
			// One zero byte on the reflected register: r' = T0[r & 0xFF] ^ (r >> 8).
			for (int j = 0; j < BITS; j++) {
				T e = T(1) << j;
				m[0].col[j] = TABLES.t[0][e & 0xFF] ^ (e >> 8);
			}
			for (int k = 1; k < 64; k++) {
				for (int j = 0; j < BITS; j++) {
					m[k].col[j] = Apply(m[k - 1], m[k - 1].col[j]);
				}
			}
		}
	};

	//! Advance a (finalized-value or register, it is the same linear operator)
	//! CRC state over n zero bytes.
	static T ZeroAdvance(T v, uint64_t n) {
		static const ShiftMats mats;
		for (int k = 0; n; k++, n >>= 1) {
			if (n & 1) {
				v = Apply(mats.m[k], v);
			}
		}
		return v;
	}

	//! CRC of concat(A, B) from finalized crc(A), crc(B) and |B|.
	static T Combine(T crc_a, T crc_b, uint64_t len_b) {
		return ZeroAdvance(crc_a, len_b) ^ crc_b;
	}

	//! Multi-stream slicing: LANES independent chains in one loop over LANES
	//! contiguous blocks, merged with Combine.
	template <int LANES>
	static T MultiReg(T r, const unsigned char *p, size_t len) {
		size_t block = (len / (LANES * size_t(16))) * 16; // bytes per stream, 16-aligned
		if (block == 0) {
			return SlicedReg(r, p, len);
		}
		T reg[LANES];
		reg[0] = r;
		for (int k = 1; k < LANES; k++) {
			reg[k] = XOROUT; // a fresh stream: the register of value 0
		}
		for (size_t i = 0; i < block; i += 16) {
			for (int k = 0; k < LANES; k++) {
				reg[k] = Step16Reg(reg[k], p + size_t(k) * block + i);
			}
		}
		T v = RegOut(reg[0]);
		for (int k = 1; k < LANES; k++) {
			v = Combine(v, RegOut(reg[k]), block);
		}
		return SlicedReg(RegIn(v), p + size_t(LANES) * block, len - size_t(LANES) * block);
	}
};

using EngineCrc32Ieee = CrcEngine<uint32_t, CRC32IEEE_POLY>;
using EngineCrc32c = CrcEngine<uint32_t, CRC32C_POLY>;
using EngineCrc64Nvme = CrcEngine<uint64_t, CRC64NVME_POLY>;

//! The portable path of a public entry point: multi-stream slicing from
//! MULTI_THRESHOLD on, single-stream below it. Value in, value out.
template <class ENGINE, int LANES, typename T>
T PortableValue(T crc, const void *data, size_t len) {
	auto p = static_cast<const unsigned char *>(data);
	T r = ENGINE::RegIn(crc);
	r = len >= MULTI_THRESHOLD ? ENGINE::template MultiReg<LANES>(r, p, len) : ENGINE::SlicedReg(r, p, len);
	return ENGINE::RegOut(r);
}

//===--------------------------------------------------------------------===//
// Hardware kernels: CRC32/CRC32C instructions, 3 interleaved streams
//===--------------------------------------------------------------------===//

#ifdef DUCKDB_CRC_HW_CRC32

// From what size on the interleaved kernel beats the single chain (below it
// the stream merges dominate).
constexpr size_t HW_MULTI_THRESHOLD = 4096;
constexpr int HW_LANES = 3;

template <bool CASTAGNOLI>
using HwEngine32 = CrcEngine<uint32_t, CASTAGNOLI ? CRC32C_POLY : CRC32IEEE_POLY>;

//! 8 message bytes through the CRC instruction. aarch64 FEAT_CRC covers both
//! polynomials; the x86-64 instruction only implements Castagnoli, and the
//! dispatch never instantiates CASTAGNOLI=false there.
template <bool CASTAGNOLI>
DUCKDB_CRC_TARGET_CRC inline uint32_t HwStep8(uint32_t r, const unsigned char *p) {
#ifdef DUCKDB_CRC_AARCH64_CRC
	return CASTAGNOLI ? __crc32cd(r, Load64LE(p)) : __crc32d(r, Load64LE(p));
#else
	static_assert(CASTAGNOLI, "the x86-64 crc32 instruction only implements the Castagnoli polynomial");
	return uint32_t(_mm_crc32_u64(r, Load64LE(p)));
#endif
}

template <bool CASTAGNOLI>
DUCKDB_CRC_TARGET_CRC uint32_t HwSingleReg32(uint32_t r, const unsigned char *p, size_t len) {
	while (len >= 8) {
		r = HwStep8<CASTAGNOLI>(r, p);
		p += 8;
		len -= 8;
	}
	return HwEngine32<CASTAGNOLI>::SlicedReg(r, p, len); // <= 7 tail bytes
}

//! Same shape as the engine's MultiReg, but each chain is the
//! 8-bytes-per-instruction CRC instruction instead of the slicing tables.
template <bool CASTAGNOLI>
DUCKDB_CRC_TARGET_CRC uint32_t HwMultiReg32(uint32_t r, const unsigned char *p, size_t len) {
	using Engine = HwEngine32<CASTAGNOLI>;
	size_t block = (len / (HW_LANES * size_t(8))) * 8;
	uint32_t reg[HW_LANES];
	reg[0] = r;
	for (int k = 1; k < HW_LANES; k++) {
		reg[k] = 0xFFFFFFFFu;
	}
	for (size_t i = 0; i < block; i += 8) {
		for (int k = 0; k < HW_LANES; k++) {
			reg[k] = HwStep8<CASTAGNOLI>(reg[k], p + size_t(k) * block + i);
		}
	}
	uint32_t v = Engine::RegOut(reg[0]);
	for (int k = 1; k < HW_LANES; k++) {
		v = Engine::Combine(v, Engine::RegOut(reg[k]), block);
	}
	return HwSingleReg32<CASTAGNOLI>(Engine::RegIn(v), p + size_t(HW_LANES) * block, len - size_t(HW_LANES) * block);
}

template <bool CASTAGNOLI>
uint32_t HwReg32(uint32_t r, const unsigned char *p, size_t len) {
	return len >= HW_MULTI_THRESHOLD ? HwMultiReg32<CASTAGNOLI>(r, p, len) : HwSingleReg32<CASTAGNOLI>(r, p, len);
}

#endif // DUCKDB_CRC_HW_CRC32

//===--------------------------------------------------------------------===//
// Hardware kernel: CRC-64/NVMe by carry-less-multiply folding (PMULL/PCLMULQDQ)
//===--------------------------------------------------------------------===//
//
// The classic reflected CLMUL CRC (the Intel PCLMULQDQ paper / zlib-ng /
// aws-checksums shape): keep a 128-bit accumulator congruent (mod P) to the
// CRC state of the bytes processed so far, as if its 16 bytes were the next
// message bytes. One fold step advances the accumulator over d message bytes:
//
//     acc' = clmul(acc_lo, x^(8d+64-1) mod P) ^ clmul(acc_hi, x^(8d-1) mod P) ^ next16
//
// (the -1 absorbs the one-bit shift of a reflected carry-less multiply). Eight
// accumulators run in one loop: PMULL has multi-cycle latency, so like the
// table kernels this is dependency-chain-bound, and independent chains
// overlap. The fold constants are x^n mod P, i.e. pure zero-advances, so they
// are computed from the existing shift matrices on first use instead of being
// hardcoded from the literature. The final reduction needs no Barrett step: by
// the invariant, pushing the last 16 accumulator bytes through the table
// kernel from register 0 IS the CRC register of everything folded so far.

#ifdef DUCKDB_CRC_HW_CLMUL64

constexpr int PMULL_ACCS = 8;
constexpr size_t PMULL_STRIDE = PMULL_ACCS * size_t(16);
// Below this the fold setup dominates.
constexpr size_t PMULL_THRESHOLD = 256;

//! The reflected-domain fold constant x^(8*nbytes - 1) mod P: a zero-advance
//! of the register encoding polynomial 1, divided by x once.
uint64_t PmullFoldConst64(uint64_t nbytes) {
	uint64_t v = EngineCrc64Nvme::ZeroAdvance(1ull << 63, nbytes);
	// one inverse LFSR step: the pre-image of v under multiply-by-x
	uint64_t up = (v << 1) ^ ((v >> 63) ? ((CRC64NVME_POLY << 1) | 1) : 0);
	return up;
}

struct PmullConsts64 {
	uint64_t stride_lo;                  // x^(8*STRIDE+64-1), folds the low (earlier) half
	uint64_t stride_hi;                  // x^(8*STRIDE-1), folds the high half
	uint64_t cascade_lo[PMULL_ACCS - 1]; // fold accumulator k forward by (ACCS-1-k)*16 bytes
	uint64_t cascade_hi[PMULL_ACCS - 1];

	PmullConsts64() {
		stride_lo = PmullFoldConst64(PMULL_STRIDE + 8);
		stride_hi = PmullFoldConst64(PMULL_STRIDE);
		for (int k = 0; k < PMULL_ACCS - 1; k++) {
			uint64_t d = uint64_t(PMULL_ACCS - 1 - k) * 16;
			cascade_lo[k] = PmullFoldConst64(d + 8);
			cascade_hi[k] = PmullFoldConst64(d);
		}
	}
};

// The 128-bit vector ops the folding kernel needs, per ISA.
#ifdef DUCKDB_CRC_AARCH64_PMULL
typedef uint64x2_t CrcVec128;
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 VecLoad(const unsigned char *p) {
	return vreinterpretq_u64_u8(vld1q_u8(p));
}
DUCKDB_CRC_TARGET_PMULL inline void VecStore(unsigned char *p, CrcVec128 v) {
	vst1q_u8(p, vreinterpretq_u8_u64(v));
}
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 VecXor(CrcVec128 a, CrcVec128 b) {
	return veorq_u64(a, b);
}
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 VecFromU64(uint64_t lo) {
	return vcombine_u64(vcreate_u64(lo), vcreate_u64(0));
}
//! clmul(acc_lo, c_lo) ^ clmul(acc_hi, c_hi)
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 PmullFold(CrcVec128 acc, uint64_t c_lo, uint64_t c_hi) {
	poly128_t lo = vmull_p64((poly64_t)vgetq_lane_u64(acc, 0), (poly64_t)c_lo);
	poly128_t hi = vmull_p64((poly64_t)vgetq_lane_u64(acc, 1), (poly64_t)c_hi);
	return veorq_u64(vreinterpretq_u64_p128(lo), vreinterpretq_u64_p128(hi));
}
#else // DUCKDB_CRC_X86_PCLMUL
typedef __m128i CrcVec128;
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 VecLoad(const unsigned char *p) {
	return _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
}
DUCKDB_CRC_TARGET_PMULL inline void VecStore(unsigned char *p, CrcVec128 v) {
	_mm_storeu_si128(reinterpret_cast<__m128i *>(p), v);
}
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 VecXor(CrcVec128 a, CrcVec128 b) {
	return _mm_xor_si128(a, b);
}
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 VecFromU64(uint64_t lo) {
	return _mm_set_epi64x(0, int64_t(lo));
}
//! clmul(acc_lo, c_lo) ^ clmul(acc_hi, c_hi)
DUCKDB_CRC_TARGET_PMULL inline CrcVec128 PmullFold(CrcVec128 acc, uint64_t c_lo, uint64_t c_hi) {
	__m128i consts = _mm_set_epi64x(int64_t(c_hi), int64_t(c_lo));
	return _mm_xor_si128(_mm_clmulepi64_si128(acc, consts, 0x00), _mm_clmulepi64_si128(acc, consts, 0x11));
}
#endif

DUCKDB_CRC_TARGET_PMULL uint64_t HwRegPmull64(uint64_t r, const unsigned char *p, size_t len) {
	if (len < PMULL_STRIDE) {
		return EngineCrc64Nvme::SlicedReg(r, p, len);
	}
	static const PmullConsts64 c;
	CrcVec128 acc[PMULL_ACCS];
	for (int k = 0; k < PMULL_ACCS; k++) {
		acc[k] = VecLoad(p + size_t(16) * k);
	}
	// the incoming register enters through the first 8 message bytes
	acc[0] = VecXor(acc[0], VecFromU64(r));
	p += PMULL_STRIDE;
	len -= PMULL_STRIDE;
	while (len >= PMULL_STRIDE) {
		for (int k = 0; k < PMULL_ACCS; k++) {
			acc[k] = VecXor(PmullFold(acc[k], c.stride_lo, c.stride_hi), VecLoad(p + size_t(16) * k));
		}
		p += PMULL_STRIDE;
		len -= PMULL_STRIDE;
	}
	// fold the 8 accumulators into the last one
	CrcVec128 last = acc[PMULL_ACCS - 1];
	for (int k = 0; k < PMULL_ACCS - 1; k++) {
		last = VecXor(last, PmullFold(acc[k], c.cascade_lo[k], c.cascade_hi[k]));
	}
	// reduce: the accumulator's 16 bytes pushed through the table kernel from
	// register 0 are the register of everything folded; then the tail.
	unsigned char acc_bytes[16];
	VecStore(acc_bytes, last);
	return EngineCrc64Nvme::SlicedReg(EngineCrc64Nvme::SlicedReg(0, acc_bytes, 16), p, len);
}

#endif // DUCKDB_CRC_HW_CLMUL64

} // namespace

//===--------------------------------------------------------------------===//
// Public entry points
//===--------------------------------------------------------------------===//

uint32_t Crc32Ieee(uint32_t crc, const void *data, size_t len) {
#ifdef DUCKDB_CRC_AARCH64_CRC // the x86-64 crc32 instruction cannot do IEEE
	if (HasHwCrc32()) {
		auto p = static_cast<const unsigned char *>(data);
		return EngineCrc32Ieee::RegOut(HwReg32<false>(EngineCrc32Ieee::RegIn(crc), p, len));
	}
#endif
	return PortableValue<EngineCrc32Ieee, MULTI_LANES_32>(crc, data, len);
}

uint32_t Crc32c(uint32_t crc, const void *data, size_t len) {
#ifdef DUCKDB_CRC_HW_CRC32
	if (HasHwCrc32()) {
		auto p = static_cast<const unsigned char *>(data);
		return EngineCrc32c::RegOut(HwReg32<true>(EngineCrc32c::RegIn(crc), p, len));
	}
#endif
	return PortableValue<EngineCrc32c, MULTI_LANES_32>(crc, data, len);
}

uint64_t Crc64Nvme(uint64_t crc, const void *data, size_t len) {
#ifdef DUCKDB_CRC_HW_CLMUL64
	if (len >= PMULL_THRESHOLD && HasHwPmull()) {
		auto p = static_cast<const unsigned char *>(data);
		return EngineCrc64Nvme::RegOut(HwRegPmull64(EngineCrc64Nvme::RegIn(crc), p, len));
	}
#endif
	return PortableValue<EngineCrc64Nvme, MULTI_LANES_64>(crc, data, len);
}

uint32_t Crc32IeeeCombine(uint32_t crc_a, uint32_t crc_b, uint64_t len_b) {
	return EngineCrc32Ieee::Combine(crc_a, crc_b, len_b);
}

uint32_t Crc32cCombine(uint32_t crc_a, uint32_t crc_b, uint64_t len_b) {
	return EngineCrc32c::Combine(crc_a, crc_b, len_b);
}

uint64_t Crc64NvmeCombine(uint64_t crc_a, uint64_t crc_b, uint64_t len_b) {
	return EngineCrc64Nvme::Combine(crc_a, crc_b, len_b);
}

namespace crc_detail {

bool Crc32IeeeHardwareAvailable() {
#ifdef DUCKDB_CRC_AARCH64_CRC
	return HasHwCrc32();
#else
	return false; // the x86-64 crc32 instruction only implements Castagnoli
#endif
}

bool Crc32cHardwareAvailable() {
	return HasHwCrc32();
}

bool Crc64NvmeHardwareAvailable() {
	return HasHwPmull();
}

uint32_t Crc32IeeePortable(uint32_t crc, const void *data, size_t len) {
	return PortableValue<EngineCrc32Ieee, MULTI_LANES_32>(crc, data, len);
}

uint32_t Crc32cPortable(uint32_t crc, const void *data, size_t len) {
	return PortableValue<EngineCrc32c, MULTI_LANES_32>(crc, data, len);
}

uint64_t Crc64NvmePortable(uint64_t crc, const void *data, size_t len) {
	return PortableValue<EngineCrc64Nvme, MULTI_LANES_64>(crc, data, len);
}

} // namespace crc_detail

} // namespace duckdb
