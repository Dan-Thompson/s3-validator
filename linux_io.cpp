#ifndef __linux__
#error "This program requires Linux"
#endif

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "linux_io.h"
#include "crc64nvme.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <linux/magic.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace crc64nvme {
namespace {

// Amortize read calls on streams, but halve the footprint for concurrent readers.
constexpr std::size_t kReadBufferSize = 256ull << 10;
constexpr std::size_t kRangeBufferSize = 128ull << 10;

class FileDescriptor {
public:
    explicit FileDescriptor(int fd) : fd_(fd) {}
    ~FileDescriptor() { if (fd_ >= 0) ::close(fd_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    int get() const { return fd_; }

private:
    int fd_;
};

unsigned affinity_cpus() {
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) {
        const auto count = CPU_COUNT(&allowed);
        if (count > 0) {
            return static_cast<unsigned>(count);
        }
    }
    return std::max(1u, std::thread::hardware_concurrency());
}

// Quotas are inherited. Check every visible ancestor, rounding fractional CPUs
// up so that the final worker can use the remainder of a period.
unsigned quota_cpus(const std::filesystem::path& root, const std::filesystem::path& group,
                    bool unified, unsigned limit) {
    const auto relative = group.lexically_normal().relative_path();
    auto directory = relative.empty() ? root : root / relative;
    for (;;) {
        std::int64_t quota = 0, period = 0;
        if (unified) {
            std::ifstream(directory / "cpu.max") >> quota >> period;
        } else {
            std::ifstream(directory / "cpu.cfs_quota_us") >> quota;
            std::ifstream(directory / "cpu.cfs_period_us") >> period;
        }
        // Unavailable controllers, "max" (v2) and -1 (v1) impose no local cap.
        if (quota > 0 && period > 0) {
            limit = std::min<std::int64_t>(limit, 1 + (quota - 1) / period);
        }
        if (directory == root || limit == 1) {
            return limit;
        }
        directory = directory.parent_path();
    }
}

} // namespace

unsigned available_cpus() {
    auto limit = affinity_cpus();
    std::ifstream groups("/proc/self/cgroup");
    std::string entry;
    while (limit > 1 && std::getline(groups, entry)) {
        const auto first = entry.find(':');
        if (first == std::string::npos) {
            continue;
        }
        const auto last = entry.find(':', first + 1);
        if (last == std::string::npos || last + 1 >= entry.size() || entry[last + 1] != '/') {
            continue;
        }
        const auto controllers = entry.substr(first + 1, last - first - 1);
        const auto group = entry.substr(last + 1);
        if (controllers.empty()) {
            limit = quota_cpus("/sys/fs/cgroup", group, true, limit);
        } else if (("," + controllers + ",").find(",cpu,") != std::string::npos) {
            for (const auto* root : {"/sys/fs/cgroup/cpu", "/sys/fs/cgroup/cpu,cpuacct",
                                     "/sys/fs/cgroup/cpuacct,cpu"}) {
                limit = quota_cpus(root, group, false, limit);
            }
        }
    }
    return limit;
}

unsigned workers_for(std::uint64_t file_size, std::size_t chunk_size, unsigned limit) {
    if (limit == 0 || chunk_size == 0) {
        throw std::invalid_argument("Hashing requires workers and a nonzero chunk size");
    }
    return file_size == 0 ? 0 : std::min<std::uint64_t>(limit, 1 + (file_size - 1) / chunk_size);
}

std::size_t read_some(int fd, std::uint8_t* data, std::size_t length) {
    for (;;) {
        const auto count = ::read(fd, data, length);
        if (count >= 0) {
            return static_cast<std::size_t>(count);
        }
        if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "Failed to read input");
        }
    }
}

void read_exact(int fd, std::uint8_t* data, std::size_t length) {
    while (length != 0) {
        const auto count = read_some(fd, data, length);
        if (count == 0) {
            throw std::runtime_error("Unexpected end of file while reading input file");
        }
        data += count;
        length -= count;
    }
}

std::uint64_t hash_fd(int fd) {
    Hasher hasher;
    std::unique_ptr<std::uint8_t[]> buffer(new std::uint8_t[kReadBufferSize]);
    while (const auto count = read_some(fd, buffer.get(), kReadBufferSize)) {
        hasher.update(buffer.get(), count);
    }
    return hasher.digest();
}

std::uint64_t hash_file_pipeline(int fd, std::uint64_t file_size, unsigned workers,
                                 std::size_t chunk_size) {
    workers = workers_for(file_size, chunk_size, workers);
    if (workers == 0) {
        return 0;
    }
    // One reader preserves sequential HDD access. Workers hash independent
    // chunks while the reader fills the next buffer, also overlapping SSD I/O.
    struct Chunk {
        std::unique_ptr<std::uint8_t[]> data;
        std::size_t length = 0;
        std::uint64_t crc = 0;
        bool done = false;
    };
    std::vector<Chunk> slots(workers + 1);
    for (auto& slot : slots) {
        slot.data.reset(new std::uint8_t[chunk_size]);
    }

    std::mutex mutex;
    std::condition_variable ready, completed;
    std::uint64_t submitted = 0, claimed = 0, consumed = 0;
    bool stopping = false;
    std::exception_ptr worker_error;

    auto worker = [&] {
        try {
            for (;;) {
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock, [&] { return stopping || claimed < submitted; });
                if (stopping) {
                    return;
                }
                auto& slot = slots[claimed++ % slots.size()];
                lock.unlock();
                Hasher hasher;
                hasher.update(slot.data.get(), slot.length);
                const auto crc = hasher.digest();
                lock.lock();
                slot.crc = crc;
                slot.done = true;
                lock.unlock();
                completed.notify_one();
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                worker_error = std::current_exception();
                stopping = true;
            }
            ready.notify_all();
            completed.notify_one();
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(workers);
    auto stop_and_join = [&] {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        ready.notify_all();
        for (auto& thread : threads) {
            thread.join();
        }
    };

    std::uint64_t crc = 0;
    auto consume = [&] {
        auto& slot = slots[consumed % slots.size()];
        std::unique_lock<std::mutex> lock(mutex);
        completed.wait(lock, [&] { return worker_error || slot.done; });
        if (worker_error) {
            std::rethrow_exception(worker_error);
        }
        lock.unlock();
        crc = consumed == 0 ? slot.crc : combine(crc, slot.crc, slot.length);
        ++consumed;
    };

    try {
        for (unsigned i = 0; i < workers; ++i) {
            threads.emplace_back(worker);
        }
        auto remaining = file_size;
        while (remaining != 0) {
            if (submitted - consumed == slots.size()) {
                consume();
            }
            auto& slot = slots[submitted % slots.size()];
            slot.length = static_cast<std::size_t>(
                std::min<std::uint64_t>(remaining, chunk_size));
            slot.done = false;
            read_exact(fd, slot.data.get(), slot.length);
            remaining -= slot.length;
            {
                std::lock_guard<std::mutex> lock(mutex);
                ++submitted;
            }
            ready.notify_one();
        }
        while (consumed != submitted) {
            consume();
        }
    } catch (...) {
        stop_and_join();
        throw;
    }
    stop_and_join();
    return crc;
}

bool prefer_parallel_reads(int fd, const struct stat& info) {
    struct statfs filesystem;
    if (::fstatfs(fd, &filesystem) == 0 &&
        (filesystem.f_type == TMPFS_MAGIC || filesystem.f_type == RAMFS_MAGIC)) {
        return true;
    }
    // Trust the kernel's logical block queue, including device-mapper stacks.
    // Partitions inherit their parent disk's rotational setting. Unknown and
    // network filesystems retain the conservative sequential-reader path.
    std::error_code error;
    auto device = std::filesystem::canonical(
        "/sys/dev/block/" + std::to_string(major(info.st_dev)) + ":" +
        std::to_string(minor(info.st_dev)), error);
    if (error) {
        return false;
    }
    while (device != device.root_path()) {
        std::ifstream rotational(device / "queue/rotational");
        char value;
        if (rotational.get(value) && (value == '0' || value == '1')) {
            return value == '0';
        }
        device = device.parent_path();
    }
    return false;
}

std::uint64_t hash_file_ranges(int fd, std::uint64_t file_size, unsigned max_workers) {
    const auto workers = workers_for(file_size, kMinChunkSize, max_workers);
    if (workers == 0) {
        return 0;
    }
    // Up to 16 ranges per core balance uneven cores without per-file-size storage.
    const auto ranges = workers_for(file_size, kMinChunkSize, workers * 16u);
    const auto range_size = file_size / ranges;
    const auto extra = file_size % ranges;
    std::vector<std::uint64_t> crcs(ranges);
    std::atomic<unsigned> next_range{0};
    std::vector<std::exception_ptr> errors(workers);
    std::atomic<bool> cancelled{false};
    auto worker = [&](unsigned index) {
        try {
            std::unique_ptr<std::uint8_t[]> buffer(new std::uint8_t[kRangeBufferSize]);
            for (;;) {
                const auto range = next_range.fetch_add(1, std::memory_order_relaxed);
                if (range >= ranges) {
                    return;
                }
                auto offset = range * range_size + std::min<std::uint64_t>(range, extra);
                auto remaining = range_size + (range < extra);
                Hasher hasher;
                while (remaining != 0) {
                    if (cancelled.load(std::memory_order_relaxed)) {
                        return;
                    }
                    const auto want = static_cast<std::size_t>(
                        std::min<std::uint64_t>(remaining, kRangeBufferSize));
                    const auto count = ::pread(fd, buffer.get(), want, static_cast<off_t>(offset));
                    if (count < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        throw std::system_error(errno, std::generic_category(), "Failed to read input");
                    }
                    if (count == 0) {
                        throw std::runtime_error("Unexpected end of file while reading input file");
                    }
                    hasher.update(buffer.get(), static_cast<std::size_t>(count));
                    offset += static_cast<std::uint64_t>(count);
                    remaining -= static_cast<std::uint64_t>(count);
                }
                crcs[range] = hasher.digest();
            }
        } catch (...) {
            errors[index] = std::current_exception();
            cancelled.store(true, std::memory_order_relaxed);
        }
    };
    std::vector<std::thread> threads;
    threads.reserve(workers - 1);
    try {
        for (unsigned i = 1; i < workers; ++i) {
            threads.emplace_back(worker, i);
        }
    } catch (...) {
        cancelled.store(true, std::memory_order_relaxed);
        for (auto& thread : threads) {
            thread.join();
        }
        throw;
    }
    worker(0);
    for (auto& thread : threads) {
        thread.join();
    }
    for (const auto& error : errors) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
    auto crc = crcs[0];
    for (unsigned i = 1; i < ranges; ++i) {
        crc = combine(crc, crcs[i], range_size + (i < extra));
    }
    return crc;
}

std::uint64_t hash_file_parallel(const std::string& path, ReadMode mode) {
    // Nonblocking open lets fstat reject FIFOs without waiting for a writer.
    // Linux ignores O_NONBLOCK for regular files.
    FileDescriptor file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (file.get() < 0) {
        throw std::system_error(errno, std::generic_category(), "Could not open file: " + path);
    }
    struct stat info;
    if (::fstat(file.get(), &info) != 0) {
        throw std::system_error(errno, std::generic_category(), "Could not stat input file");
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) {
        throw std::runtime_error("Input is not a regular file: " + path);
    }
    const auto file_size = static_cast<std::uint64_t>(info.st_size);
    if (file_size == 0) {
        return 0;
    }
    const auto cpus = file_size > kMinChunkSize ? available_cpus() : 1u;
    if (cpus > 1 && (mode == ReadMode::parallel ||
                     (mode == ReadMode::automatic && prefer_parallel_reads(file.get(), info)))) {
        return hash_file_ranges(file.get(), file_size, cpus);
    }
    // Advisory only: unsupported filesystems can ignore this hint.
    (void)posix_fadvise(file.get(), 0, 0, POSIX_FADV_SEQUENTIAL);
    if (cpus > 1) {
        // Reserve one CPU for the reader. Larger chunks amortize handoffs with
        // few workers; smaller chunks bound the memory cost of deeper queues.
        const auto workers = cpus - 1;
        const std::size_t chunk_size = workers < 3 ? 1u << 20 :
                                       workers < 8 ? 512u << 10 : 256u << 10;
        return hash_file_pipeline(file.get(), file_size, workers, chunk_size);
    }

    Hasher hasher;
    const auto buffer_size = static_cast<std::size_t>(
        std::min<std::uint64_t>(kReadBufferSize, file_size));
    std::unique_ptr<std::uint8_t[]> buffer(new std::uint8_t[buffer_size]);
    auto remaining = file_size;
    while (remaining != 0) {
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, buffer_size));
        read_exact(file.get(), buffer.get(), count);
        hasher.update(buffer.get(), count);
        remaining -= count;
    }
    return hasher.digest();
}

} // namespace crc64nvme
