# Ranvier Core Makefile
# Build and test targets for the Ranvier LLM routing layer

# Use bash for PIPESTATUS support in benchmark targets
SHELL := /bin/bash

.PHONY: all build clean test test-unit test-integration test-integration-fast test-integration-full test-integration-ci integration-up integration-down integration-logs bench benchmark benchmark-up benchmark-down benchmark-real benchmark-real-local benchmark-single-gpu benchmark-comparison benchmark-real-up benchmark-real-down helm-lint helm-template helm-dry-run help fuzz-build fuzz-run-radix-tree fuzz-run-request-rewriter fuzz-run-kv-decoder fuzz-run-stream-parser fuzz-run-stream-parser-default-alloc fuzz-run-all fuzz-ci fuzz-clean sanitize-build sanitize-test sanitize-clean gie-epp-build gie-epp-test gie-epp-clean test-epp bench-epp bench-inline-vs-sidecar bench-hot-prefix

# Default target
all: build

# Build the project using CMake
build:
	@echo "Building Ranvier Core..."
	@mkdir -p build
	@cd build && cmake .. -DCMAKE_BUILD_TYPE=Release && cmake --build . -j$$(nproc)

# Build in debug mode
build-debug:
	@echo "Building Ranvier Core (Debug)..."
	@mkdir -p build
	@cd build && cmake .. -DCMAKE_BUILD_TYPE=Debug && cmake --build . -j$$(nproc)

# Clean build artifacts
clean:
	@echo "Cleaning build directory..."
	@rm -rf build

# -----------------------------------------------------------------------------
# Fuzz harnesses (libFuzzer; requires clang — see Dockerfile.fuzz)
# -----------------------------------------------------------------------------
# These targets assume `clang` and `clang++` are on PATH. The ranvier-fuzz
# image (Dockerfile.fuzz) provides them; the production builder does not.
#
# Typical workflow:
#   make fuzz-build                 # configure + build all harnesses
#   make fuzz-run-radix-tree        # run one harness for the default time
#   FUZZ_TIME=600 make fuzz-run-request-rewriter   # 10-minute run
FUZZ_TIME ?= 1800
FUZZ_MAX_LEN ?= 262144
FUZZ_BUILD_DIR := build-fuzz

# Pass our suppressions file in addition to the env defaults set by
# Dockerfile.fuzz. Setting UBSAN_OPTIONS replaces (does not merge with)
# any prior env value, so we re-list halt_on_error and print_stacktrace.
FUZZ_UBSAN_OPTIONS := halt_on_error=1:print_stacktrace=1:suppressions=$(CURDIR)/tests/fuzz/ubsan-suppressions.txt

fuzz-build:
	@command -v clang >/dev/null 2>&1 || { \
	    echo "error: clang not found on PATH."; \
	    echo "       Use the ranvier-fuzz image (Dockerfile.fuzz) or"; \
	    echo "       install clang locally (Fedora: dnf install clang compiler-rt llvm)."; \
	    exit 1; \
	}
	@# A stale cache from a previous configure (different source path —
	@# common when the same checkout is mounted into different containers,
	@# e.g. devcontainer at /workspaces vs ad-hoc bind mount at /src) makes
	@# cmake abort with "source ... does not match the source used to
	@# generate cache". Detect and wipe rather than failing.
	@if [ -f $(FUZZ_BUILD_DIR)/CMakeCache.txt ]; then \
	    cached_src=$$(grep -E '^CMAKE_HOME_DIRECTORY:' $(FUZZ_BUILD_DIR)/CMakeCache.txt | cut -d= -f2); \
	    if [ "$$cached_src" != "$$(pwd)" ]; then \
	        echo "Stale fuzz build cache (cached source $$cached_src != $$(pwd)); wiping $(FUZZ_BUILD_DIR)."; \
	        rm -rf $(FUZZ_BUILD_DIR); \
	    fi; \
	fi
	@echo "Configuring fuzz harnesses (clang + libFuzzer + ASan/UBSan)..."
	@cmake -B $(FUZZ_BUILD_DIR) \
	    -DRANVIER_BUILD_FUZZERS=ON \
	    -DCMAKE_C_COMPILER=$$(command -v clang) \
	    -DCMAKE_CXX_COMPILER=$$(command -v clang++) \
	    -DCMAKE_BUILD_TYPE=Debug
	@cmake --build $(FUZZ_BUILD_DIR) --target fuzz_harnesses -j$$(nproc)

fuzz-run-radix-tree: fuzz-build
	@mkdir -p tests/fuzz/corpus/radix_tree
	@UBSAN_OPTIONS="$(FUZZ_UBSAN_OPTIONS)" \
	    $(FUZZ_BUILD_DIR)/radix_tree_fuzz \
	    tests/fuzz/corpus/radix_tree \
	    -max_total_time=$(FUZZ_TIME) \
	    -max_len=$(FUZZ_MAX_LEN) \
	    -print_final_stats=1

fuzz-run-request-rewriter: fuzz-build
	@mkdir -p tests/fuzz/corpus/request_rewriter
	@UBSAN_OPTIONS="$(FUZZ_UBSAN_OPTIONS)" \
	    $(FUZZ_BUILD_DIR)/request_rewriter_fuzz \
	    tests/fuzz/corpus/request_rewriter \
	    -max_total_time=$(FUZZ_TIME) \
	    -max_len=$(FUZZ_MAX_LEN) \
	    -print_final_stats=1

fuzz-run-kv-decoder: fuzz-build
	@mkdir -p tests/fuzz/corpus/kv_event_decoder
	@UBSAN_OPTIONS="$(FUZZ_UBSAN_OPTIONS)" \
	    $(FUZZ_BUILD_DIR)/kv_event_decoder_fuzz \
	    tests/fuzz/corpus/kv_event_decoder \
	    -max_total_time=$(FUZZ_TIME) \
	    -max_len=$(FUZZ_MAX_LEN) \
	    -print_final_stats=1

fuzz-run-stream-parser: fuzz-build
	@if [ ! -x $(FUZZ_BUILD_DIR)/stream_parser_fuzz ]; then \
	    echo "stream_parser_fuzz not built — Seastar likely not found at configure time."; \
	    exit 1; \
	fi
	@# Detect the default-allocator base image (Dockerfile.base.default-alloc
	@# sets SEASTAR_DEFAULT_ALLOCATOR=1). Outside that image, libFuzzer's
	@# main runs against Seastar's per-shard allocator without a reactor,
	@# crashes in libFuzzer cleanup with `munmap_chunk: invalid pointer`,
	@# and produces no useful signal. Print the unblock recipe rather than
	@# letting the harness crash silently for users who haven't read
	@# tests/fuzz/README.md "Unblocking `stream_parser_fuzz`".
	@if [ -z "$$SEASTAR_DEFAULT_ALLOCATOR" ]; then \
	    echo "error: fuzz-run-stream-parser is blocked on the production base image."; \
	    echo ""; \
	    echo "       Seastar's per-shard allocator (Hard Rule #15) needs a running"; \
	    echo "       reactor; libFuzzer's main never boots seastar::smp::start, so"; \
	    echo "       allocations come from an uninitialised fast path and libFuzzer"; \
	    echo "       crashes in its own cleanup ('munmap_chunk: invalid pointer')."; \
	    echo "       The unblock image rebuilds Seastar with"; \
	    echo "       -DSeastar_USE_DEFAULT_ALLOCATOR=ON — see"; \
	    echo "       Dockerfile.base.default-alloc and tests/fuzz/README.md"; \
	    echo "       'Unblocking stream_parser_fuzz'."; \
	    echo ""; \
	    echo "       Recipe:"; \
	    echo "         docker build -f Dockerfile.base.default-alloc \\"; \
	    echo "                      -t ranvier-base-default-alloc:latest ."; \
	    echo "         docker build --build-arg BASE_IMAGE=ranvier-base-default-alloc:latest \\"; \
	    echo "                      -f Dockerfile.fuzz -t ranvier-fuzz-default-alloc:latest ."; \
	    echo "         docker run --rm -v \"\$$PWD:/src\" -w /src \\"; \
	    echo "                    ranvier-fuzz-default-alloc:latest \\"; \
	    echo "                    make fuzz-run-stream-parser-default-alloc"; \
	    exit 1; \
	fi
	@mkdir -p tests/fuzz/corpus/stream_parser
	@UBSAN_OPTIONS="$(FUZZ_UBSAN_OPTIONS)" \
	    $(FUZZ_BUILD_DIR)/stream_parser_fuzz \
	    tests/fuzz/corpus/stream_parser \
	    -max_total_time=$(FUZZ_TIME) \
	    -max_len=$(FUZZ_MAX_LEN) \
	    -print_final_stats=1

# Alias for fuzz-run-stream-parser. Kept as a separate target so the CI
# job and the README pointer can name the unblock path explicitly —
# callers reading the workflow / docs don't have to guess which image
# fuzz-run-stream-parser belongs in. The detection in
# fuzz-run-stream-parser itself is what actually enforces that the
# Seastar default-allocator base is in use (Dockerfile.base.default-alloc
# sets SEASTAR_DEFAULT_ALLOCATOR=1).
fuzz-run-stream-parser-default-alloc: fuzz-run-stream-parser

fuzz-run-all: fuzz-run-radix-tree fuzz-run-request-rewriter fuzz-run-kv-decoder fuzz-run-stream-parser

# Short fuzz pass for CI post-merge regression checks. Defaults to 60s
# per harness; override with FUZZ_CI_TIME for longer scheduled runs.
# Deliberately excludes fuzz-run-stream-parser — that harness is blocked
# by a Seastar / libFuzzer allocator interaction in the default fuzz image
# (see tests/fuzz/README.md "Caveats" and BACKLOG §18 "Unblock
# Seastar-dependent fuzzing"). The unblock image
# (Dockerfile.base.default-alloc layered under Dockerfile.fuzz) and the
# `fuzz-run-stream-parser-default-alloc` target exist for it; the
# dedicated CI job in .github/workflows/fuzz-tests.yml runs that path
# separately.
FUZZ_CI_TIME ?= 60

fuzz-ci:
	@$(MAKE) fuzz-run-radix-tree FUZZ_TIME=$(FUZZ_CI_TIME)
	@$(MAKE) fuzz-run-request-rewriter FUZZ_TIME=$(FUZZ_CI_TIME)
	@$(MAKE) fuzz-run-kv-decoder FUZZ_TIME=$(FUZZ_CI_TIME)

fuzz-clean:
	@rm -rf $(FUZZ_BUILD_DIR)

# -----------------------------------------------------------------------------
# Sanitizer build (ASan + UBSan; requires clang — see Dockerfile.sanitize)
# -----------------------------------------------------------------------------
# Builds the unit tests with -fsanitize=address,undefined and runs ctest.
# The ranvier-sanitize image (Dockerfile.sanitize) provides clang + the
# compiler-rt runtime; the production builder does not.
#
# Typical workflow (inside the ranvier-sanitize container):
#   make sanitize-build             # configure + build all *_test targets
#   make sanitize-test              # build + run ctest under ASan/UBSan
SANITIZE_BUILD_DIR := build-sanitize

# Reuse the fuzz UBSan suppressions: the only listed entry is RapidJSON's
# pointer-overflow on Stack::Reserve, which is library-level noise that
# also fires from unit tests that parse JSON. Setting UBSAN_OPTIONS
# replaces (does not merge with) the env defaults set by Dockerfile.sanitize,
# so the halt_on_error and print_stacktrace flags are re-listed here.
SANITIZE_UBSAN_OPTIONS := halt_on_error=1:print_stacktrace=1:suppressions=$(CURDIR)/tests/fuzz/ubsan-suppressions.txt

sanitize-build:
	@command -v clang >/dev/null 2>&1 || { \
	    echo "error: clang not found on PATH."; \
	    echo "       Use the ranvier-sanitize image (Dockerfile.sanitize) or"; \
	    echo "       install clang locally (Fedora: dnf install clang compiler-rt llvm)."; \
	    exit 1; \
	}
	@# Same stale-cache guard as the fuzz target — protects against the
	@# CMAKE_HOME_DIRECTORY mismatch that occurs when the same checkout is
	@# bind-mounted into different containers (e.g. /workspaces vs /src).
	@if [ -f $(SANITIZE_BUILD_DIR)/CMakeCache.txt ]; then \
	    cached_src=$$(grep -E '^CMAKE_HOME_DIRECTORY:' $(SANITIZE_BUILD_DIR)/CMakeCache.txt | cut -d= -f2); \
	    if [ "$$cached_src" != "$$(pwd)" ]; then \
	        echo "Stale sanitize build cache (cached source $$cached_src != $$(pwd)); wiping $(SANITIZE_BUILD_DIR)."; \
	        rm -rf $(SANITIZE_BUILD_DIR); \
	    fi; \
	fi
	@echo "Configuring unit tests (clang + ASan/UBSan)..."
	@cmake -B $(SANITIZE_BUILD_DIR) \
	    -DRANVIER_BUILD_SANITIZED=ON \
	    -DCMAKE_C_COMPILER=$$(command -v clang) \
	    -DCMAKE_CXX_COMPILER=$$(command -v clang++) \
	    -DCMAKE_BUILD_TYPE=Debug
	@cmake --build $(SANITIZE_BUILD_DIR) --target unit_tests -j$$(nproc)

sanitize-test: sanitize-build
	@echo "Running unit tests under ASan/UBSan..."
	# --timeout 60: any individual test that runs >60s under the
	# sanitiser is treated as a fail rather than left to hang the
	# whole suite. Sanitised tests carry ~2-5x overhead, so this is
	# generous for unit tests (which target sub-second runtimes
	# unsanitised) while still catching deadlocks under ASan/UBSan.
	@cd $(SANITIZE_BUILD_DIR) && \
	    UBSAN_OPTIONS="$(SANITIZE_UBSAN_OPTIONS)" \
	    ctest --output-on-failure --timeout 60

sanitize-clean:
	@rm -rf $(SANITIZE_BUILD_DIR)

# -----------------------------------------------------------------------------
# GIE Endpoint-Picker (EPP) build/test (requires gRPC + protobuf-compiler — see
# Dockerfile.gie-epp; the production builder does not install them). The EPP is
# OFF by default, so this is the developer / CI loop that exercises the gRPC
# ext_proc path (src/gie_epp_server.cpp + the build-time proto codegen).
# -----------------------------------------------------------------------------
# Typical workflow (inside the ranvier-base or ranvier-gie-epp container, which
# carry the gRPC toolchain and pre-built deps under /deps):
#   make gie-epp-build              # configure + build WITH_GIE_EPP=ON
#   make gie-epp-test               # build + run ctest (incl. the EPP path)
#
# NOTE: gie-epp-test builds ranvier_server (compiling + linking the gRPC TU) —
# a full build. For a quick check of just the EPP decision logic without gRPC,
# `make test-unit` already runs the pure gie_epp_test (always built).
GIE_EPP_BUILD_DIR := build-gie-epp
# WITH_KV_EVENTS for the EPP loop. Default OFF so the EPP target needs only the
# gRPC toolchain (not libzmq). Set GIE_EPP_KV_EVENTS=ON to build both features.
GIE_EPP_KV_EVENTS ?= OFF

gie-epp-build:
	@command -v protoc >/dev/null 2>&1 || { \
	    echo "error: protoc not found on PATH."; \
	    echo "       Use the ranvier-gie-epp image (Dockerfile.gie-epp) or install"; \
	    echo "       gRPC locally (Fedora: dnf install grpc-devel grpc-plugins protobuf-compiler)."; \
	    exit 1; \
	}
	@command -v grpc_cpp_plugin >/dev/null 2>&1 || { \
	    echo "error: grpc_cpp_plugin not found on PATH."; \
	    echo "       Install the full gRPC toolchain in one go (grpc-devel provides the"; \
	    echo "       libs + CMake config, grpc-plugins the code generator):"; \
	    echo "         Fedora: dnf install -y grpc-devel grpc-plugins protobuf-compiler"; \
	    exit 1; \
	}
	@# Stale-cache guard (same rationale as sanitize-build): wipe if the cached
	@# source dir differs from this checkout (bind-mount path mismatch).
	@if [ -f $(GIE_EPP_BUILD_DIR)/CMakeCache.txt ]; then \
	    cached_src=$$(grep -E '^CMAKE_HOME_DIRECTORY:' $(GIE_EPP_BUILD_DIR)/CMakeCache.txt | cut -d= -f2); \
	    if [ "$$cached_src" != "$$(pwd)" ]; then \
	        echo "Stale gie-epp build cache (cached source $$cached_src != $$(pwd)); wiping $(GIE_EPP_BUILD_DIR)."; \
	        rm -rf $(GIE_EPP_BUILD_DIR); \
	    fi; \
	fi
	@echo "Configuring WITH_GIE_EPP=ON..."
	@# Reuse pre-built deps from the base image's /deps when present (fast path
	@# in-container); fall back to FetchContent clones outside it.
	@# WITH_KV_EVENTS=OFF keeps this EPP-focused loop from requiring libzmq — KV
	@# events is an orthogonal optional feature with its own coverage, and the CI
	@# lane (Dockerfile.gie-epp) builds the full EPP+KV combination. Override with
	@# `make gie-epp-test GIE_EPP_KV_EVENTS=ON` if you have zeromq-devel and want both.
	@cmake -B $(GIE_EPP_BUILD_DIR) -DWITH_GIE_EPP=ON -DWITH_KV_EVENTS=$(GIE_EPP_KV_EVENTS) -DCMAKE_BUILD_TYPE=Release \
	    $(if $(wildcard /deps/tokenizers-cpp),-DFETCHCONTENT_SOURCE_DIR_TOKENIZERS_CPP=/deps/tokenizers-cpp,) \
	    $(if $(wildcard /deps/opentelemetry-cpp),-DFETCHCONTENT_SOURCE_DIR_OPENTELEMETRY-CPP=/deps/opentelemetry-cpp,) \
	    $(if $(wildcard /deps/rapidjson),-DFETCHCONTENT_SOURCE_DIR_RAPIDJSON=/deps/rapidjson,)
	@cmake --build $(GIE_EPP_BUILD_DIR) --target ranvier_server unit_tests -j$$(nproc)

gie-epp-test: gie-epp-build
	@echo "Running unit tests (WITH_GIE_EPP=ON)..."
	@cd $(GIE_EPP_BUILD_DIR) && ctest --output-on-failure

gie-epp-clean:
	@rm -rf $(GIE_EPP_BUILD_DIR)

# GIE EPP integration test: drives the running ext_proc gRPC server end-to-end
# (docker-compose.epp-test.yml builds a WITH_GIE_EPP=ON node + mock backend).
# Needs Docker + Python grpcio/grpcio-tools (installed on demand).
test-epp:
	@echo "Running GIE EPP integration test..."
	@if ! python3 -c "import grpc, grpc_tools" 2>/dev/null; then \
	    echo "Installing Python gRPC tooling (tests/integration/requirements.txt)..."; \
	    pip3 install --user -r tests/integration/requirements.txt || \
	    pip install --user -r tests/integration/requirements.txt; \
	fi
	@python3 -m pytest tests/integration/test_gie_epp.py -v -s

# GIE EPP overhead microbenchmark (per-request ext_proc routing-decision cost).
# Pass driver flags via BENCH_EPP_ARGS, e.g. BENCH_EPP_ARGS="--requests 5000".
bench-epp:
	@./scripts/bench-epp-overhead.sh $(BENCH_EPP_ARGS)

# Inline vs. sidecar (GIE EPP) routing-overhead A/B: 3 arms (inline / plain
# Envoy / Envoy+ext_proc) over one mock backend; reports the per-request
# latency deltas. Pass driver flags via BENCH_AB_ARGS.
bench-inline-vs-sidecar:
	@./scripts/bench-inline-vs-sidecar.sh $(BENCH_AB_ARGS)

# Hot-prefix telemetry hot-path microbenchmark (BACKLOG §21): StreamSummary::touch
# + hash_prefix ns/op. Reactor-free, no Docker. Release-built for real numbers.
bench-hot-prefix:
	@mkdir -p build
	@cd build && cmake .. -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build . --target hot_prefix_bench -j$$(nproc)
	@./build/hot_prefix_bench

# Run all tests
test: test-unit

# Run unit tests (requires build first)
test-unit: build
	@echo "Running unit tests..."
	@cd build && ctest --output-on-failure

# Run integration tests with Docker Compose.
# Default alias: run the full multi-node suite so existing CI scripts and
# historical invocations keep working unchanged.
test-integration: test-integration-full

# Run ALL integration suites on the full 3-node cluster (historical default).
# Starts a 3-node cluster with 2 mock backends, runs tests, and cleans up.
test-integration-full:
	@echo "======================================"
	@echo "Running Multi-Node Integration Tests"
	@echo "======================================"
	@echo ""
	@echo "Prerequisites:"
	@echo "  - Docker with Compose (plugin or standalone)"
	@echo "  - Python 3 with 'requests' library"
	@echo ""
	@if ! (command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1) && \
	    ! command -v docker-compose >/dev/null 2>&1; then \
		echo "Error: Neither 'docker compose' nor 'docker-compose' found"; \
		exit 1; \
	fi
	@if ! python3 -c "import requests" 2>/dev/null; then \
		echo "Installing Python 'requests' library..."; \
		pip3 install --user requests || pip install --user requests; \
	fi
	@if ! python3 -c "import pytest" 2>/dev/null; then \
		echo "Installing Python 'pytest' library..."; \
		pip3 install --user pytest || pip install --user pytest; \
	fi
	@echo "Starting integration tests..."
	@echo ""
	@echo "=== Test Suite 1/15: Cluster Behavior ==="
	@python3 tests/integration/test_cluster.py
	@echo ""
	@echo "=== Test Suite 2/15: Prefix Routing ==="
	@python3 tests/integration/test_prefix_routing.py
	@echo ""
	@echo "=== Test Suite 3/15: Graceful Shutdown ==="
	@python3 tests/integration/test_graceful_shutdown.py
	@echo ""
	@echo "=== Test Suite 4/15: Negative Paths ==="
	@python3 tests/integration/test_negative_paths.py
	@echo ""
	@echo "=== Test Suite 5/15: Load-Aware Routing ==="
	@python3 tests/integration/test_load_aware_routing.py
	@echo ""
	@echo "=== Test Suite 6/15: Intelligence Layer ==="
	@python3 -m pytest tests/integration/test_intelligence_layer.py -v -s
	@echo ""
	@echo "=== Test Suite 7/15: HTTP Pipeline ==="
	@python3 -m pytest tests/integration/test_http_pipeline.py -v -s
	@echo ""
	@echo "=== Test Suite 8/15: Streaming ==="
	@python3 -m pytest tests/integration/test_streaming.py -v -s
	@echo ""
	@echo "=== Test Suite 9/15: Metrics ==="
	@python3 -m pytest tests/integration/test_metrics.py -v -s
	@echo ""
	@echo "=== Test Suite 10/15: Persistence Recovery ==="
	@python3 tests/integration/test_persistence_recovery.py
	@echo ""
	@echo "=== Test Suite 11/15: Health & Circuit Breaker ==="
	@python3 tests/integration/test_health_circuit_breaker.py
	@echo ""
	@echo "=== Test Suite 12/15: Config Loading ==="
	@python3 tests/integration/test_config_loading.py
	@echo ""
	@echo "=== Test Suite 13/15: Attribution Cardinality ==="
	@python3 tests/integration/test_attribution_cardinality.py
	@echo ""
	@echo "=== Test Suite 14/15: Admin Keys Usage ==="
	@python3 tests/integration/test_admin_keys_usage.py
	@echo ""
	@echo "=== Test Suite 15/15: KV Alignment Probe ==="
	@python3 tests/integration/test_kv_alignment_probe.py

# Run only the single-node-capable integration suites (fast path).
# The speed win comes from skipping the slow multi-node suites
# (cluster, prefix_routing, load_aware_routing, negative_paths,
# graceful_shutdown, intelligence_layer). Each listed suite uses
# ClusterTestCase, which still spins up a docker-compose cluster
# per-file via conftest._bring_up_cluster — true single-node
# isolation (stopping ranvier2/ranvier3) is a follow-up once
# RANVIER_COMPOSE_PROFILE=<empty> is plumbed through every suite.
test-integration-fast:
	@echo "======================================"
	@echo "Running Single-Node Integration Tests"
	@echo "======================================"
	@echo ""
	@echo "Suites: test_http_pipeline, test_streaming, test_metrics, test_config_loading, test_attribution_cardinality, test_admin_keys_usage, test_kv_alignment_probe"
	@echo "(skipping multi-node suites: cluster, prefix_routing,"
	@echo " load_aware_routing, negative_paths, graceful_shutdown,"
	@echo " intelligence_layer)"
	@echo ""
	@if ! (command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1) && \
	    ! command -v docker-compose >/dev/null 2>&1; then \
		echo "Error: Neither 'docker compose' nor 'docker-compose' found"; \
		exit 1; \
	fi
	@if ! python3 -c "import requests" 2>/dev/null; then \
		echo "Installing Python 'requests' library..."; \
		pip3 install --user requests || pip install --user requests; \
	fi
	@if ! python3 -c "import pytest" 2>/dev/null; then \
		echo "Installing Python 'pytest' library..."; \
		pip3 install --user pytest || pip install --user pytest; \
	fi
	@echo ""
	@echo "=== Test Suite 1/7: HTTP Pipeline ==="
	@python3 -m pytest tests/integration/test_http_pipeline.py -v -s
	@echo ""
	@echo "=== Test Suite 2/7: Streaming ==="
	@python3 -m pytest tests/integration/test_streaming.py -v -s
	@echo ""
	@echo "=== Test Suite 3/7: Metrics ==="
	@python3 -m pytest tests/integration/test_metrics.py -v -s
	@echo ""
	@echo "=== Test Suite 4/7: Config Loading ==="
	@python3 -m pytest tests/integration/test_config_loading.py -v -s
	@echo ""
	@echo "=== Test Suite 5/7: Attribution Cardinality ==="
	@python3 -m pytest tests/integration/test_attribution_cardinality.py -v -s
	@echo ""
	@echo "=== Test Suite 6/7: Admin Keys Usage ==="
	@python3 -m pytest tests/integration/test_admin_keys_usage.py -v -s
	@echo ""
	@echo "=== Test Suite 7/7: KV Alignment Probe ==="
	@python3 -m pytest tests/integration/test_kv_alignment_probe.py -v -s

# Run integration tests via pytest (single command, JUnit XML output for CI)
# pytest discovers both unittest.TestCase and native pytest tests automatically
test-integration-ci:
	@echo "======================================"
	@echo "Running Integration Tests (pytest/CI)"
	@echo "======================================"
	@echo ""
	@echo "Prerequisites:"
	@echo "  - Docker with Compose (plugin or standalone)"
	@echo "  - Python 3 with 'requests' and 'pytest' libraries"
	@echo ""
	@if ! (command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1) && \
	    ! command -v docker-compose >/dev/null 2>&1; then \
		echo "Error: Neither 'docker compose' nor 'docker-compose' found"; \
		exit 1; \
	fi
	@if ! python3 -c "import requests" 2>/dev/null; then \
		echo "Installing Python 'requests' library..."; \
		pip3 install --user requests || pip install --user requests; \
	fi
	@if ! python3 -c "import pytest" 2>/dev/null; then \
		echo "Installing Python 'pytest' library..."; \
		pip3 install --user pytest || pip install --user pytest; \
	fi
	@echo "Running all integration tests via pytest..."
	@python3 -m pytest tests/integration/test_cluster.py \
		tests/integration/test_prefix_routing.py \
		tests/integration/test_graceful_shutdown.py \
		tests/integration/test_negative_paths.py \
		tests/integration/test_load_aware_routing.py \
		tests/integration/test_intelligence_layer.py \
		tests/integration/test_http_pipeline.py \
		tests/integration/test_streaming.py \
		tests/integration/test_metrics.py \
		tests/integration/test_persistence_recovery.py \
		tests/integration/test_health_circuit_breaker.py \
		tests/integration/test_config_loading.py \
		tests/integration/test_attribution_cardinality.py \
		tests/integration/test_admin_keys_usage.py \
		-v -s --tb=short --junitxml=integration-results.xml

# Helper to detect docker compose command
DOCKER_COMPOSE := $(shell if command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1; then echo "docker compose"; elif command -v docker-compose >/dev/null 2>&1; then echo "docker-compose"; fi)
COMPOSE_ARGS := -f docker-compose.test.yml -p ranvier-integration-test

# Start the integration test cluster (for manual testing/debugging).
# Uses --profile full to pull in ranvier2/ranvier3, which otherwise stay
# gated behind the 'full' profile (single-node is the default topology).
integration-up:
	@echo "Starting integration test cluster..."
	@$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile full up -d --build
	@echo ""
	@echo "Cluster started. Endpoints:"
	@echo "  Node 1: http://localhost:8081 (metrics: http://localhost:9181)"
	@echo "  Node 2: http://localhost:8082 (metrics: http://localhost:9182)"
	@echo "  Node 3: http://localhost:8083 (metrics: http://localhost:9183)"
	@echo "  Backend 1: http://localhost:11434"
	@echo "  Backend 2: http://localhost:11435"
	@echo ""
	@echo "Use 'make integration-logs' to view logs"
	@echo "Use 'make integration-down' to stop the cluster"

# Stop the integration test cluster
integration-down:
	@echo "Stopping integration test cluster..."
	@$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile full --profile fault-injection down -v --remove-orphans

# View logs from the integration test cluster
integration-logs:
	@$(DOCKER_COMPOSE) $(COMPOSE_ARGS) logs -f

# View logs from a specific service (usage: make integration-log-SERVICE SERVICE=ranvier1)
integration-log-%:
	@$(DOCKER_COMPOSE) $(COMPOSE_ARGS) logs -f $*

# Benchmark configuration
BENCHMARK_USERS ?= 10
BENCHMARK_SPAWN_RATE ?= 2
BENCHMARK_DURATION ?= 5m
BENCHMARK_REPORT_DIR ?= benchmark-reports
P99_LATENCY_THRESHOLD_MS ?= 100
BENCHMARK_BUILD ?= 1
BENCHMARK_TOKEN_FORWARDING ?= 0

# Benchmark run naming: combines optional label with timestamp
# Usage: make benchmark BENCHMARK_LABEL=token_on → token_on_20251227_012810_*
#        make benchmark                          → 20251227_012810_*
BENCHMARK_TIMESTAMP := $(shell date +%Y%m%d_%H%M%S)
BENCHMARK_LABEL ?=
BENCHMARK_RUN_NAME := $(if $(BENCHMARK_LABEL),$(BENCHMARK_LABEL)_$(BENCHMARK_TIMESTAMP),$(BENCHMARK_TIMESTAMP))

# Run load testing benchmark in headless mode
# Runs for 5 minutes by default, outputs CSV and HTML reports
# Fails if P99 TTFT latency exceeds threshold or if cluster sync errors occur
benchmark:
	@echo "======================================"
	@echo "Running Ranvier Load Test Benchmark"
	@echo "======================================"
	@echo ""
	@echo "Configuration:"
	@echo "  Users: $(BENCHMARK_USERS)"
	@echo "  Spawn rate: $(BENCHMARK_SPAWN_RATE)/s"
	@echo "  Duration: $(BENCHMARK_DURATION)"
	@echo "  P99 TTFT threshold: $(P99_LATENCY_THRESHOLD_MS)ms"
	@echo "  Token forwarding: $(BENCHMARK_TOKEN_FORWARDING)"
	@echo "  Reports: $(BENCHMARK_REPORT_DIR)/"
	@echo ""
	@if ! (command -v docker >/dev/null 2>&1 && docker compose version >/dev/null 2>&1) && \
	    ! command -v docker-compose >/dev/null 2>&1; then \
		echo "Error: Neither 'docker compose' nor 'docker-compose' found"; \
		exit 1; \
	fi
	@mkdir -p $(BENCHMARK_REPORT_DIR)
	@echo "Starting test cluster..."
	@if [ "$(BENCHMARK_BUILD)" = "1" ]; then \
		RANVIER_ENABLE_TOKEN_FORWARDING=$(BENCHMARK_TOKEN_FORWARDING) \
		$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile full --profile benchmark up -d --build; \
	else \
		echo "  (using cached images, set BENCHMARK_BUILD=1 to rebuild)"; \
		RANVIER_ENABLE_TOKEN_FORWARDING=$(BENCHMARK_TOKEN_FORWARDING) \
		$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile full --profile benchmark up -d; \
	fi
	@echo "Waiting for cluster to become healthy..."
	@sleep 15
	@echo ""
	@echo "Starting Locust load test..."
	@echo "Run name: $(BENCHMARK_RUN_NAME)"
	@P99_LATENCY_THRESHOLD_MS=$(P99_LATENCY_THRESHOLD_MS) \
	$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile full --profile benchmark run --rm \
		-e P99_LATENCY_THRESHOLD_MS=$(P99_LATENCY_THRESHOLD_MS) \
		-e BENCHMARK_RUN_NAME=$(BENCHMARK_RUN_NAME) \
		locust \
		-f /mnt/locust/locustfile.py \
		--host=http://172.28.2.1:8080 \
		--users $(BENCHMARK_USERS) \
		--spawn-rate $(BENCHMARK_SPAWN_RATE) \
		--run-time $(BENCHMARK_DURATION) \
		--headless \
		--only-summary \
		--exit-code-on-error 1 \
		2>&1 | tee $(BENCHMARK_REPORT_DIR)/$(BENCHMARK_RUN_NAME)_output.log \
	; LOCUST_EXIT=$${PIPESTATUS[0]}; \
	echo ""; \
	echo "Parsing results..."; \
	python3 tests/integration/results_parser.py parse \
		$(BENCHMARK_REPORT_DIR)/$(BENCHMARK_RUN_NAME)_output.log \
		-o $(BENCHMARK_REPORT_DIR)/$(BENCHMARK_RUN_NAME)_stats.csv \
		2>/dev/null || echo "  (parser not available, raw log saved)"; \
	echo "Stopping test cluster..."; \
	$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile full --profile benchmark down -v --remove-orphans; \
	echo ""; \
	if [ $$LOCUST_EXIT -ne 0 ]; then \
		echo "======================================"; \
		echo "BENCHMARK FAILED (exit code: $$LOCUST_EXIT)"; \
		echo "======================================"; \
		echo "Results saved to: $(BENCHMARK_REPORT_DIR)/$(BENCHMARK_RUN_NAME)_*"; \
		exit $$LOCUST_EXIT; \
	else \
		echo "======================================"; \
		echo "BENCHMARK PASSED"; \
		echo "======================================"; \
		echo "Results saved to: $(BENCHMARK_REPORT_DIR)/$(BENCHMARK_RUN_NAME)_*"; \
		echo ""; \
		echo "Compare with previous runs:"; \
		echo "  python3 tests/integration/results_parser.py compare $(BENCHMARK_REPORT_DIR)/<baseline>.log $(BENCHMARK_REPORT_DIR)/$(BENCHMARK_RUN_NAME)_output.log"; \
	fi

# Start benchmark cluster for interactive testing via web UI
# After starting, open http://localhost:8089 to access Locust web UI
benchmark-up:
	@echo "Starting benchmark cluster with Locust web UI..."
	@if [ "$(BENCHMARK_BUILD)" = "1" ]; then \
		$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile benchmark up -d --build; \
	else \
		echo "  (using cached images, set BENCHMARK_BUILD=1 to rebuild)"; \
		$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile benchmark up -d; \
	fi
	@echo ""
	@echo "Cluster started. Endpoints:"
	@echo "  Locust Web UI: http://localhost:8089"
	@echo "  Node 1: http://localhost:8081 (metrics: http://localhost:9181)"
	@echo "  Node 2: http://localhost:8082 (metrics: http://localhost:9182)"
	@echo "  Node 3: http://localhost:8083 (metrics: http://localhost:9183)"
	@echo ""
	@echo "Use 'make benchmark-down' to stop the cluster"

# Stop benchmark cluster
benchmark-down:
	@echo "Stopping benchmark cluster..."
	@$(DOCKER_COMPOSE) $(COMPOSE_ARGS) --profile benchmark down -v --remove-orphans
	@echo "Cleanup complete"

# ============================================================================
# Simplified Lambda Labs Benchmark (One Command)
# ============================================================================
# Use this for quick benchmarking on Lambda Labs GPU instances.
# Auto-detects GPUs, starts vLLM, runs benchmark, cleans up.
#
# Usage:
#   make bench                              # Simple defaults
#   make bench MODEL=meta-llama/Llama-3.1-8B-Instruct
#   make bench GPUS=4 DURATION=10m
#   make bench COMPARE=1                    # A/B comparison

.PHONY: bench

bench:
	@./scripts/bench.sh \
		$(if $(MODEL),--model $(MODEL)) \
		$(if $(GPUS),--gpus $(GPUS)) \
		$(if $(DURATION),--duration $(DURATION)) \
		$(if $(USERS),--users $(USERS)) \
		$(if $(filter 1 true yes,$(COMPARE)),--compare) \
		$(if $(filter 1 true yes,$(SKIP_SETUP)),--skip-setup) \
		$(if $(filter 1 true yes,$(SKIP_VLLM)),--skip-vllm) \
		$(if $(VLLM_HOST),--vllm-host $(VLLM_HOST))

# ============================================================================
# Real vLLM Backend Benchmarking
# ============================================================================
# These targets run benchmarks against real vLLM backends instead of mock backends.
# This validates the actual value proposition of prefix-aware routing.

COMPOSE_REAL_ARGS := -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real
BENCHMARK_REAL_DURATION ?= 5m
BENCHMARK_REAL_USERS ?= 10
BENCHMARK_REAL_SPAWN_RATE ?= 2
BENCHMARK_REAL_REPORT_DIR ?= benchmark-reports

# Run benchmark against real vLLM backends (external endpoints)
# Requires VLLM_ENDPOINT_1 and VLLM_ENDPOINT_2 environment variables
benchmark-real:
	@echo "======================================"
	@echo "Running Real vLLM Backend Benchmark"
	@echo "======================================"
	@echo ""
	@if [ -z "$$VLLM_ENDPOINT_1" ] || [ -z "$$VLLM_ENDPOINT_2" ]; then \
		echo "Error: VLLM_ENDPOINT_1 and VLLM_ENDPOINT_2 must be set"; \
		echo ""; \
		echo "Example:"; \
		echo "  VLLM_ENDPOINT_1=http://gpu-server1:8000 \\"; \
		echo "  VLLM_ENDPOINT_2=http://gpu-server2:8000 \\"; \
		echo "  make benchmark-real"; \
		echo ""; \
		echo "Or use 'make benchmark-real-local' for local vLLM (requires GPU)"; \
		exit 1; \
	fi
	@echo "Configuration:"
	@echo "  vLLM Endpoint 1: $$VLLM_ENDPOINT_1"
	@echo "  vLLM Endpoint 2: $$VLLM_ENDPOINT_2"
	@echo "  Users: $(BENCHMARK_REAL_USERS)"
	@echo "  Spawn rate: $(BENCHMARK_REAL_SPAWN_RATE)/s"
	@echo "  Duration: $(BENCHMARK_REAL_DURATION)"
	@echo "  Routing mode: $${RANVIER_ROUTING_MODE:-prefix}"
	@echo ""
	@mkdir -p $(BENCHMARK_REAL_REPORT_DIR)
	@echo "Starting Ranvier cluster..."
	@$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile benchmark up -d --build
	@echo "Waiting for cluster to become healthy..."
	@sleep 15
	@echo ""
	@echo "Starting load test..."
	@BENCHMARK_RUN_NAME=$$(date +%Y%m%d_%H%M%S)_real; \
	$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile benchmark run --rm \
		-e BENCHMARK_MODE=$${RANVIER_ROUTING_MODE:-prefix} \
		locust \
		-f /mnt/locust/locustfile_real.py \
		--host=http://172.29.2.1:8080 \
		--users $(BENCHMARK_REAL_USERS) \
		--spawn-rate $(BENCHMARK_REAL_SPAWN_RATE) \
		--run-time $(BENCHMARK_REAL_DURATION) \
		--headless \
		--only-summary \
		--exit-code-on-error 1 \
		2>&1 | tee $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_output.log \
	; LOCUST_EXIT=$${PIPESTATUS[0]}; \
	echo ""; \
	echo "Parsing results..."; \
	python3 tests/integration/results_parser.py parse \
		$(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_output.log \
		-o $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_stats.csv \
		2>/dev/null || echo "  (parser output above)"; \
	echo "Stopping cluster..."; \
	$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile benchmark down -v --remove-orphans; \
	echo ""; \
	if [ $$LOCUST_EXIT -ne 0 ]; then \
		echo "======================================"; \
		echo "BENCHMARK FAILED (exit code: $$LOCUST_EXIT)"; \
		echo "======================================"; \
	else \
		echo "======================================"; \
		echo "BENCHMARK PASSED"; \
		echo "======================================"; \
	fi; \
	echo "Results saved to: $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_*"; \
	exit $$LOCUST_EXIT

# Run benchmark with local vLLM containers (requires NVIDIA GPU)
benchmark-real-local:
	@echo "======================================"
	@echo "Running Local vLLM Backend Benchmark"
	@echo "======================================"
	@echo ""
	@# Pre-flight checks for required environment
	@if ! command -v nvidia-smi >/dev/null 2>&1; then \
		echo "Error: nvidia-smi not found. GPU required for local vLLM."; \
		exit 1; \
	fi
	@if [ -z "$${HF_TOKEN:-}" ]; then \
		echo "======================================"; \
		echo "Error: HF_TOKEN environment variable not set"; \
		echo "======================================"; \
		echo ""; \
		echo "The Llama model requires authentication with Hugging Face."; \
		echo ""; \
		echo "To fix:"; \
		echo "  1. Get a token from https://huggingface.co/settings/tokens"; \
		echo "  2. Accept the license at https://huggingface.co/meta-llama/Llama-3.2-1B-Instruct"; \
		echo "  3. Run: export HF_TOKEN=your_token_here"; \
		echo "  4. Re-run this benchmark"; \
		echo ""; \
		exit 1; \
	fi
	@echo "GPU detected. Starting local vLLM backends..."
	@echo "Model: $${VLLM_MODEL:-meta-llama/Llama-3.2-1B-Instruct}"
	@echo ""
	@mkdir -p $(BENCHMARK_REAL_REPORT_DIR)
	@echo "Starting vLLM backends and Ranvier cluster..."
	@$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile local-vllm --profile benchmark up -d --build
	@echo "Waiting for vLLM backends to load model (this may take a few minutes)..."
	@sleep 120
	@echo ""
	@echo "Starting load test..."
	@BENCHMARK_RUN_NAME=$$(date +%Y%m%d_%H%M%S)_local; \
	$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile local-vllm --profile benchmark run --rm \
		-e BENCHMARK_MODE=$${RANVIER_ROUTING_MODE:-prefix} \
		locust \
		-f /mnt/locust/locustfile_real.py \
		--host=http://172.29.2.1:8080 \
		--users $(BENCHMARK_REAL_USERS) \
		--spawn-rate $(BENCHMARK_REAL_SPAWN_RATE) \
		--run-time $(BENCHMARK_REAL_DURATION) \
		--headless \
		--only-summary \
		--exit-code-on-error 1 \
		2>&1 | tee $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_output.log \
	; LOCUST_EXIT=$${PIPESTATUS[0]}; \
	echo ""; \
	echo "Parsing results..."; \
	python3 tests/integration/results_parser.py parse \
		$(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_output.log \
		-o $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_stats.csv \
		2>/dev/null || echo "  (parser output above)"; \
	echo "Stopping cluster..."; \
	$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile local-vllm --profile benchmark down -v --remove-orphans; \
	echo ""; \
	if [ $$LOCUST_EXIT -ne 0 ]; then \
		echo "======================================"; \
		echo "BENCHMARK FAILED (exit code: $$LOCUST_EXIT)"; \
		echo "======================================"; \
	else \
		echo "======================================"; \
		echo "BENCHMARK PASSED"; \
		echo "======================================"; \
	fi; \
	echo "Results saved to: $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_*"; \
	exit $$LOCUST_EXIT

# Run benchmark with single GPU (sanity check mode)
# Useful when you only have 1 GPU available for testing
benchmark-single-gpu:
	@echo "======================================"
	@echo "Running Single-GPU Benchmark Test"
	@echo "======================================"
	@echo ""
	@# Pre-flight checks for required environment
	@if ! command -v nvidia-smi >/dev/null 2>&1; then \
		echo "Error: nvidia-smi not found. GPU required."; \
		exit 1; \
	fi
	@if [ -z "$${HF_TOKEN:-}" ]; then \
		echo "======================================"; \
		echo "Error: HF_TOKEN environment variable not set"; \
		echo "======================================"; \
		echo ""; \
		echo "The Llama model requires authentication with Hugging Face."; \
		echo ""; \
		echo "To fix:"; \
		echo "  1. Get a token from https://huggingface.co/settings/tokens"; \
		echo "  2. Accept the license at https://huggingface.co/meta-llama/Llama-3.2-1B-Instruct"; \
		echo "  3. Run: export HF_TOKEN=your_token_here"; \
		echo "  4. Re-run this benchmark"; \
		echo ""; \
		exit 1; \
	fi
	@echo "GPU detected:"
	@nvidia-smi --query-gpu=name,memory.total --format=csv,noheader 2>/dev/null || true
	@echo ""
	@echo "This is a sanity check test with a single vLLM backend."
	@echo "For A/B comparison of routing strategies, use 2+ GPUs."
	@echo "Model: $${VLLM_MODEL:-meta-llama/Llama-3.2-1B-Instruct}"
	@echo ""
	@mkdir -p $(BENCHMARK_REAL_REPORT_DIR)
	@echo "Starting vLLM backend and Ranvier cluster..."
	@$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile single-gpu up -d --build
	@echo "Waiting for vLLM backend to load model (this may take 2-3 minutes)..."
	@sleep 120
	@echo ""
	@echo "Starting load test..."
	@BENCHMARK_RUN_NAME=$$(date +%Y%m%d_%H%M%S)_single_gpu; \
	$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile single-gpu run --rm \
		-e BENCHMARK_MODE=$${RANVIER_ROUTING_MODE:-prefix} \
		locust-single-gpu \
		-f /mnt/locust/locustfile_real.py \
		--host=http://172.29.2.1:8080 \
		--users $(BENCHMARK_REAL_USERS) \
		--spawn-rate $(BENCHMARK_REAL_SPAWN_RATE) \
		--run-time $(BENCHMARK_REAL_DURATION) \
		--headless \
		--only-summary \
		--exit-code-on-error 1 \
		--stop-timeout 10 \
		2>&1 | tee $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_output.log \
	; LOCUST_EXIT=$${PIPESTATUS[0]}; \
	echo ""; \
	echo "Parsing results..."; \
	python3 tests/integration/results_parser.py parse \
		$(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_output.log \
		-o $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_stats.csv \
		2>/dev/null || echo "  (parser output above)"; \
	echo "Stopping cluster..."; \
	$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile single-gpu down -v --remove-orphans; \
	echo ""; \
	if [ $$LOCUST_EXIT -ne 0 ]; then \
		echo "======================================"; \
		echo "BENCHMARK FAILED (exit code: $$LOCUST_EXIT)"; \
		echo "======================================"; \
	else \
		echo "======================================"; \
		echo "BENCHMARK PASSED"; \
		echo "======================================"; \
	fi; \
	echo "Results saved to: $(BENCHMARK_REAL_REPORT_DIR)/$${BENCHMARK_RUN_NAME}_*"; \
	exit $$LOCUST_EXIT

# Run A/B comparison: prefix-aware vs random routing (the server's "round_robin" mode)
benchmark-comparison:
	@echo "======================================"
	@echo "Running Routing Strategy Comparison"
	@echo "======================================"
	@echo ""
	@echo "This will run two benchmarks:"
	@echo "  1. Random routing (baseline; the server calls it round_robin)"
	@echo "  2. Prefix-aware routing (optimized)"
	@echo ""
	@python3 tests/integration/run_benchmark_comparison.py \
		--duration $(BENCHMARK_REAL_DURATION) \
		--users $(BENCHMARK_REAL_USERS) \
		--spawn-rate $(BENCHMARK_REAL_SPAWN_RATE) \
		$(if $(LOCAL_VLLM),--local-vllm,)

# Start real benchmark cluster for interactive testing
benchmark-real-up:
	@echo "Starting real vLLM benchmark cluster..."
	@if [ -z "$$VLLM_ENDPOINT_1" ] || [ -z "$$VLLM_ENDPOINT_2" ]; then \
		echo "Warning: VLLM_ENDPOINT_* not set, using defaults"; \
	fi
	@$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile benchmark up -d --build
	@echo ""
	@echo "Cluster started. Endpoints:"
	@echo "  Locust Web UI: http://localhost:8089"
	@echo "  Node 1: http://localhost:8081 (metrics: http://localhost:9181)"
	@echo "  Node 2: http://localhost:8082 (metrics: http://localhost:9182)"
	@echo "  Node 3: http://localhost:8083 (metrics: http://localhost:9183)"
	@echo ""
	@echo "Use 'make benchmark-real-down' to stop"

# Stop real benchmark cluster
benchmark-real-down:
	@echo "Stopping real benchmark cluster..."
	@$(DOCKER_COMPOSE) $(COMPOSE_REAL_ARGS) --profile local-vllm --profile benchmark --profile single-gpu down -v --remove-orphans
	@echo "Cleanup complete"

# Build Docker production image (uses docker-compose to work in devcontainers)
docker-build:
	@echo "Building production Docker image..."
	@$(DOCKER_COMPOSE) $(COMPOSE_ARGS) build ranvier1
	@echo "Image built and tagged. Subsequent test runs will use cached image."

# Format C++ code (requires clang-format)
format:
	@echo "Formatting C++ code..."
	@find src tests -name "*.cpp" -o -name "*.hpp" | xargs clang-format -i

# Run clang-tidy static analysis (requires clang-tidy and compile_commands.json).
# clang-tidy parses with clang while compile_commands.json comes from the GCC
# build, so:
#   - Seastar's cacheline.hh uses std::hardware_destructive_interference_size,
#     which libstdc++ only defines when __GCC_DESTRUCTIVE_SIZE is set. GCC
#     predefines it and clang does not, so every Seastar TU fails to parse
#     without the defines below (the same values the clang fuzz build passes,
#     see stream_parser_fuzz in CMakeLists.txt).
#   - GCC-only flags (-Wno-maybe-uninitialized, -fmax-errors) are unknown to
#     clang; silence those diagnostics rather than report them per TU.
# LINT_FILES narrows the run (default: every src/*.cpp), e.g.
#   make lint LINT_FILES="src/router_service.cpp src/config_loader.cpp"
# clang-tidy is not in the production base image; ranvier-sanitize
# (Dockerfile.sanitize) carries it:
#   docker run --rm -v "$$PWD:/src" -w /src ranvier-sanitize:latest make lint
LINT_BUILD_DIR ?= build
LINT_FILES ?= $(shell find src -name "*.cpp")
LINT_EXTRA_ARGS := \
	--extra-arg=-D__GCC_DESTRUCTIVE_SIZE=64 \
	--extra-arg=-D__GCC_CONSTRUCTIVE_SIZE=64 \
	--extra-arg=-Wno-unknown-warning-option \
	--extra-arg=-Wno-unused-command-line-argument
lint:
	@command -v clang-tidy >/dev/null 2>&1 || { \
	    echo "Error: clang-tidy not found on PATH."; \
	    echo "       Use the ranvier-sanitize image (Dockerfile.sanitize):"; \
	    echo "         docker run --rm -v \"\$$PWD:/src\" -w /src ranvier-sanitize:latest make lint"; \
	    exit 1; \
	}
	@if [ ! -f $(LINT_BUILD_DIR)/compile_commands.json ]; then \
		echo "Error: $(LINT_BUILD_DIR)/compile_commands.json not found."; \
		echo "       Configure first: cmake -B $(LINT_BUILD_DIR) -DWITH_KV_EVENTS=ON"; \
		exit 1; \
	fi
	@echo "Running clang-tidy..."
	@clang-tidy -p $(LINT_BUILD_DIR) $(LINT_EXTRA_ARGS) $(LINT_FILES)

# ============================================================================
# Helm Chart Targets
# ============================================================================
# These targets help with developing and testing the Kubernetes Helm chart.
# Requires: helm 3.8+ installed locally

HELM_CHART_DIR := deploy/helm/ranvier
HELM_RELEASE_NAME ?= ranvier
HELM_NAMESPACE ?= ranvier

# Lint the Helm chart for errors and best practices
helm-lint:
	@echo "======================================"
	@echo "Linting Ranvier Helm Chart"
	@echo "======================================"
	@if ! command -v helm >/dev/null 2>&1; then \
		echo "Error: helm not found. Install from https://helm.sh/docs/intro/install/"; \
		exit 1; \
	fi
	helm lint $(HELM_CHART_DIR)

# Render Helm templates locally (no cluster required)
helm-template:
	@echo "======================================"
	@echo "Rendering Ranvier Helm Templates"
	@echo "======================================"
	@if ! command -v helm >/dev/null 2>&1; then \
		echo "Error: helm not found. Install from https://helm.sh/docs/intro/install/"; \
		exit 1; \
	fi
	helm template $(HELM_RELEASE_NAME) $(HELM_CHART_DIR) \
		--namespace $(HELM_NAMESPACE) \
		--debug

# Dry-run installation against a cluster (requires cluster access)
helm-dry-run:
	@echo "======================================"
	@echo "Dry-Run Ranvier Helm Installation"
	@echo "======================================"
	@if ! command -v helm >/dev/null 2>&1; then \
		echo "Error: helm not found. Install from https://helm.sh/docs/intro/install/"; \
		exit 1; \
	fi
	@if ! kubectl cluster-info >/dev/null 2>&1; then \
		echo "Error: Cannot connect to Kubernetes cluster."; \
		echo "Configure kubectl or use 'make helm-template' for offline validation."; \
		exit 1; \
	fi
	helm install $(HELM_RELEASE_NAME) $(HELM_CHART_DIR) \
		--namespace $(HELM_NAMESPACE) \
		--create-namespace \
		--dry-run

# =============================================================================
# Validation Suite
# =============================================================================

# Run all validation tests (requires built binary)
test-validation: build
	@echo "Running validation suite unit tests..."
	@python3 tests/unit/test_validation_gossip.py -v
	@bash tests/unit/test_validation_common.sh

# Run production readiness validation (full suite)
# Requires: wrk, stress-ng (optional), perf (optional)
validate: build
	@echo "Running Production Readiness Validation Suite..."
	@./validation/validate_v1.sh

# Run quick validation (shorter durations)
validate-quick: build
	@echo "Running Quick Validation..."
	@./validation/validate_v1.sh --quick

# Run validation in CI mode (strict thresholds)
validate-ci: build
	@echo "Running CI Validation..."
	@./validation/validate_v1.sh --ci --output validation/reports/ci_results.json

# Show help
help:
	@echo "Ranvier Core Build System"
	@echo ""
	@echo "Build targets:"
	@echo "  make build          - Build the project (Release mode)"
	@echo "  make build-debug    - Build the project (Debug mode)"
	@echo "  make clean          - Clean build artifacts"
	@echo "  make docker-build   - Build production Docker image"
	@echo ""
	@echo "Test targets:"
	@echo "  make test                    - Run all tests (currently: unit tests)"
	@echo "  make test-unit               - Run unit tests"
	@echo "  make test-integration        - Run all integration tests (alias for test-integration-full)"
	@echo "  make test-integration-fast   - Run single-node integration tests (fast)"
	@echo "  make test-integration-full   - Run all integration tests (multi-node)"
	@echo "  make test-integration-ci     - Run integration tests via pytest (JUnit XML output)"
	@echo "  make test-validation         - Run validation suite unit tests"
	@echo ""
	@echo "Fuzz harnesses (require clang; see Dockerfile.fuzz):"
	@echo "  make fuzz-build                    - Configure + build all libFuzzer harnesses"
	@echo "  make fuzz-run-radix-tree           - Fuzz RadixTree::insert/lookup"
	@echo "  make fuzz-run-request-rewriter     - Fuzz RequestRewriter::extract_*"
	@echo "  make fuzz-run-stream-parser              - Fuzz StreamParser::push (needs the default-alloc base)"
	@echo "  make fuzz-run-stream-parser-default-alloc - Alias; same harness, names the unblock path explicitly"
	@echo "                                              (build Dockerfile.base.default-alloc + Dockerfile.fuzz on top;"
	@echo "                                              Seastar is rebuilt with -DSeastar_USE_DEFAULT_ALLOCATOR=ON to"
	@echo "                                              unblock libFuzzer — see tests/fuzz/README.md)"
	@echo "  make fuzz-run-all                  - Run all three harnesses sequentially"
	@echo "  make fuzz-ci                       - Short post-merge run (60s × 2 harnesses, no stream-parser)"
	@echo "  make fuzz-clean                    - Remove the fuzz build directory"
	@echo "  FUZZ_TIME=600 make fuzz-run-radix-tree  (override default 1800s run)"
	@echo ""
	@echo "GIE Endpoint-Picker (EPP gRPC server; OFF by default — see Dockerfile.gie-epp):"
	@echo "  make gie-epp-build  - Configure + build WITH_GIE_EPP=ON (needs gRPC + protoc)"
	@echo "  make gie-epp-test   - Build + run ctest with the EPP gRPC path compiled"
	@echo "  make gie-epp-clean  - Remove the gie-epp build directory"
	@echo "  make test-epp       - Integration test: drive the running EPP via gRPC (Docker)"
	@echo "  make bench-epp      - EPP overhead microbenchmark (BENCH_EPP_ARGS=...)"
	@echo "  make bench-inline-vs-sidecar - Inline vs Envoy+EPP A/B (BENCH_AB_ARGS=...)"
	@echo ""
	@echo "Production Readiness Validation:"
	@echo "  make validate       - Run full validation suite (all 4 tests)"
	@echo "  make validate-quick - Run quick validation (shorter durations)"
	@echo "  make validate-ci    - Run CI validation (strict thresholds)"
	@echo ""
	@echo "Mock Backend Benchmark (fast, validates router overhead):"
	@echo "  make benchmark      - Run Locust load test with mock backends"
	@echo "  make benchmark-up   - Start cluster with Locust web UI (port 8089)"
	@echo "  make benchmark-down - Stop benchmark cluster"
	@echo ""
	@echo "Lambda Labs Benchmark (RECOMMENDED - one command, auto-detects GPUs):"
	@echo "  make bench          - Auto-detect GPUs, start vLLM, run benchmark"
	@echo "  make bench MODEL=meta-llama/Llama-3.1-8B-Instruct"
	@echo "  make bench GPUS=4 DURATION=10m USERS=20"
	@echo "  make bench COMPARE=1              - A/B: prefix vs least-loaded"
	@echo "  ./scripts/bench.sh --help         - Full options"
	@echo ""
	@echo "Real vLLM Backend Benchmark (validates prefix-aware routing value):"
	@echo "  make benchmark-real       - Run with external vLLM endpoints"
	@echo "                              Requires: VLLM_ENDPOINT_1, VLLM_ENDPOINT_2"
	@echo "  make benchmark-real-local - Run with local vLLM (requires 2 GPUs)"
	@echo "  make benchmark-single-gpu - Sanity check with 1 GPU (no A/B test)"
	@echo "  make benchmark-comparison - A/B test: prefix vs random routing"
	@echo "  make benchmark-real-up    - Start cluster for interactive testing"
	@echo "  make benchmark-real-down  - Stop real benchmark cluster"
	@echo ""
	@echo "  Example:"
	@echo "    VLLM_ENDPOINT_1=http://gpu1:8000 VLLM_ENDPOINT_2=http://gpu2:8000 \\"
	@echo "    make benchmark-real"
	@echo ""
	@echo "  Benchmark variables (override with make benchmark VAR=value):"
	@echo "    BENCHMARK_USERS=10       - Number of concurrent users"
	@echo "    BENCHMARK_SPAWN_RATE=2   - Users spawned per second"
	@echo "    BENCHMARK_DURATION=5m    - Test duration"
	@echo "    BENCHMARK_REPORT_DIR=benchmark-reports - Report output dir"
	@echo "    P99_LATENCY_THRESHOLD_MS=100 - P99 TTFT threshold (mock: 100ms, real: 5000ms)"
	@echo "    BENCHMARK_LABEL=<name>   - Label prefix for output files"
	@echo "    BENCHMARK_BUILD=1        - Set to 0 to skip rebuilding images"
	@echo "    RANVIER_ROUTING_MODE=prefix - Routing mode: prefix, hash, or random"
	@echo "    PROMPT_DISTRIBUTION=mixed   - Prompt length: short, medium, long, mixed"
	@echo "    SHARED_PREFIX_RATIO=0.7     - Ratio of requests with shared prefix"
	@echo ""
	@echo "  Compare benchmark results:"
	@echo "    python3 tests/integration/results_parser.py compare <baseline/benchmark.log> <new/benchmark.log>"
	@echo ""
	@echo "Integration test helpers:"
	@echo "  make integration-up   - Start test cluster for debugging"
	@echo "  make integration-down - Stop test cluster"
	@echo "  make integration-logs - View cluster logs"
	@echo ""
	@echo "Code quality:"
	@echo "  make format         - Format C++ code with clang-format"
	@echo "  make lint           - Run clang-tidy static analysis (LINT_FILES=... to narrow; needs clang-tidy, e.g. ranvier-sanitize image)"
	@echo ""
	@echo "Helm chart (Kubernetes deployment):"
	@echo "  make helm-lint      - Lint the Helm chart"
	@echo "  make helm-template  - Render templates locally (no cluster needed)"
	@echo "  make helm-dry-run   - Dry-run install against a cluster"
	@echo ""
	@echo "  Helm variables:"
	@echo "    HELM_RELEASE_NAME=ranvier  - Helm release name"
	@echo "    HELM_NAMESPACE=ranvier     - Kubernetes namespace"
