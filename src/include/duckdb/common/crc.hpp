//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/crc.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

//===--------------------------------------------------------------------===//
// Fast CRCs from one templated engine: CRC-32/IEEE (the gzip/zlib checksum),
// CRC32C (Castagnoli) and CRC-64/NVMe - the latter two are the checksums S3's
// default integrity protection puts on every upload (x-amz-checksum-crc32c /
// x-amz-checksum-crc64nvme). The portable kernel is multi-stream slicing-by-16
// with compile-time tables; partial CRCs are merged with precomputed GF(2)
// shift matrices. Plain C++17, self-contained (includes nothing beyond
// <cstddef>/<cstdint>), so extensions (httpfs, aws) can link it as-is. Where
// the CPU has CRC or carry-less-multiply instructions (aarch64 FEAT_CRC/PMULL,
// x86-64 SSE4.2/PCLMULQDQ), a hardware kernel is selected at runtime.
//
// API convention is zlib's: value-in/value-out with 0 as the starting value,
// so `crc = Crc32c(crc, p, n)` over consecutive chunks IS the streaming update
// API, and one-shot equals chunked by construction (init/xorout are folded in
// at the call boundaries).
//===--------------------------------------------------------------------===//

#include <cstddef>
#include <cstdint>

namespace duckdb {

//! CRC-32/IEEE (gzip, zlib; reflected polynomial 0xEDB88320). Pass 0 to start,
//! the previous return value to continue.
uint32_t Crc32Ieee(uint32_t crc, const void *data, size_t len);
//! CRC32C (Castagnoli, reflected polynomial 0x82F63B78). Pass 0 to start, the
//! previous return value to continue.
uint32_t Crc32c(uint32_t crc, const void *data, size_t len);
//! CRC-64/NVMe (reflected polynomial 0x9A6C9329AC4BC9B5, init/xorout all-ones).
//! Pass 0 to start, the previous return value to continue.
uint64_t Crc64Nvme(uint64_t crc, const void *data, size_t len);

//! CRC of concat(A, B) from crc(A), crc(B) and |B| - O(log |B|) GF(2)
//! matrix-vector products over the precomputed zero-advance matrices.
uint32_t Crc32IeeeCombine(uint32_t crc_a, uint32_t crc_b, uint64_t len_b);
uint32_t Crc32cCombine(uint32_t crc_a, uint32_t crc_b, uint64_t len_b);
uint64_t Crc64NvmeCombine(uint64_t crc_a, uint64_t crc_b, uint64_t len_b);

namespace crc_detail {

// Test seams. The public entry points pick the hardware kernel on their own;
// these exist so tests can run the portable path against it.

//! True when the public entry point runs on a hardware kernel on this build
//! and CPU. CRC-32/IEEE is aarch64-only: the x86-64 crc32 instruction
//! implements the Castagnoli polynomial exclusively.
bool Crc32IeeeHardwareAvailable();
bool Crc32cHardwareAvailable();
bool Crc64NvmeHardwareAvailable();

//! The portable path (what the public entry points run when no hardware
//! kernel is available), regardless of what this CPU supports.
uint32_t Crc32IeeePortable(uint32_t crc, const void *data, size_t len);
uint32_t Crc32cPortable(uint32_t crc, const void *data, size_t len);
uint64_t Crc64NvmePortable(uint64_t crc, const void *data, size_t len);

} // namespace crc_detail

} // namespace duckdb
