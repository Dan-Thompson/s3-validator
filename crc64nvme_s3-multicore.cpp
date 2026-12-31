#include "crc64nvme.h"
#include "linux_io.h"

#include <exception>
#include <iostream>
#include <string_view>
#include <unistd.h>

namespace crc64nvme {

bool self_test() {
    const std::string sample = "123456789";

    Hasher whole_hasher;
    whole_hasher.update(sample.data(), sample.size());
    const std::uint64_t whole = whole_hasher.digest();

    Hasher a;
    a.update(sample.data(), 4);
    const std::uint64_t crc_a = a.digest();

    Hasher b;
    b.update(sample.data() + 4, sample.size() - 4);
    const std::uint64_t crc_b = b.digest();

    const std::uint64_t combined = combine(crc_a, crc_b, sample.size() - 4);

    const bool ok =
        (whole == 0xAE8B14860A799888ull) &&
        (combined == whole) &&
        (s3_base64(whole) == "rosUhgp5mIg=");

    std::cout << "self-test input : " << sample << '\n';
    std::cout << "expected hex    : ae8b14860a799888\n";
    std::cout << "actual hex      : " << to_hex(whole) << '\n';
    std::cout << "combined hex    : " << to_hex(combined) << '\n';
    std::cout << "expected base64 : rosUhgp5mIg=\n";
    std::cout << "actual base64   : " << s3_base64(whole) << '\n';
    std::cout << (ok ? "SELF-TEST PASSED\n" : "SELF-TEST FAILED\n");

    return ok;
}

} // namespace crc64nvme

int usage(const char* program) {
    std::cerr << "Usage:\n"
              << "  " << program << " [file]\n"
              << "  " << program << " --mode auto|sequential|parallel file\n"
              << "  " << program << " --self-test\n";
    return 2;
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--self-test") {
            return crc64nvme::self_test() ? 0 : 1;
        }

        std::uint64_t crc = 0;

        if (argc == 1) {
            crc = crc64nvme::hash_fd(STDIN_FILENO);
        } else if (argc == 2 && std::string_view(argv[1]) != "--mode") {
            crc = crc64nvme::hash_file_parallel(argv[1]);
        } else if (argc == 4 && std::string_view(argv[1]) == "--mode") {
            const std::string_view value(argv[2]);
            auto mode = crc64nvme::ReadMode::automatic;
            if (value == "sequential") {
                mode = crc64nvme::ReadMode::sequential;
            } else if (value == "parallel") {
                mode = crc64nvme::ReadMode::parallel;
            } else if (value != "auto") {
                return usage(argv[0]);
            }
            crc = crc64nvme::hash_file_parallel(argv[3], mode);
        } else {
            return usage(argv[0]);
        }

        std::cout << crc64nvme::s3_base64(crc) << '\n';
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << '\n';
        return 1;
    }
}
