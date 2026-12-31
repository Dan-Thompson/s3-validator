# S3 CRC64/NVME

Build on Linux with a C++17 compiler and GNU Make. The CLI prints the full-object
CRC64/NVME checksum as a single Base64 line in S3 byte order.

```sh
make -j all portable
make test   # also requires Python 3
build/crc64nvme_s3_multi --self-test
build/crc64nvme_s3_multi file.bin
build/crc64nvme_s3_multi < file.bin
build/crc64nvme_s3_multi --mode parallel file.bin
```

The default build selects ARM PMULL or x86 PCLMUL when available. The
`_portable` binary uses software tables and still requires Linux.

## I/O and CPU selection

`--mode auto` (the default) chooses parallel reads for tmpfs, ramfs and devices
Linux reports as non-rotational. It uses sequential reads for rotational,
network and unrecognized storage. Override detection with `--mode parallel` or
`--mode sequential`, for example on RAID or virtual disks.

Standard input, files up to 4 MiB and single-CPU runs use one reader and hasher.
For larger files the program uses as many threads as there is work for, subject
to CPU affinity and visible cgroup CPU quotas. Fractional quotas round up.
Detection checks the standard cgroup v2 and common v1 CPU controller paths
under `/sys/fs/cgroup`, including parent limits. Use `taskset` to restrict CPUs.

- **Parallel:** each thread reads and hashes independent ranges with a 128 KiB
  buffer. The 4 MiB target limits thread startup for small files. Up to 16
  ranges per thread help balance faster and slower CPUs.
- **Sequential:** one thread reads in order; the remaining threads hash chunks.
  One buffer per worker plus one for the reader keeps memory independent of file
  size. Chunks are 1 MiB for 1-2 workers, 512 KiB for 3-7, and 256 KiB for 8 or
  more. Larger chunks reduce handoffs; smaller ones reduce the working set of
  deep queues.

## Benchmarks

```sh
make benchmark
make benchmark BENCH_FILE=/path/to/large-file
make benchmark-aws
```

The standalone benchmark uses a deterministic 128 MiB memory buffer and, by
default, a temporary file containing the same data. `BENCH_FILE` substitutes
an existing nonempty regular file for the I/O tests only. Use a stable file:
the benchmark reads it many times. Results are median MiB/s over five runs.
Every timed checksum must match the reference for that input.

The file tests include thread setup and combination. They compare a stream
with 1, 2, 4, 8, 16 and 32 hashing workers where possible, plus the maximum
available for the input. The pipeline uses one additional reader within the
CPU budget and tests 128 KiB through 2 MiB chunks. A zero chunk column means
the pipeline chunk setting does not apply. Reads warm the page cache; these
results do not measure cold disk speed.

`benchmark-aws` also compares the same in-memory input against the AWS Common
Runtime. Only this target needs [aws-c-common](https://github.com/awslabs/aws-c-common)
and [aws-checksums](https://github.com/awslabs/aws-checksums) with
`aws_checksums_crc64nvme_ex`. For libraries installed outside the default
search paths, use e.g. `make benchmark-aws CPPFLAGS=-I/opt/aws/include LDFLAGS=-L/opt/aws/lib`.

The [CRC implementation](crc64nvme.cpp), [Linux file processing](linux_io.cpp)
and [CLI](crc64nvme_s3-multicore.cpp) compile separately. Tests and benchmarks
link the same core objects as the CLI.
