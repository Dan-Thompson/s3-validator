#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "crc64nvme.h"
#include "linux_io.h"

#ifdef BENCHMARK_AWS_CRT
#include <aws/checksums/checksums.h>
#include <aws/checksums/crc.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace {

template <class Hash>
void measure(const char* name, unsigned workers, std::size_t chunk, std::uint64_t bytes,
             std::uint64_t expected, Hash hash) {
    using Clock = std::chrono::steady_clock;
    std::array<double, 5> seconds{};
    for (auto& duration : seconds) {
        const auto start = Clock::now();
        const auto crc = hash();
        duration = std::chrono::duration<double>(Clock::now() - start).count();
        if (crc != expected) {
            throw std::runtime_error(std::string(name) + ": checksum mismatch");
        }
    }
    std::sort(seconds.begin(), seconds.end());
    std::cout << name << '\t' << workers << '\t' << chunk / 1024 << '\t'
              << std::fixed << std::setprecision(1)
              << bytes / (1024.0 * 1024.0) / seconds[seconds.size() / 2] << '\n';
}

template <class Run>
void sweep(unsigned limit, Run run) {
    for (unsigned workers : {1u, 2u, 4u, 8u, 16u, 32u}) {
        if (workers >= limit) {
            break;
        }
        run(workers);
    }
    run(limit);
}

void benchmark(const char* path) {
    const auto cpus = crc64nvme::available_cpus();
    std::cout << "Available CPUs: " << cpus << "\nMethod\tWorkers\tKiB/chunk\tMedian MiB/s\n";
    std::vector<std::uint8_t> data(128u << 20);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(i ^ (i >> 8) ^ (i >> 16) ^ (i >> 24));
    }
    auto memory_crc = [&] {
        crc64nvme::Hasher hasher;
        hasher.update(data.data(), data.size());
        return hasher.digest();
    };
    const auto reference = memory_crc();
    measure(crc64nvme::hardware_available() ? "SIMD" : "tables", 1, 0, data.size(),
            reference, memory_crc);
#ifdef BENCHMARK_AWS_CRT
    measure("AWS CRT", 1, 0, data.size(), reference, [&] {
        return aws_checksums_crc64nvme_ex(data.data(), data.size(), 0);
    });
#endif

    if (path && !std::filesystem::is_regular_file(path)) {
        throw std::runtime_error("Benchmark input must be a regular file");
    }
    std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(
        path ? std::fopen(path, "rb") : std::tmpfile(), &std::fclose);
    if (!file) {
        throw std::system_error(errno, std::generic_category(), "Cannot open benchmark file");
    }
    if (!path && (std::fwrite(data.data(), 1, data.size(), file.get()) != data.size() ||
                  std::fflush(file.get()) != 0)) {
        throw std::system_error(errno, std::generic_category(), "Cannot write benchmark file");
    }
    const int fd = fileno(file.get());
    struct stat info;
    if (::fstat(fd, &info) != 0) {
        throw std::system_error(errno, std::generic_category(), "Cannot stat benchmark file");
    }
    if (info.st_size <= 0) {
        throw std::runtime_error("Benchmark file must not be empty");
    }
    const auto size = static_cast<std::uint64_t>(info.st_size);
    auto rewind_file = [&] {
        if (::lseek(fd, 0, SEEK_SET) < 0) {
            throw std::system_error(errno, std::generic_category(), "Cannot rewind benchmark file");
        }
    };
    rewind_file();
    const auto expected = crc64nvme::hash_fd(fd);
    std::cout << "File bytes: " << size << '\n';
    measure("stream", 1, 0, size, expected, [&] {
        rewind_file();
        return crc64nvme::hash_fd(fd);
    });
    const auto readers = crc64nvme::workers_for(size, crc64nvme::kMinChunkSize, cpus);
    sweep(readers, [&](unsigned workers) {
        measure("ranges", workers, 0, size, expected, [&] {
            return crc64nvme::hash_file_ranges(fd, size, workers);
        });
    });
    if (cpus > 1) {
        for (std::size_t chunk : {128u << 10, 256u << 10, 512u << 10, 1u << 20, 2u << 20}) {
            const auto limit = crc64nvme::workers_for(size, chunk, cpus - 1);
            sweep(limit, [&](unsigned workers) {
                measure("pipeline", workers, chunk, size, expected, [&] {
                    rewind_file();
                    return crc64nvme::hash_file_pipeline(fd, size, workers, chunk);
                });
            });
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 2) {
        std::cerr << "Usage: " << argv[0] << " [file]\n";
        return 2;
    }
#ifdef BENCHMARK_AWS_CRT
    aws_checksums_library_init(aws_default_allocator());
#endif
    int result = 0;
    try {
        benchmark(argv[1]);
    } catch (const std::exception& error) {
        std::cerr << "Benchmark failed: " << error.what() << '\n';
        result = 1;
    }
#ifdef BENCHMARK_AWS_CRT
    aws_checksums_library_clean_up();
#endif
    return result;
}
