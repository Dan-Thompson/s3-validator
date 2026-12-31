#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace crc64nvme {

enum class ReadMode { automatic, sequential, parallel };

// Keep thread setup and range combination small relative to useful work.
constexpr std::size_t kMinChunkSize = 4ull << 20;

unsigned available_cpus();
unsigned workers_for(std::uint64_t file_size, std::size_t chunk_size, unsigned limit);
std::size_t read_some(int fd, std::uint8_t* data, std::size_t length);
std::uint64_t hash_fd(int fd);
std::uint64_t hash_file_pipeline(int fd, std::uint64_t file_size, unsigned workers,
                                 std::size_t chunk_size);
std::uint64_t hash_file_ranges(int fd, std::uint64_t file_size, unsigned max_workers);
std::uint64_t hash_file_parallel(const std::string& path, ReadMode mode = ReadMode::automatic);

} // namespace crc64nvme
