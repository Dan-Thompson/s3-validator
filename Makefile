CXX ?= c++
CXXFLAGS ?= -O3
PYTHON ?= python3

BUILD_DIR ?= build
MULTI_BIN := $(BUILD_DIR)/crc64nvme_s3_multi
PORTABLE_BIN := $(BUILD_DIR)/crc64nvme_s3_multi_portable
TEST_BIN := $(BUILD_DIR)/test_crc64nvme
PORTABLE_TEST_BIN := $(BUILD_DIR)/test_crc64nvme_portable
BENCH_BIN := $(BUILD_DIR)/benchmark
AWS_BENCH_BIN := $(BUILD_DIR)/benchmark_aws
CLI_OBJ := $(BUILD_DIR)/crc64nvme_s3-multicore.o
TEST_OBJ := $(BUILD_DIR)/tests/test_crc64nvme.o
CORE := $(BUILD_DIR)/crc64nvme.o $(BUILD_DIR)/linux_io.o
PORTABLE_CORE := $(BUILD_DIR)/crc64nvme_portable.o $(BUILD_DIR)/linux_io.o
OBJECTS := $(CORE) $(CLI_OBJ) $(TEST_OBJ) $(BUILD_DIR)/benchmark.o

.PHONY: all portable clean test benchmark benchmark-aws

all: $(MULTI_BIN)

# Software-only CRC build; still requires Linux.
portable: $(PORTABLE_BIN)

$(MULTI_BIN): $(CLI_OBJ) $(CORE)
$(PORTABLE_BIN): $(CLI_OBJ) $(PORTABLE_CORE)
$(TEST_BIN): $(TEST_OBJ) $(CORE)
$(PORTABLE_TEST_BIN): $(TEST_OBJ) $(PORTABLE_CORE)
$(BENCH_BIN): $(BUILD_DIR)/benchmark.o $(CORE)
$(AWS_BENCH_BIN): $(BUILD_DIR)/benchmark_aws.o $(CORE)
$(AWS_BENCH_BIN): override LDLIBS += -laws-checksums -laws-c-common

$(MULTI_BIN) $(PORTABLE_BIN) $(TEST_BIN) $(PORTABLE_TEST_BIN) $(BENCH_BIN) $(AWS_BENCH_BIN):
	$(CXX) $(CXXFLAGS) -pthread $(LDFLAGS) $^ $(LDLIBS) -o $@

$(OBJECTS): $(BUILD_DIR)/%.o: %.cpp
$(BUILD_DIR)/crc64nvme_portable.o: override CPPFLAGS += -DCRC64NVME_PORTABLE
$(BUILD_DIR)/crc64nvme_portable.o: crc64nvme.cpp
$(BUILD_DIR)/benchmark_aws.o: override CPPFLAGS += -DBENCHMARK_AWS_CRT
$(BUILD_DIR)/benchmark_aws.o: benchmark.cpp

$(OBJECTS) $(BUILD_DIR)/crc64nvme_portable.o $(BUILD_DIR)/benchmark_aws.o: Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread -MMD -MP -c $(filter %.cpp,$^) -o $@

-include $(wildcard $(BUILD_DIR)/*.d $(BUILD_DIR)/tests/*.d)

benchmark: $(BENCH_BIN)
	$(BENCH_BIN) $(if $(BENCH_FILE),"$(BENCH_FILE)")

benchmark-aws: $(AWS_BENCH_BIN)
	$(AWS_BENCH_BIN) $(if $(BENCH_FILE),"$(BENCH_FILE)")

test: all $(TEST_BIN) $(PORTABLE_TEST_BIN)
	$(abspath $(MULTI_BIN)) --self-test
	$(abspath $(TEST_BIN))
	$(abspath $(PORTABLE_TEST_BIN))
	$(PYTHON) tests/test_cli.py $(MULTI_BIN)

clean:
	rm -rf $(BUILD_DIR)
