#include "crc64nvme.h"

#include <array>
#include <cstring>
#include <iomanip>
#include <sstream>

#if !defined(CRC64NVME_PORTABLE) && \
    defined(__aarch64__) && \
    (defined(__ARM_FEATURE_CRYPTO) || defined(__GNUC__) || defined(__clang__)) && \
    (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#include <arm_neon.h>
#define CRC64NVME_ARM_PMULL 1
#ifndef __ARM_FEATURE_CRYPTO
#include <asm/hwcap.h>
#include <sys/auxv.h>
#define CRC64NVME_ARM_RUNTIME 1
#define CRC64NVME_HW_TARGET __attribute__((target("+crypto")))
#else
#define CRC64NVME_HW_TARGET
#endif
#elif !defined(CRC64NVME_PORTABLE) && \
      (defined(__x86_64__) || defined(__i386__)) && \
      (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CRC64NVME_X86_PCLMUL 1
#define CRC64NVME_HW_TARGET __attribute__((target("pclmul,sse2")))
#endif

namespace crc64nvme {

constexpr std::uint64_t kReflectedPoly = 0x9A6C9329AC4BC9B5ull;

// Each slice advances a byte by one more position in the CRC. Keeping these
// tables in read-only memory avoids startup work and processes 16 bytes at once.
constexpr auto make_tables() {
    std::array<std::array<std::uint64_t, 256>, 16> tables{};
    for (std::uint64_t i = 0; i < 256; ++i) {
        std::uint64_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 1ull) {
                crc = (crc >> 1) ^ kReflectedPoly;
            } else {
                crc >>= 1;
            }
        }
        tables[0][static_cast<std::size_t>(i)] = crc;
    }
    for (std::size_t slice = 1; slice < tables.size(); ++slice) {
        for (std::size_t i = 0; i < 256; ++i) {
            const auto crc = tables[slice - 1][i];
            tables[slice][i] = tables[0][crc & 0xff] ^ (crc >> 8);
        }
    }
    return tables;
}

alignas(64) constexpr auto kTables = make_tables();

#if defined(CRC64NVME_ARM_PMULL) || defined(CRC64NVME_X86_PCLMUL)

// bit_reverse(x^n mod polynomial), represented in reflected CRC bit order.
// Generate every coefficient at compile time; no runtime polynomial division.
constexpr std::uint64_t fold_constant(unsigned n) {
    std::uint64_t value = std::uint64_t{1} << 63;
    for (unsigned i = 0; i < n; ++i) {
        value = (value >> 1) ^ ((value & 1) ? kReflectedPoly : 0);
    }
    return value;
}

constexpr auto make_fold_coefficients() {
    std::array<std::array<std::uint64_t, 2>, 8> coefficients{};
    for (unsigned i = 0; i < coefficients.size(); ++i) {
        const unsigned bits = (i + 1) * 128;
        coefficients[i] = {fold_constant(bits + 63), fold_constant(bits - 1)};
    }
    return coefficients;
}
constexpr auto kFoldCoefficients = make_fold_coefficients();

#ifdef CRC64NVME_ARM_PMULL
using CrcVector = uint64x2_t;
CRC64NVME_HW_TARGET inline CrcVector vector_load(const std::uint8_t* p) {
    return vreinterpretq_u64_u8(vld1q_u8(p));
}
CRC64NVME_HW_TARGET inline CrcVector vector_xor(CrcVector a, CrcVector b) {
    return veorq_u64(a, b);
}
CRC64NVME_HW_TARGET inline CrcVector vector_crc(std::uint64_t crc) {
    return vsetq_lane_u64(crc, vdupq_n_u64(0), 0);
}
CRC64NVME_HW_TARGET inline CrcVector vector_fold(CrcVector x, CrcVector coefficients) {
    const auto low = vmull_p64(vgetq_lane_u64(x, 0), vgetq_lane_u64(coefficients, 0));
    const auto high = vmull_p64(vgetq_lane_u64(x, 1), vgetq_lane_u64(coefficients, 1));
    return veorq_u64(vreinterpretq_u64_p128(low), vreinterpretq_u64_p128(high));
}
CRC64NVME_HW_TARGET inline void vector_store(std::uint8_t* p, CrcVector x) {
    vst1q_u8(p, vreinterpretq_u8_u64(x));
}
#else
using CrcVector = __m128i;
CRC64NVME_HW_TARGET inline CrcVector vector_load(const std::uint8_t* p) {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
}
CRC64NVME_HW_TARGET inline CrcVector vector_xor(CrcVector a, CrcVector b) {
    return _mm_xor_si128(a, b);
}
CRC64NVME_HW_TARGET inline CrcVector vector_crc(std::uint64_t crc) {
    return _mm_set_epi64x(0, static_cast<long long>(crc));
}
CRC64NVME_HW_TARGET inline CrcVector vector_fold(CrcVector x, CrcVector coefficients) {
    return _mm_xor_si128(_mm_clmulepi64_si128(x, coefficients, 0x00),
                         _mm_clmulepi64_si128(x, coefficients, 0x11));
}
CRC64NVME_HW_TARGET inline void vector_store(std::uint8_t* p, CrcVector x) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p), x);
}
#endif

// Eight independent polynomial accumulators hide multiplication latency.
// Consumes only complete 128-byte blocks. The caller hashes the remaining tail.
CRC64NVME_HW_TARGET inline std::uint64_t update_hardware_blocks(
    std::uint64_t crc, const std::uint8_t*& data, std::size_t& len) {
    const auto* cursor = data;
    auto remaining = len;
    CrcVector lanes[8];
    for (unsigned i = 0; i < 8; ++i) {
        lanes[i] = vector_load(cursor + i * 16);
    }
    lanes[0] = vector_xor(lanes[0], vector_crc(crc));
    cursor += 128;
    remaining -= 128;
    const auto stride = vector_load(reinterpret_cast<const std::uint8_t*>(kFoldCoefficients[7].data()));
    while (remaining >= 128) {
        for (unsigned i = 0; i < 8; ++i) {
            lanes[i] = vector_xor(vector_fold(lanes[i], stride), vector_load(cursor + i * 16));
        }
        cursor += 128;
        remaining -= 128;
    }
    auto folded = lanes[7];
    for (unsigned i = 0; i < 7; ++i) {
        const auto coefficients = vector_load(reinterpret_cast<const std::uint8_t*>(kFoldCoefficients[6 - i].data()));
        folded = vector_xor(folded, vector_fold(lanes[i], coefficients));
    }
    // The folded block represents the same polynomial as the entire input.
    // Reduce its 16 bytes through the portable tables, avoiding a second reducer.
    alignas(16) std::uint8_t bytes[16];
    vector_store(bytes, folded);
    crc = 0;
    for (unsigned i = 0; i < 16; ++i) {
        crc ^= kTables[15 - i][bytes[i]];
    }
    data = cursor;
    len = remaining;
    return crc;
}

bool hardware_available() {
#if defined(CRC64NVME_ARM_RUNTIME)
    static const bool supported = (getauxval(AT_HWCAP) & HWCAP_PMULL) != 0;
    return supported;
#elif defined(CRC64NVME_X86_PCLMUL)
    static const bool supported = __builtin_cpu_supports("pclmul") && __builtin_cpu_supports("sse2");
    return supported;
#else
    return true;
#endif
}

inline std::uint64_t update_hardware(
    std::uint64_t crc, const std::uint8_t*& data, std::size_t& len) {
    if (len >= 128 && hardware_available()) {
        return update_hardware_blocks(crc, data, len);
    }
    return crc;
}
#else
bool hardware_available() { return false; }
#endif

std::uint64_t load_le64(const std::uint8_t* data) {
    // memcpy allows unaligned input without violating strict aliasing.
    std::uint64_t value;
    std::memcpy(&value, data, sizeof(value));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    value = __builtin_bswap64(value);
#endif
    return value;
}

void Hasher::update(const std::uint8_t* data, std::size_t len) {
    auto crc = crc_;
#if defined(CRC64NVME_ARM_PMULL) || defined(CRC64NVME_X86_PCLMUL)
    crc = update_hardware(crc, data, len);
#endif
    while (len >= 16) {
        const auto first = crc ^ load_le64(data);
        crc = kTables[15][ first        & 0xff] ^
              kTables[14][(first >>  8) & 0xff] ^
              kTables[13][(first >> 16) & 0xff] ^
              kTables[12][(first >> 24) & 0xff] ^
              kTables[11][(first >> 32) & 0xff] ^
              kTables[10][(first >> 40) & 0xff] ^
              kTables[ 9][(first >> 48) & 0xff] ^
              kTables[ 8][ first >> 56] ^
              kTables[ 7][data[ 8]] ^
              kTables[ 6][data[ 9]] ^
              kTables[ 5][data[10]] ^
              kTables[ 4][data[11]] ^
              kTables[ 3][data[12]] ^
              kTables[ 2][data[13]] ^
              kTables[ 1][data[14]] ^
              kTables[ 0][data[15]];
        data += 16;
        len -= 16;
    }
    while (len-- != 0) {
        crc = kTables[0][static_cast<std::uint8_t>(crc ^ *data++)] ^ (crc >> 8);
    }
    crc_ = crc;
}

std::string to_hex(std::uint64_t value) {
    std::ostringstream oss;
    oss << std::hex << std::nouppercase << std::setfill('0') << std::setw(16) << value;
    return oss.str();
}

std::array<std::uint8_t, 8> to_big_endian_bytes(std::uint64_t value) {
    return {
        static_cast<std::uint8_t>((value >> 56) & 0xFF),
        static_cast<std::uint8_t>((value >> 48) & 0xFF),
        static_cast<std::uint8_t>((value >> 40) & 0xFF),
        static_cast<std::uint8_t>((value >> 32) & 0xFF),
        static_cast<std::uint8_t>((value >> 24) & 0xFF),
        static_cast<std::uint8_t>((value >> 16) & 0xFF),
        static_cast<std::uint8_t>((value >> 8) & 0xFF),
        static_cast<std::uint8_t>(value & 0xFF)
    };
}

std::string base64_encode(const std::uint8_t* data, std::size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string out;
    out.reserve(((len + 2) / 3) * 4);

    for (std::size_t i = 0; i < len; i += 3) {
        const std::uint32_t b0 = data[i];
        const std::uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const std::uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const std::uint32_t triple = (b0 << 16) | (b1 << 8) | b2;

        out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
        out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kAlphabet[(triple >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kAlphabet[triple & 0x3F] : '=');
    }

    return out;
}

std::string s3_base64(std::uint64_t crc) {
    const auto bytes = to_big_endian_bytes(crc);
    return base64_encode(bytes.data(), bytes.size());
}

// Polynomial multiplication in reflected bit order; bit 63 represents one.
constexpr std::uint64_t multiply_mod(std::uint64_t a, std::uint64_t b) {
    std::uint64_t result = 0;
    while (a != 0) {
        if (a & (std::uint64_t{1} << 63)) {
            result ^= b;
        }
        a <<= 1;
        b = (b >> 1) ^ ((b & 1) ? kReflectedPoly : 0);
    }
    return result;
}

constexpr auto make_shift_factors() {
    std::array<std::uint64_t, 64> factors{};
    factors[0] = std::uint64_t{1} << 63;
    for (unsigned bit = 0; bit < 8; ++bit) {
        factors[0] = (factors[0] >> 1) ^ ((factors[0] & 1) ? kReflectedPoly : 0);
    }
    for (std::size_t i = 1; i < factors.size(); ++i) {
        factors[i] = multiply_mod(factors[i - 1], factors[i - 1]);
    }
    return factors;
}

// factors[n] advances a CRC by 2^n bytes. Only 512 bytes of read-only data,
// with no runtime matrix generation or per-range polynomial division.
constexpr auto kShiftFactors = make_shift_factors();

// Combine two finalized CRC64/NVME values:
// crc(A || B) = combine(crc(A), crc(B), len(B))
std::uint64_t combine(std::uint64_t crc1, std::uint64_t crc2, std::uint64_t len2) {
    if (len2 == 0) {
        return crc1;
    }

    std::size_t bit = 0;
    while (len2 != 0) {
        if (len2 & 1ull) {
            crc1 = multiply_mod(kShiftFactors[bit], crc1);
        }
        len2 >>= 1;
        ++bit;
    }

    return crc1 ^ crc2;
}

} // namespace crc64nvme
