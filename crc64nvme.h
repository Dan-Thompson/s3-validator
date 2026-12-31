#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace crc64nvme {

class Hasher {
public:
    void update(const std::uint8_t* data, std::size_t len);
    void update(const char* data, std::size_t len) {
        update(reinterpret_cast<const std::uint8_t*>(data), len);
    }
    std::uint64_t digest() const { return ~crc_; }

private:
    std::uint64_t crc_ = ~std::uint64_t{0};
};

bool hardware_available();
std::uint64_t combine(std::uint64_t crc1, std::uint64_t crc2, std::uint64_t len2);
std::string to_hex(std::uint64_t value);
std::string s3_base64(std::uint64_t crc);

} // namespace crc64nvme
