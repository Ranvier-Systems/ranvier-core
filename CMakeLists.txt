cmake_minimum_required(VERSION 3.24)
project(ranvier VERSION 2.6.1)

# Seastar needs C++23, and supports GCC 15 / Clang 21 or later.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# FetchContent for external dependencies (fallback when system packages unavailable)
include(FetchContent)

# CMake 4 refuses projects that ask for a CMake older than 3.5. Two of the pinned
# dependencies below still do (yaml-cpp 0.8.0 and opentelemetry-cpp 1.14.2), and
# this lets them configure. It changes nothing for our own targets.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

# Google Test Configuration
# Try system package first, fall back to FetchContent
find_package(GTest QUIET)
if(GTest_FOUND)
    message(STATUS "Found system GTest: ${GTest_VERSION}")
else()
    message(STATUS "System GTest not found - fetching from source")
    FetchContent_Declare(
      googletest
      GIT_REPOSITORY https://github.com/google/googletest
      GIT_TAG        v1.14.0
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
endif()

# yaml-cpp Configuration
# Try system package first, fall back to FetchContent
find_package(yaml-cpp QUIET)
if(yaml-cpp_FOUND)
    message(STATUS "Found system yaml-cpp")
else()
    message(STATUS "System yaml-cpp not found - fetching from source")
    FetchContent_Declare(
      yaml-cpp
      GIT_REPOSITORY https://github.com/jbeder/yaml-cpp
      GIT_TAG        0.8.0
    )
    set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(yaml-cpp)
endif()

# Abseil Configuration
# Try system package first, fall back to FetchContent
find_package(absl QUIET)
if(absl_FOUND)
    message(STATUS "Found system Abseil")
else()
    message(STATUS "System Abseil not found - fetching from source")
    FetchContent_Declare(
      abseil-cpp
      GIT_REPOSITORY https://github.com/abseil/abseil-cpp
      GIT_TAG        20260107.1
    )
    set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
    set(ABSL_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(abseil-cpp)
endif()

# RapidJSON Configuration
# The last release, 1.1.0, is from 2016 and does not compile with GCC 16, so this
# is a commit from master. Dockerfile.base clones the same one.
FetchContent_Declare(
  rapidjson
  GIT_REPOSITORY https://github.com/Tencent/rapidjson
  GIT_TAG        297637bc0a0f00dc504dbc1a47ebdaa577f8ae19  # 2026-10-29
)
set(RAPIDJSON_BUILD_DOC OFF CACHE BOOL "" FORCE)
set(RAPIDJSON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RAPIDJSON_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(RAPIDJSON_BUILD_THIRDPARTY_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(rapidjson)

# RapidJSON is header-only. We must define the include path for the project.
# The headers are located in the 'include' subdirectory of the fetched source.
add_library(rapidjson_interface INTERFACE)
target_include_directories(rapidjson_interface SYSTEM INTERFACE ${rapidjson_SOURCE_DIR}/include)

# Option to disable OpenTelemetry (avoids static initialization that can block)
option(WITH_TELEMETRY "Enable OpenTelemetry distributed tracing" ON)

# Option to enable debug metrics (adds scrape overhead, use for development only)
# See BACKLOG.md Section 8.5 for rationale
option(RANVIER_DEBUG_METRICS "Enable gossip debug metrics (crypto offload stats, overflow counters)" OFF)

# Native vLLM KV-event subscriber (BACKLOG §20.1 P0.1). ON by default so the
# default build compiles the subscriber TU (runtime stays opt-in via
# kv_events.enabled + per-backend ports). libzmq is required only when the
# full server is built (Seastar found) — unit-test-only builds never touch
# it. Pass -DWITH_KV_EVENTS=OFF for a zmq-free server build.
option(WITH_KV_EVENTS "Enable native vLLM KV-event subscription (requires libzmq)" ON)

# GIE Endpoint-Picker (EPP) ext_proc gRPC compatibility mode (BACKLOG §20.2
# P1.4). OFF by default: gRPC + protobuf are a heavy dependency and the EPP is a
# compatibility mode alongside the standalone inline data plane, not the primary
# path. When ON, the ext_proc stubs are generated at build time from
# proto/ext_proc_min.proto (protoc + grpc_cpp_plugin). Pass -DWITH_GIE_EPP=ON to
# build it; runtime stays opt-in via gie_epp.enabled.
option(WITH_GIE_EPP "Enable GIE Endpoint-Picker ext_proc gRPC server (requires gRPC + protobuf)" OFF)

if(WITH_TELEMETRY)
    # OpenTelemetry C++ SDK Configuration
    # Provides distributed tracing with Zipkin HTTP export support
    # Note: OTLP export requires protobuf; use WITH_OTLP_HTTP=ON if protobuf is installed
    find_package(Protobuf QUIET)
    # OpenTelemetry uses this package or target if it exists (json-devel on Fedora).
    # Left alone, it downloads nlohmann/json 3.11.2 during the build, which CMake 4
    # refuses to configure.
    find_package(nlohmann_json QUIET)
    if(NOT nlohmann_json_FOUND)
        FetchContent_Declare(
          nlohmann_json
          GIT_REPOSITORY https://github.com/nlohmann/json
          GIT_TAG        v3.12.0
          GIT_SHALLOW    TRUE
        )
        set(JSON_BuildTests OFF CACHE INTERNAL "")
        FetchContent_MakeAvailable(nlohmann_json)
    endif()
    FetchContent_Declare(
      opentelemetry-cpp
      GIT_REPOSITORY https://github.com/open-telemetry/opentelemetry-cpp
      GIT_TAG        v1.14.2
    )
    if(Protobuf_FOUND)
        message(STATUS "Protobuf found - enabling OTLP exporter")
        set(WITH_OTLP_HTTP ON CACHE BOOL "" FORCE)
    else()
        message(STATUS "Protobuf not found - using Zipkin exporter (install libprotobuf-dev for OTLP)")
        set(WITH_OTLP_HTTP OFF CACHE BOOL "" FORCE)
    endif()
    set(WITH_OTLP_GRPC OFF CACHE BOOL "" FORCE)  # Avoid gRPC dependency
    set(WITH_ZIPKIN ON CACHE BOOL "" FORCE)  # Zipkin works without protobuf
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(WITH_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(WITH_BENCHMARK OFF CACHE BOOL "" FORCE)
    set(OTELCPP_MAINTAINER_MODE OFF CACHE BOOL "" FORCE)
    set(WITH_ABSEIL OFF CACHE BOOL "" FORCE)  # Don't use external abseil
    set(WITH_STL "CXX20" CACHE STRING "" FORCE)  # Use C++20 stdlib instead of internal absl
    FetchContent_MakeAvailable(opentelemetry-cpp)
else()
    message(STATUS "OpenTelemetry disabled - build with -DWITH_TELEMETRY=ON to enable")
endif()

# SQLite3 Configuration
# Try system SQLite first, fall back to building from source
find_package(SQLite3 QUIET)
if(NOT SQLite3_FOUND)
    message(STATUS "System SQLite3 not found - fetching from source")
    FetchContent_Declare(
      sqlite3
      URL https://www.sqlite.org/2024/sqlite-amalgamation-3450000.zip
      URL_HASH SHA256=bde30d13ebdf84926ddd5e8b6df145be03a577a48fd075a087a5dd815bcdf740
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(sqlite3)

    # Build SQLite as a library
    add_library(sqlite3_lib STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
    target_include_directories(sqlite3_lib PUBLIC ${sqlite3_SOURCE_DIR})
    set(SQLITE3_LIBRARIES sqlite3_lib)
    set(SQLITE3_INCLUDE_DIRS ${sqlite3_SOURCE_DIR})
else()
    message(STATUS "Found system SQLite3: ${SQLite3_VERSION}")
    set(SQLITE3_LIBRARIES SQLite::SQLite3)
    set(SQLITE3_INCLUDE_DIRS ${SQLite3_INCLUDE_DIRS})
endif()

# Seastar Configuration (Optional - for full server build)
find_package(Seastar QUIET)

if(Seastar_FOUND)
    message(STATUS "Seastar found - building full server and all tests")

    # OpenSSL Configuration (Required for DTLS gossip encryption)
    find_package(OpenSSL REQUIRED)
    message(STATUS "OpenSSL found: ${OPENSSL_VERSION}")
    message(STATUS "OpenSSL include: ${OPENSSL_INCLUDE_DIR}")
    message(STATUS "OpenSSL libraries: ${OPENSSL_LIBRARIES}")

    # Tokenizers-CPP Configuration (Downloads it automatically)
    # Pinned to a specific commit for reproducible builds. Older tags (v0.1.0,
    # v0.1.1) have API incompatibilities with the tokenizers crate version that
    # Cargo resolves to. There's a known crash in tokenizers 0.21.4
    # NormalizedString::slice — this pin uses HF tokenizer 0.21.2.
    # To update: see "Updating pinned tokenizers-cpp" in BACKLOG.md §20.10.
    FetchContent_Declare(
      tokenizers_cpp
      GIT_REPOSITORY https://github.com/mlc-ai/tokenizers-cpp
      GIT_TAG        34885cfd7b9ef27b859c28a41e71413dd31926f5  # 2026-01-23 (CMake compat + HF 0.21.2)
    )
    # Suppress warnings from third-party code compiled within tokenizers_cpp
    # (vendored protobuf-lite emits -Warray-bounds false positives with GCC 12+)
    set(_saved_c_flags "${CMAKE_C_FLAGS}")
    set(_saved_cxx_flags "${CMAKE_CXX_FLAGS}")
    string(APPEND CMAKE_C_FLAGS " -w")
    string(APPEND CMAKE_CXX_FLAGS " -w")
    FetchContent_MakeAvailable(tokenizers_cpp)
    set(CMAKE_C_FLAGS "${_saved_c_flags}")
    set(CMAKE_CXX_FLAGS "${_saved_cxx_flags}")

    # ==========================================================================
    # Patch tokenizers-cpp to use jemalloc as Rust's global allocator
    # ==========================================================================
    # WHY: Seastar replaces malloc globally with its per-shard allocator. When Rust
    # FFI code runs on worker threads, allocations are tracked as foreign_mallocs.
    # The interaction between Seastar's do_foreign_free and Rust's internal allocator
    # causes memory corruption under stress (SIGSEGV with corrupted pointers).
    #
    # SOLUTION: Build tokenizers-cpp with tikv-jemallocator as the global allocator.
    # This gives Rust its own memory allocator that bypasses Seastar entirely.
    #
    # See: Rule #15 in .dev-context/claude-context.md
    # See: BACKLOG.md "Rebuild tokenizers-cpp with statically-linked jemalloc"
    # ==========================================================================

    set(TOKENIZERS_CARGO_TOML "${tokenizers_cpp_SOURCE_DIR}/rust/Cargo.toml")
    set(TOKENIZERS_LIB_RS "${tokenizers_cpp_SOURCE_DIR}/rust/src/lib.rs")

    # Check if patches have already been applied (idempotent patching)
    file(READ "${TOKENIZERS_CARGO_TOML}" CARGO_TOML_CONTENT)
    string(FIND "${CARGO_TOML_CONTENT}" "tikv-jemallocator" JEMALLOC_FOUND)

    if(JEMALLOC_FOUND EQUAL -1)
        message(STATUS "Patching tokenizers-cpp to use jemalloc allocator...")

        # Patch Cargo.toml: Add tikv-jemallocator dependency
        string(REPLACE
            "[dependencies]"
            "[dependencies]\ntikv-jemallocator = \"0.6\""
            CARGO_TOML_PATCHED
            "${CARGO_TOML_CONTENT}"
        )
        file(WRITE "${TOKENIZERS_CARGO_TOML}" "${CARGO_TOML_PATCHED}")
        message(STATUS "  - Added tikv-jemallocator to Cargo.toml")

        # Patch lib.rs: Add global allocator declaration at the top
        file(READ "${TOKENIZERS_LIB_RS}" LIB_RS_CONTENT)
        set(JEMALLOC_DECLARATION
"// =============================================================================
// PATCHED BY RANVIER: Use jemalloc as global allocator for Seastar compatibility
// Seastar replaces malloc globally. Without this, Rust FFI causes memory corruption.
// See: Rule #15 in ranvier-core/.dev-context/claude-context.md
// =============================================================================
use tikv_jemallocator::Jemalloc;

#[global_allocator]
static GLOBAL: Jemalloc = Jemalloc;

")
        set(LIB_RS_PATCHED "${JEMALLOC_DECLARATION}${LIB_RS_CONTENT}")
        file(WRITE "${TOKENIZERS_LIB_RS}" "${LIB_RS_PATCHED}")
        message(STATUS "  - Added #[global_allocator] to lib.rs")

        message(STATUS "Tokenizers-cpp jemalloc patch complete")
    else()
        message(STATUS "Tokenizers-cpp jemalloc patch already applied (skipping)")
    endif()

    # Limit the Noise
    add_compile_options(-fmax-errors=3)

    # =========================================================================
    # Embed dashboard HTML as a compile-time C++ string
    # =========================================================================
    # Uses a custom target to run a CMake script at build time, so edits to
    # index.html are picked up by `make` without re-running `cmake`.
    # The script reads the HTML, injects it into the .hpp.in template via
    # configure_file, and writes dashboard_resource.hpp to the build tree.
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/generated)
    add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/generated/dashboard_resource.hpp
        COMMAND ${CMAKE_COMMAND}
            -DDASHBOARD_IN=${CMAKE_CURRENT_SOURCE_DIR}/src/dashboard/dashboard_resource.hpp.in
            -DDASHBOARD_HTML=${CMAKE_CURRENT_SOURCE_DIR}/src/dashboard/index.html
            -DDASHBOARD_OUT=${CMAKE_BINARY_DIR}/generated/dashboard_resource.hpp
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_dashboard.cmake
        DEPENDS
            ${CMAKE_CURRENT_SOURCE_DIR}/src/dashboard/index.html
            ${CMAKE_CURRENT_SOURCE_DIR}/src/dashboard/dashboard_resource.hpp.in
            ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_dashboard.cmake
        COMMENT "Embedding dashboard HTML into dashboard_resource.hpp"
    )
    # Custom target so the header is generated before compilation
    add_custom_target(dashboard_resource
        DEPENDS ${CMAKE_BINARY_DIR}/generated/dashboard_resource.hpp
    )

    # =========================================================================
    # ranvier_core library (the server, minus main())
    # =========================================================================
    # ranvier_core holds the entire server except main(): run_application.cpp
    # carries ranvier::run_application() and the rest are the service .cpp
    # files. ranvier_server below is just a main() that links this library.
    # Exposing the bring-up as a library lets a downstream build pull this
    # project in via add_subdirectory() and own main() itself (e.g. to register
    # custom services before startup) by linking ranvier_core in place of the
    # bundled ranvier_server.
    #
    # Same source list as ranvier_server, with src/run_application.cpp standing
    # in for src/main.cpp (it holds run_application() but defines no main()).
    add_library(ranvier_core STATIC
      src/run_application.cpp
      src/agent_registry.cpp
      src/alignment_prober.cpp
      src/api_listener.cpp
      src/application.cpp
      src/async_persistence.cpp
      src/client_stall_timeout.cpp
      src/config_loader.cpp
      src/config_loader_async.cpp
      src/crypto_offloader.cpp
      src/dtls_context.cpp
      src/gossip_consensus.cpp
      src/gossip_protocol.cpp
      src/gossip_service.cpp
      src/gossip_transport.cpp
      src/health_service.cpp
      src/http_chunked_flush.cpp
      src/http_controller.cpp
      src/intent_classifier.cpp
      src/k8s_discovery_service.cpp
      src/local_discovery.cpp
      src/node_slab.cpp
      src/router_service.cpp
      src/stream_parser.cpp
      src/telemetry_service.cpp
      src/tokenizer_service.cpp
      src/tokenizer_thread_pool.cpp
      src/sqlite_persistence.cpp
      src/tracing_service.cpp
      src/worker_affinity.cpp
    )
    add_dependencies(ranvier_core dashboard_resource)

    # Usage requirements are PUBLIC so they propagate to ranvier_server and to
    # any downstream target that links ranvier_core. The src/ include lets a
    # downstream main() reach "application.hpp" (run_application() and the
    # service seams); generated/ carries the build-time dashboard_resource.hpp.
    target_include_directories(ranvier_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_BINARY_DIR}/generated
        ${SQLITE3_INCLUDE_DIRS}
    )

    # Streamed replies: Seastar's chunked sink drops flush(), so redirect the
    # function that creates it to src/http_chunked_flush.cpp, which explains why.
    # --undefined makes the linker take that file out of the ranvier_core
    # archive; nothing else refers to it. PUBLIC so every binary gets both.
    set(SEASTAR_CHUNKED_STREAM
        _ZN7seastar4http8internal31make_http_chunked_output_streamERNS_13output_streamIcEE)
    target_link_options(ranvier_core PUBLIC
        "LINKER:--wrap=${SEASTAR_CHUNKED_STREAM}"
        "LINKER:--undefined=__wrap_${SEASTAR_CHUNKED_STREAM}")

    # Debug metrics configuration (optional)
    # Enables 8 additional gossip metrics for crypto offload debugging
    if(RANVIER_DEBUG_METRICS)
        target_compile_definitions(ranvier_core PUBLIC RANVIER_DEBUG_METRICS)
        message(STATUS "Gossip debug metrics enabled")
    endif()

    # Native KV-event subscriber (libzmq confined to this TU's worker thread)
    if(WITH_KV_EVENTS)
        find_library(ZMQ_LIBRARY NAMES zmq)
        find_path(ZMQ_INCLUDE_DIR NAMES zmq.h)
        if(NOT ZMQ_LIBRARY OR NOT ZMQ_INCLUDE_DIR)
            message(FATAL_ERROR "WITH_KV_EVENTS=ON (the default) but libzmq was not found. "
                                "Install zeromq-devel (Fedora) / libzmq3-dev (Debian), "
                                "or pass -DWITH_KV_EVENTS=OFF for a zmq-free server build.")
        endif()
        message(STATUS "Native KV events enabled: libzmq at ${ZMQ_LIBRARY}")
        target_sources(ranvier_core PRIVATE src/kv_event_subscriber.cpp)
        target_compile_definitions(ranvier_core PUBLIC RANVIER_WITH_KV_EVENTS)
        target_include_directories(ranvier_core PRIVATE ${ZMQ_INCLUDE_DIR})
        target_link_libraries(ranvier_core PUBLIC ${ZMQ_LIBRARY})
    else()
        message(STATUS "Native KV events disabled (WITH_KV_EVENTS=OFF)")
    endif()

    # GIE Endpoint-Picker (EPP) ext_proc gRPC server (gRPC confined to
    # gie_epp_server.cpp + the generated stubs). The minimal ext_proc proto is
    # compiled at build time so we do not vendor generated code.
    if(WITH_GIE_EPP)
        find_package(Protobuf CONFIG QUIET)
        if(NOT Protobuf_FOUND)
            find_package(Protobuf QUIET)  # module-mode fallback
        endif()
        find_package(gRPC CONFIG QUIET)
        if(NOT Protobuf_FOUND OR NOT gRPC_FOUND)
            message(FATAL_ERROR "WITH_GIE_EPP=ON but gRPC/Protobuf were not found. "
                                "Install grpc + protobuf dev packages (e.g. "
                                "grpc-devel/protobuf-devel on Fedora, libgrpc++-dev/"
                                "libprotobuf-dev/protobuf-compiler-grpc on Debian), "
                                "or pass -DWITH_GIE_EPP=OFF.")
        endif()

        set(EPP_PROTO ${CMAKE_CURRENT_SOURCE_DIR}/proto/ext_proc_min.proto)
        set(EPP_GEN_DIR ${CMAKE_BINARY_DIR}/generated/gie_epp)
        file(MAKE_DIRECTORY ${EPP_GEN_DIR})
        set(EPP_PB_CC   ${EPP_GEN_DIR}/ext_proc_min.pb.cc)
        set(EPP_PB_H    ${EPP_GEN_DIR}/ext_proc_min.pb.h)
        set(EPP_GRPC_CC ${EPP_GEN_DIR}/ext_proc_min.grpc.pb.cc)
        set(EPP_GRPC_H  ${EPP_GEN_DIR}/ext_proc_min.grpc.pb.h)

        add_custom_command(
            OUTPUT ${EPP_PB_CC} ${EPP_PB_H} ${EPP_GRPC_CC} ${EPP_GRPC_H}
            COMMAND $<TARGET_FILE:protobuf::protoc>
            ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/proto
                 --cpp_out=${EPP_GEN_DIR}
                 --grpc_out=${EPP_GEN_DIR}
                 --plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>
                 ${EPP_PROTO}
            DEPENDS ${EPP_PROTO}
            COMMENT "Generating GIE ext_proc gRPC stubs from ext_proc_min.proto"
            VERBATIM)

        message(STATUS "GIE EPP enabled: gRPC ext_proc server (port via gie_epp.port)")
        target_sources(ranvier_core PRIVATE
            src/gie_epp_server.cpp
            ${EPP_PB_CC}
            ${EPP_GRPC_CC})
        target_include_directories(ranvier_core PRIVATE ${EPP_GEN_DIR})
        target_compile_definitions(ranvier_core PUBLIC RANVIER_WITH_GIE_EPP)
        target_link_libraries(ranvier_core PUBLIC gRPC::grpc++ protobuf::libprotobuf)
    else()
        message(STATUS "GIE EPP disabled (WITH_GIE_EPP=OFF)")
    endif()

    # OpenTelemetry configuration (optional)
    # Note: We always use the Zipkin exporter because the OTLP exporter (which uses
    # protobuf) has static initialization that blocks before main() runs.
    # Zipkin exports to the same collectors (Jaeger, Tempo, etc.) via HTTP/JSON.
    if(WITH_TELEMETRY)
        set(OTEL_LIBS
            opentelemetry_trace
            opentelemetry_exporter_zipkin_trace
            opentelemetry_resources
            opentelemetry_common
        )
        message(STATUS "OpenTelemetry: Using Zipkin exporter (OTLP disabled due to protobuf static init issues)")
    else()
        target_compile_definitions(ranvier_core PUBLIC RANVIER_NO_TELEMETRY)
        set(OTEL_LIBS "")
    endif()

    target_link_libraries(ranvier_core
      PUBLIC
      Seastar::seastar
      tokenizers_cpp
      ${SQLITE3_LIBRARIES}
      yaml-cpp::yaml-cpp
      rapidjson_interface
      absl::flat_hash_map
      absl::flat_hash_set
      absl::inlined_vector
      OpenSSL::SSL
      OpenSSL::Crypto
      ${OTEL_LIBS}
    )

    # The OSS server binary: just main(), linked against the library above.
    add_executable(ranvier_server src/main.cpp)
    target_link_libraries(ranvier_server PRIVATE ranvier_core)

    # Copy the assets folder to the build directory automatically
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/assets DESTINATION ${CMAKE_BINARY_DIR})

    # Install targets for `make install` / packaging
    install(TARGETS ranvier_server DESTINATION bin)
    install(FILES assets/gpt2.json
            DESTINATION share/ranvier
            OPTIONAL)
    install(FILES ranvier-local.yaml.example
            DESTINATION share/ranvier/examples
            OPTIONAL)
else()
    message(STATUS "Seastar not found - building unit tests only")
endif()

# =============================================================================
# Unit Tests
# =============================================================================
enable_testing()
include(GoogleTest)

# RadixTree Unit Tests (Pure C++, no Seastar dependency)
add_executable(radix_tree_test
  tests/unit/radix_tree_test.cpp
  src/node_slab.cpp
)
target_include_directories(radix_tree_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(radix_tree_test
  PRIVATE
  GTest::gtest_main
  absl::inlined_vector
)
gtest_discover_tests(radix_tree_test)

# ChatTemplate Unit Tests (Pure C++, header-only)
add_executable(chat_template_test
  tests/unit/chat_template_test.cpp
)
target_include_directories(chat_template_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(chat_template_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(chat_template_test)

# AlignmentProbe Unit Tests (Pure C++, header-only; BACKLOG section 30)
# RequestRewriter is included for the routing-path check, hence RapidJSON.
add_executable(alignment_probe_test
  tests/unit/alignment_probe_test.cpp
)
target_include_directories(alignment_probe_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(alignment_probe_test
  PRIVATE
  GTest::gtest_main
  rapidjson_interface
)
gtest_discover_tests(alignment_probe_test)

# BoundaryDetector Unit Tests (Pure C++, header-only)
add_executable(boundary_detector_test
  tests/unit/boundary_detector_test.cpp
)
target_include_directories(boundary_detector_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(boundary_detector_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(boundary_detector_test)

# IntentClassifier Unit Tests (Pure C++, no Seastar)
add_executable(intent_classifier_test
  tests/unit/intent_classifier_test.cpp
  src/intent_classifier.cpp
)
target_include_directories(intent_classifier_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(intent_classifier_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(intent_classifier_test)

# TextValidator Unit Tests (Pure C++, header-only)
add_executable(text_validator_test
  tests/unit/text_validator_test.cpp
)
target_include_directories(text_validator_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(text_validator_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(text_validator_test)

# ParseUtils Unit Tests (Pure C++, header-only)
# Includes cache_event_parser.hpp tests which need RapidJSON (header-only)
add_executable(parse_utils_test
  tests/unit/parse_utils_test.cpp
)
target_include_directories(parse_utils_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(parse_utils_test
  PRIVATE
  GTest::gtest_main
  rapidjson_interface
)
gtest_discover_tests(parse_utils_test)

# Prometheus Parser Unit Tests (Pure C++, header-only)
add_executable(prometheus_parser_test
  tests/unit/prometheus_parser_test.cpp
)
target_include_directories(prometheus_parser_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(prometheus_parser_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(prometheus_parser_test)

# VLLMMetrics Unit Tests (Pure C++, header-only)
add_executable(vllm_metrics_test
  tests/unit/vllm_metrics_test.cpp
)
target_include_directories(vllm_metrics_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(vllm_metrics_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(vllm_metrics_test)

# HealthService Storage Unit Tests (Pure C++, replicates store/get logic)
add_executable(health_service_test
  tests/unit/health_service_test.cpp
)
target_include_directories(health_service_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(health_service_test
  PRIVATE
  GTest::gtest_main
  absl::flat_hash_map
)
gtest_discover_tests(health_service_test)

# Logging Unit Tests (Pure C++, uses stubs for Seastar/fmt)
# Tests generate_request_id format and header extraction helpers.
add_executable(logging_test
  tests/unit/logging_test.cpp
)
target_include_directories(logging_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(logging_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(logging_test)

# ShardLoadMetrics Unit Tests (Pure C++, uses stubs for Seastar)
# Tests RAII guards, atomic counters, load scoring, and snapshot semantics.
add_executable(shard_load_metrics_test
  tests/unit/shard_load_metrics_test.cpp
)
target_include_directories(shard_load_metrics_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(shard_load_metrics_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(shard_load_metrics_test)

# MetricsService Unit Tests (Pure C++, uses stubs for Seastar metrics)
# Tests histogram buckets, bounded containers (Rule #4), cache-hit-ratio,
# prefix skip averaging, and counter recording.
add_executable(metrics_service_test
  tests/unit/metrics_service_test.cpp
)
target_include_directories(metrics_service_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(metrics_service_test
  PRIVATE
  GTest::gtest_main
  absl::flat_hash_map
)
gtest_discover_tests(metrics_service_test)

# StreamSummary Unit Tests (Pure C++, no Seastar deps)
# Space-Saving bounded top-K: capacity bound (Rule #4), eviction + error bounds,
# heavy-hitter retention, snapshot ordering. Reactor-free by construction.
add_executable(stream_summary_test
  tests/unit/stream_summary_test.cpp
)
target_include_directories(stream_summary_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(stream_summary_test
  PRIVATE
  GTest::gtest_main
  absl::flat_hash_map
)
gtest_discover_tests(stream_summary_test)

# Hot-prefix telemetry hot-path microbenchmark (BACKLOG §21). Reactor-free, no
# gtest — a plain main() printing ns/op. Built with the tree but NOT a ctest;
# run via `make bench-hot-prefix` (Release).
add_executable(hot_prefix_bench
  tests/bench/hot_prefix_bench.cpp
)
target_include_directories(hot_prefix_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(hot_prefix_bench
  PRIVATE
  absl::flat_hash_map
)


# Tests the wire-stable BackendType / HardwareLabel / WorkloadPattern ordinals
# (forward-compat contract — see src/telemetry_schema.hpp), TelemetryBucketKey
# hash/equality, AggregateRecord merge semantics, WindowReport defaults, and
# NoopSink factory.
# Reactor-free by construction: never calls .then()/.finally() on the stubbed
# futures, so it cannot trip the reactor-deref segfault.
add_executable(telemetry_sink_test
  tests/unit/telemetry_sink_test.cpp
)
target_include_directories(telemetry_sink_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(telemetry_sink_test
  PRIVATE
  GTest::gtest_main
  absl::flat_hash_map
)
gtest_discover_tests(telemetry_sink_test)

# Routing-score weights provider unit tests: the provider seam (interface +
# NoopRoutingWeightsProvider default + process-wide factory slot), the off-
# request-path snapshot build, the hot-path resolve, and the two parity checks
# against the unified route scorer (no-op fallthrough + single-key override).
# Reactor-free by construction: the provider query path has no Seastar.
add_executable(routing_weights_provider_test
  tests/unit/routing_weights_provider_test.cpp
)
target_include_directories(routing_weights_provider_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(routing_weights_provider_test
  PRIVATE
  GTest::gtest_main
  absl::flat_hash_map
)
gtest_discover_tests(routing_weights_provider_test)

# Usage-ledger sink unit tests: UsageEvent defaults + forward-compat
# readability (wire contract — see src/usage_ledger_schema.hpp), the
# NoopUsageLedgerSink default, the process-wide factory seam, and that a sink
# double receives the event verbatim through record().
# Reactor-free by construction: never calls .then()/.finally()/.get() on the
# stubbed futures (only flush()'s return is held, never driven).
add_executable(usage_ledger_test
  tests/unit/usage_ledger_test.cpp
)
target_include_directories(usage_ledger_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(usage_ledger_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(usage_ledger_test)

# Downstream-service seam unit tests: the process-wide factory slot semantics
# (unset => none, install, reset-to-null). Reactor-free by construction — the
# stubbed start()/stop() futures are constructed but never driven.
add_executable(downstream_service_test
  tests/unit/downstream_service_test.cpp
)
target_include_directories(downstream_service_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(downstream_service_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(downstream_service_test)

# Admission-policy seam unit tests: AdmissionDecision/AdmissionRequest defaults,
# the process-wide factory slot semantics (unset => none, install, reset), the
# noop pass-through Allow path, and the decision plumbing the controller acts on
# (reject -> Retry-After seconds, warn-header value, priority override honoured
# by a real BasicRequestScheduler enqueue). Reactor-free by construction — the
# scheduler and the seam are dependency-free; absl is pulled in via
# request_scheduler.hpp (PriorityLevel + the queue).
add_executable(admission_policy_test
  tests/unit/admission_policy_test.cpp
)
target_include_directories(admission_policy_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(admission_policy_test
  PRIVATE
  GTest::gtest_main
  absl::flat_hash_map
)
gtest_discover_tests(admission_policy_test)

# GIE Endpoint-Picker plan unit tests: the pure endpoint-formatting + the
# set-endpoint-vs-503 decision (src/gie_epp_plan.hpp). No gRPC / Seastar deps —
# the gRPC server itself is integration-verified. Always built (independent of
# WITH_GIE_EPP) since the helper is dependency-free.
add_executable(gie_epp_test
  tests/unit/gie_epp_test.cpp
)
target_include_directories(gie_epp_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(gie_epp_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gie_epp_test)

# Response-usage parser unit tests: extracting the engine's authoritative
# `usage` from non-streaming bodies + streaming SSE blobs (src/response_usage_parser.hpp).
# Pure / dependency-free.
add_executable(response_usage_parser_test
  tests/unit/response_usage_parser_test.cpp
)
target_include_directories(response_usage_parser_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(response_usage_parser_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(response_usage_parser_test)

# NodeSlab Unit Tests (Pure C++, no Seastar dependency)
# Tests slab allocator: allocate/free round-trips, free-list integrity,
# peak tracking, auto-growth, and make_node factory methods.
add_executable(node_slab_test
  tests/unit/node_slab_test.cpp
  src/node_slab.cpp
)
target_include_directories(node_slab_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(node_slab_test
  PRIVATE
  GTest::gtest_main
  absl::inlined_vector
)
gtest_discover_tests(node_slab_test)

# MpscRingBuffer Unit Tests (Pure C++, no Seastar dependency)
# Tests lock-free MPSC ring buffer: push/pop, drain, wraparound, capacity
# rounding, move-only types, variant types, multi-producer correctness.
add_executable(mpsc_ring_buffer_test
  tests/unit/mpsc_ring_buffer_test.cpp
)
target_include_directories(mpsc_ring_buffer_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(mpsc_ring_buffer_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(mpsc_ring_buffer_test)

# CrossShardRequest Unit Tests (Pure C++, uses stubs for Seastar)
# Tests validation limits, force_local_allocation, and result factories.
add_executable(cross_shard_request_test
  tests/unit/cross_shard_request_test.cpp
)
target_include_directories(cross_shard_request_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(cross_shard_request_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(cross_shard_request_test)

# TracingService Unit Tests (W3C traceparent parsing only, no OTel)
# Compiled with RANVIER_NO_TELEMETRY; real parse logic provided in test file.
add_executable(tracing_service_test
  tests/unit/tracing_service_test.cpp
)
target_compile_definitions(tracing_service_test PRIVATE RANVIER_NO_TELEMETRY)
target_include_directories(tracing_service_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(tracing_service_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(tracing_service_test)

# Persistence Unit Tests (Pure C++, no Seastar dependency)
add_executable(persistence_test
  tests/unit/persistence_test.cpp
  src/sqlite_persistence.cpp
)
target_include_directories(persistence_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${SQLITE3_INCLUDE_DIRS})
target_link_libraries(persistence_test
  PRIVATE
  GTest::gtest_main
  ${SQLITE3_LIBRARIES}
)
gtest_discover_tests(persistence_test)

# Config Unit Tests (Pure C++, no Seastar dependency)
add_executable(config_test
  tests/unit/config_test.cpp
  src/config_loader.cpp
)
target_include_directories(config_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(config_test
  PRIVATE
  GTest::gtest_main
  yaml-cpp::yaml-cpp
)
gtest_discover_tests(config_test)

# Priority Tier Unit Tests (Pure C++, no Seastar dependency)
# Tests PriorityLevel enum, parsing, cascade logic, and PriorityTierConfig.
add_executable(priority_tier_test
  tests/unit/priority_tier_test.cpp
)
target_include_directories(priority_tier_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(priority_tier_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(priority_tier_test)

# GPU-Seconds Accounting Unit Tests (Pure C++, no Seastar dependency)
# Tests the capacity-weighted-uptime arithmetic behind backend_gpu_seconds_total.
add_executable(gpu_seconds_accounting_test
  tests/unit/gpu_seconds_accounting_test.cpp
)
target_include_directories(gpu_seconds_accounting_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(gpu_seconds_accounting_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gpu_seconds_accounting_test)

# Request Scheduler Unit Tests (No Seastar dependency, uses absl::flat_hash_map)
add_executable(request_scheduler_test
  tests/unit/request_scheduler_test.cpp
)
target_include_directories(request_scheduler_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(request_scheduler_test
  PRIVATE
  absl::flat_hash_map
  GTest::gtest_main
)
gtest_discover_tests(request_scheduler_test)

# Gossip Protocol Unit Tests (Pure C++, no Seastar dependency)
# Tests for gossip wire format, packet serialization/deserialization
add_executable(gossip_protocol_test
  tests/unit/gossip_protocol_test.cpp
)
target_include_directories(gossip_protocol_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gossip_protocol_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gossip_protocol_test)

# Gossip Cache Eviction Packet Tests (Pure C++, no Seastar dependency)
# Tests for CacheEvictionPacket wire format serialization/deserialization (Phase 2)
add_executable(gossip_cache_eviction_test
  tests/unit/gossip_cache_eviction_test.cpp
)
target_include_directories(gossip_cache_eviction_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gossip_cache_eviction_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gossip_cache_eviction_test)

# Gossip Cache-State Packet Tests (Pure C++, no Seastar dependency)
# Tests for CacheStatePacket wire format + forward-compat (cache-residency routing)
add_executable(gossip_cache_state_test
  tests/unit/gossip_cache_state_test.cpp
)
target_include_directories(gossip_cache_state_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gossip_cache_state_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gossip_cache_state_test)

# Gossip Hot-Prefix-Digest Packet Unit Tests (BACKLOG §21 P2; wire-format only,
# packet replicated in-test, no Seastar — mirrors gossip_cache_state_test).
add_executable(gossip_hot_prefix_digest_test
  tests/unit/gossip_hot_prefix_digest_test.cpp
)
target_include_directories(gossip_hot_prefix_digest_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gossip_hot_prefix_digest_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gossip_hot_prefix_digest_test)

# Gossip Extension Packet Unit Tests (opaque downstream payload channel;
# wire-format only, packet replicated in-test, no Seastar — mirrors
# gossip_cache_state_test).
add_executable(gossip_extension_test
  tests/unit/gossip_extension_test.cpp
)
target_include_directories(gossip_extension_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gossip_extension_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gossip_extension_test)

# Cache-Topology Index Unit Tests (BACKLOG §21 P2; pure structure, no Seastar).
# Per-node set-replace, peer-death eviction, TTL age-out, self-clean, bounds.
add_executable(cache_topology_index_test
  tests/unit/cache_topology_index_test.cpp
)
target_include_directories(cache_topology_index_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(cache_topology_index_test
  PRIVATE
  GTest::gtest_main
  absl::flat_hash_map
  absl::flat_hash_set
)
gtest_discover_tests(cache_topology_index_test)

# Gossip Transport Ownership Pattern Tests (Pure C++, no Seastar dependency)
# Tests verifying shard-local ownership patterns (Rule #0: no std::shared_ptr)
add_executable(gossip_transport_ownership_test
  tests/unit/gossip_transport_ownership_test.cpp
)
target_include_directories(gossip_transport_ownership_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gossip_transport_ownership_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gossip_transport_ownership_test)

# Route Batching Unit Tests (Pure C++, no Seastar dependency)
# Tests for route batching data structures and behavior
add_executable(route_batching_test
  tests/unit/route_batching_test.cpp
)
target_include_directories(route_batching_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(route_batching_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(route_batching_test)

# K8s Discovery Unit Tests (Pure C++, no Seastar dependency)
# Tests for K8s EndpointSlice parsing and JSON helpers
add_executable(k8s_discovery_test
  tests/unit/k8s_discovery_test.cpp
)
target_include_directories(k8s_discovery_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(k8s_discovery_test
  PRIVATE
  GTest::gtest_main
  rapidjson_interface
  absl::flat_hash_set
)
gtest_discover_tests(k8s_discovery_test)

# Local Discovery Unit Tests (Pure C++, no Seastar dependency)
# Tests for server type detection and model response parsing
add_executable(local_discovery_test
  tests/unit/local_discovery_test.cpp
)
target_include_directories(local_discovery_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(local_discovery_test
  PRIVATE
  GTest::gtest_main
  rapidjson_interface
)
gtest_discover_tests(local_discovery_test)

# Request Rewriter Unit Tests (Pure C++, no Seastar dependency)
# Tests for JSON request parsing and token ID injection
add_executable(request_rewriter_test
  tests/unit/request_rewriter_test.cpp
)
target_include_directories(request_rewriter_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(request_rewriter_test
  PRIVATE
  GTest::gtest_main
  rapidjson_interface
)
gtest_discover_tests(request_rewriter_test)

# Prefix Affinity Unit Tests (Pure C++, no Seastar dependency)
# Tests for prefix-affinity routing hash function and backend selection
add_executable(prefix_affinity_test
  tests/unit/prefix_affinity_test.cpp
)
target_include_directories(prefix_affinity_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(prefix_affinity_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(prefix_affinity_test)

# Load-Aware Routing Unit Tests (Pure C++, no Seastar dependency)
# Tests for load-aware backend selection algorithm and BackendRequestGuard
add_executable(load_aware_routing_test
  tests/unit/load_aware_routing_test.cpp
)
target_include_directories(load_aware_routing_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(load_aware_routing_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(load_aware_routing_test)

# GPU Load-Aware Routing Unit Tests (Pure C++, no Seastar dependency)
# Tests for composite load calculation (local + GPU) and cache staleness
add_executable(gpu_load_routing_test
  tests/unit/gpu_load_routing_test.cpp
)
target_include_directories(gpu_load_routing_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gpu_load_routing_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(gpu_load_routing_test)

# Unified Route Scorer Unit Tests (Pure C++, no Seastar dependency)
# Default-weight parity matrix for the weighted routing decision core:
# term hinges, placement/dispatch argmaxes, tie-break order, weight knobs.
add_executable(route_scorer_test
  tests/unit/route_scorer_test.cpp
)
target_include_directories(route_scorer_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(route_scorer_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(route_scorer_test)

# Native KV-Event Decoder + Ledger Unit Tests (Pure C++, no Seastar, no ZMQ)
# msgpack-subset decode of vLLM KVEventBatch payloads and the FNV hash-bridge
# ledger that translates block events into Ranvier prefix-hash operations.
add_executable(kv_event_translation_test
  tests/unit/kv_event_translation_test.cpp
)
target_include_directories(kv_event_translation_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(kv_event_translation_test
  PRIVATE
  absl::flat_hash_map
  absl::flat_hash_set
  GTest::gtest_main
)
gtest_discover_tests(kv_event_translation_test)

# Quorum / Split-Brain Detection Unit Tests (Pure C++, no Seastar dependency)
# Tests for quorum calculation, state transitions, and peer liveness with TestClock
add_executable(quorum_test
  tests/unit/quorum_test.cpp
)
target_include_directories(quorum_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
)
target_link_libraries(quorum_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(quorum_test)

# Circuit Breaker Unit Tests (Pure C++, no Seastar dependency)
# Tests for circuit breaker pattern, remove_circuit cleanup (Rule #4), and timing with TestClock
add_executable(circuit_breaker_test
  tests/unit/circuit_breaker_test.cpp
)
target_include_directories(circuit_breaker_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
)
target_link_libraries(circuit_breaker_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(circuit_breaker_test)

# Rate Limiter Unit Tests (Pure C++, no Seastar dependency)
# Tests for token bucket rate limiter, MAX_BUCKETS bound (Rule #4), and timing with TestClock
add_executable(rate_limiter_test
  tests/unit/rate_limiter_test.cpp
)
target_include_directories(rate_limiter_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
)
target_link_libraries(rate_limiter_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(rate_limiter_test)

# Proxy Retry Policy Unit Tests (Pure C++, no Seastar dependency)
# Tests for retry/backoff/fallback decisions, connection error classification,
# fallback backend selection, and backpressure policy with TestClock
add_executable(proxy_retry_policy_test
  tests/unit/proxy_retry_policy_test.cpp
)
target_include_directories(proxy_retry_policy_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
)
target_link_libraries(proxy_retry_policy_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(proxy_retry_policy_test)

# ShardLoadMetrics Concurrency Stress Tests (Pure C++, uses stubs for Seastar)
# Tests concurrent atomic increment/decrement, RAII guard balance, and snapshot under contention
add_executable(shard_load_metrics_concurrency_test
  tests/unit/shard_load_metrics_concurrency_test.cpp
)
target_include_directories(shard_load_metrics_concurrency_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(shard_load_metrics_concurrency_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(shard_load_metrics_concurrency_test)

# Rate Limiter Concurrency Stress Tests (Pure C++, no Seastar dependency)
# Tests atomic overflow counter under MAX_BUCKETS pressure, concurrent allow() with unique IPs,
# and concurrent cleanup/config reads with TestClock
add_executable(rate_limiter_concurrency_test
  tests/unit/rate_limiter_concurrency_test.cpp
)
target_include_directories(rate_limiter_concurrency_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
)
target_link_libraries(rate_limiter_concurrency_test
  PRIVATE
  GTest::gtest_main
)
gtest_discover_tests(rate_limiter_concurrency_test)

# ShardedConfig Unit Tests (Requires Seastar types for header includes)
# Tests ShardedConfig wrapper class for per-core config distribution
if(Seastar_FOUND)
    add_executable(sharded_config_test
      tests/unit/sharded_config_test.cpp
      src/config_loader.cpp
    )
    target_include_directories(sharded_config_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(sharded_config_test
      PRIVATE
      Seastar::seastar
      yaml-cpp::yaml-cpp
      GTest::gtest_main
    )
    gtest_discover_tests(sharded_config_test)

    # request_timeout helper Unit Tests (Requires Seastar types for
    # seastar::timed_out_error base class — the templated helper itself is
    # exercised by integration tests.)
    add_executable(request_timeout_test
      tests/unit/request_timeout_test.cpp
    )
    target_include_directories(request_timeout_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(request_timeout_test
      PRIVATE
      Seastar::seastar
      GTest::gtest_main
    )
    gtest_discover_tests(request_timeout_test)

    # CryptoOffloader Unit Tests (Requires Seastar types)
    # Tests adaptive crypto offloading decision logic and configuration
    add_executable(crypto_offloader_test
      tests/unit/crypto_offloader_test.cpp
      src/crypto_offloader.cpp
    )
    target_include_directories(crypto_offloader_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(crypto_offloader_test
      PRIVATE
      Seastar::seastar
      GTest::gtest_main
    )
    gtest_discover_tests(crypto_offloader_test)

    # AgentRegistry Unit Tests (Requires Seastar types for seastar::http::request)
    # Tests agent identification, pause/resume, metrics, and MAX_KNOWN_AGENTS bound
    add_executable(agent_registry_test
      tests/unit/agent_registry_test.cpp
      src/agent_registry.cpp
    )
    target_include_directories(agent_registry_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(agent_registry_test
      PRIVATE
      Seastar::seastar
      absl::flat_hash_map
      GTest::gtest_main
    )
    gtest_discover_tests(agent_registry_test)

    # DtlsContext Unit Tests (Requires Seastar types for header includes)
    # Tests memory-based certificate loading (load_certs_from_memory) without reactor
    add_executable(dtls_context_test
      tests/unit/dtls_context_test.cpp
      src/dtls_context.cpp
    )
    target_include_directories(dtls_context_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(dtls_context_test
      PRIVATE
      Seastar::seastar
      OpenSSL::SSL
      OpenSSL::Crypto
      GTest::gtest_main
    )
    gtest_discover_tests(dtls_context_test)

# ConnectionPool Unit Tests (Requires Seastar types)
    # Tests pool management logic: per-host limits, global limits, idle timeout
    # eviction, max-age TTL enforcement, and half-open detection with TestClock.
    add_executable(connection_pool_test
      tests/unit/connection_pool_test.cpp
    )
    target_include_directories(connection_pool_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
    )
    target_link_libraries(connection_pool_test
      PRIVATE
      Seastar::seastar
      absl::flat_hash_map
      GTest::gtest_main
    )
    gtest_discover_tests(connection_pool_test)

# StreamParser Unit Tests (Requires Seastar types)
    add_executable(stream_parser_test
      tests/unit/stream_parser_test.cpp
      src/stream_parser.cpp
    )
    target_include_directories(stream_parser_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(stream_parser_test
      PRIVATE
      Seastar::seastar
      GTest::gtest_main
      absl::flat_hash_map
    )
    gtest_discover_tests(stream_parser_test)

    # AsyncPersistence Unit Tests (Requires Seastar types for header includes)
    # Tests queue behavior, backpressure, and configuration without running Seastar event loop
    # Uses gmock for MockPersistenceStore (dependency isolation)
    add_executable(async_persistence_test
      tests/unit/async_persistence_test.cpp
      src/async_persistence.cpp
      src/sqlite_persistence.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(async_persistence_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
      ${SQLITE3_INCLUDE_DIRS}
    )
    target_link_libraries(async_persistence_test
      PRIVATE
      Seastar::seastar
      ${SQLITE3_LIBRARIES}
      GTest::gtest_main
      GTest::gmock
    )
    gtest_discover_tests(async_persistence_test)

    # Application Unit Tests (Requires Seastar types for header includes)
    # Tests Application state machine, config builders, and accessors
    add_executable(application_test
      tests/unit/application_test.cpp
      src/agent_registry.cpp
      src/alignment_prober.cpp
      src/api_listener.cpp
      src/application.cpp
      src/client_stall_timeout.cpp
      src/config_loader.cpp
      src/config_loader_async.cpp
      src/crypto_offloader.cpp
      src/gossip_consensus.cpp
      src/gossip_protocol.cpp
      src/gossip_service.cpp
      src/gossip_transport.cpp
      src/node_slab.cpp
      src/router_service.cpp
      src/health_service.cpp
      src/k8s_discovery_service.cpp
      src/local_discovery.cpp
      src/http_controller.cpp
      src/intent_classifier.cpp
      src/async_persistence.cpp
      src/sqlite_persistence.cpp
      src/stream_parser.cpp
      src/dtls_context.cpp
      src/telemetry_service.cpp
      src/tokenizer_service.cpp
      src/tokenizer_thread_pool.cpp
      src/tracing_service.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(application_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${SQLITE3_INCLUDE_DIRS}
        ${CMAKE_BINARY_DIR}/generated
    )
    add_dependencies(application_test dashboard_resource)
    if(NOT WITH_TELEMETRY)
        target_compile_definitions(application_test PRIVATE RANVIER_NO_TELEMETRY)
    endif()
    if(RANVIER_DEBUG_METRICS)
        target_compile_definitions(application_test PRIVATE RANVIER_DEBUG_METRICS)
    endif()
    target_link_libraries(application_test
      PRIVATE
      Seastar::seastar
      ${SQLITE3_LIBRARIES}
      yaml-cpp::yaml-cpp
      rapidjson_interface
      tokenizers_cpp
      absl::flat_hash_map
      absl::flat_hash_set
      absl::inlined_vector
      OpenSSL::SSL
      OpenSSL::Crypto
      ${OTEL_LIBS}
      GTest::gtest_main
    )
    gtest_discover_tests(application_test)

    # TokenizationCache Unit Tests (Requires Seastar types for header includes)
    # Tests LRU cache for tokenization results (Rule #4: bounded container)
    add_executable(tokenization_cache_test
      tests/unit/tokenization_cache_test.cpp
      src/tokenizer_service.cpp
      src/tokenizer_thread_pool.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(tokenization_cache_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(tokenization_cache_test
      PRIVATE
      Seastar::seastar
      tokenizers_cpp
      absl::flat_hash_map
      GTest::gtest_main
    )
    gtest_discover_tests(tokenization_cache_test)

    # Kimi tokenizer FFI parity test (opt-in; needs a converted tokenizer.json
    # that is not vendored). OFF by default so a normal build is unaffected;
    # skips at run time unless RANVIER_KIMI_TOKENIZER_JSON and
    # RANVIER_KIMI_PARITY_FIXTURE are set. See tests/tokenizer_parity/README.md.
    option(RANVIER_BUILD_KIMI_PARITY_TEST
           "Build the gated Kimi tokenizer FFI parity test" OFF)
    if(RANVIER_BUILD_KIMI_PARITY_TEST)
        add_executable(kimi_tokenizer_parity_test
          tests/unit/kimi_tokenizer_parity_test.cpp
        )
        target_include_directories(kimi_tokenizer_parity_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(kimi_tokenizer_parity_test
          PRIVATE
          tokenizers_cpp
          rapidjson_interface
          GTest::gtest_main
        )
        gtest_discover_tests(kimi_tokenizer_parity_test)
    endif()

    # Gated llama2 / CodeLlama tokenizer FFI parity test (BACKLOG section 29).
    # Same shape as the Kimi test: OFF by default (the model's tokenizer.json
    # is not vendored); skips at run time unless RANVIER_LLAMA2_TOKENIZER_JSON
    # and RANVIER_LLAMA2_PARITY_FIXTURE are set. See tests/tokenizer_parity/README.md.
    option(RANVIER_BUILD_LLAMA2_PARITY_TEST
           "Build the gated llama2 tokenizer FFI parity test" OFF)
    if(RANVIER_BUILD_LLAMA2_PARITY_TEST)
        add_executable(llama2_tokenizer_parity_test
          tests/unit/llama2_tokenizer_parity_test.cpp
        )
        target_include_directories(llama2_tokenizer_parity_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(llama2_tokenizer_parity_test
          PRIVATE
          tokenizers_cpp
          rapidjson_interface
          GTest::gtest_main
        )
        gtest_discover_tests(llama2_tokenizer_parity_test)
    endif()

    # TokenizerThreadPool Unit Tests (Requires Seastar types for header includes)
    # Tests dedicated thread pool for non-blocking FFI offload (Rule #4, #11)
    add_executable(tokenizer_thread_pool_test
      tests/unit/tokenizer_thread_pool_test.cpp
      src/tokenizer_thread_pool.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(tokenizer_thread_pool_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(tokenizer_thread_pool_test
      PRIVATE
      Seastar::seastar
      tokenizers_cpp
      GTest::gtest_main
    )
    gtest_discover_tests(tokenizer_thread_pool_test)

    # TokenizerService Unit Tests (Requires Seastar types for semaphore, metrics)
    # Tests semaphore-gated local tokenization fallback (Backlog 21.2),
    # counter bookkeeping, configuration, and Seastar API contract assumptions.
    add_executable(tokenizer_service_test
      tests/unit/tokenizer_service_test.cpp
      src/tokenizer_service.cpp
      src/tokenizer_thread_pool.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(tokenizer_service_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(tokenizer_service_test
      PRIVATE
      Seastar::seastar
      tokenizers_cpp
      absl::flat_hash_map
      GTest::gtest_main
    )
    gtest_discover_tests(tokenizer_service_test)

    # =========================================================================
    # Shared RouterService test support object library (BACKLOG §22.5)
    # =========================================================================
    # router_service.cpp and its gossip/telemetry companions are heavy
    # translation units (Seastar + Abseil + coroutine headers, ~1-2 GB cc1plus
    # RSS each). router_service_test, cache_eviction_test, and
    # prefix_hash_index_lifecycle_test each relisted this identical 9-file set,
    # so a parallel cold build spun up three redundant cc1plus instances per
    # file and could OOM-kill the compiler on memory-constrained containers.
    # Compile the set once into an OBJECT library the three targets share.
    #
    # Scope note: application_test deliberately does NOT reuse this object
    # library even though its source list overlaps. It compiles these files
    # with a different preprocessor environment — it may define
    # RANVIER_DEBUG_METRICS, which gossip_service.cpp keys off
    # (src/gossip_service.cpp:159) — so sharing this def-free object set with it
    # would silently change application_test's build under
    # -DRANVIER_DEBUG_METRICS=ON. The three targets below never set that def
    # (nor RANVIER_NO_TELEMETRY, which none of these 9 files reference), so
    # their compilation is byte-for-byte identical in every config and safe to
    # share. Zero behavioural change intended (`/refactor` scope).
    #
    # Usage requirements are PUBLIC so they apply to this library's own
    # compilation and propagate to the linking test executables (object files +
    # transitive Seastar/Abseil/OpenSSL link deps + the src/ include path).
    add_library(router_test_support OBJECT
      src/router_service.cpp
      src/telemetry_service.cpp
      src/node_slab.cpp
      src/gossip_service.cpp
      src/gossip_protocol.cpp
      src/gossip_consensus.cpp
      src/gossip_transport.cpp
      src/crypto_offloader.cpp
      src/dtls_context.cpp
    )
    target_include_directories(router_test_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(router_test_support
      PUBLIC
      Seastar::seastar
      absl::flat_hash_map
      absl::flat_hash_set
      absl::inlined_vector
      OpenSSL::SSL
      OpenSSL::Crypto
    )

    # RouterService Integration Tests (Seastar-dependent)
    # Tests the core routing brain: route learning, TTL, backend lifecycle, draining mode.
    # Shared RouterService + GossipService compilation comes from router_test_support.
    add_executable(router_service_test
      tests/unit/router_service_test.cpp
    )
    target_link_libraries(router_service_test
      PRIVATE
      router_test_support
      GTest::gtest_main
    )
    gtest_discover_tests(router_service_test)

    # Cache Eviction Tests (Seastar-dependent — uses RouterService shard-local state)
    # Tests push-based cache eviction: prefix hash index, timestamp conflict
    # resolution, eviction logic, and metrics recording.
    add_executable(cache_eviction_test
      tests/unit/cache_eviction_test.cpp
    )
    target_link_libraries(cache_eviction_test
      PRIVATE
      router_test_support
      GTest::gtest_main
    )
    gtest_discover_tests(cache_eviction_test)

    # Prefix Hash Index Lifecycle Tests (Seastar-dependent — RouterService shard-local state)
    # Pins invariants R1 (index pruned via the TTL-cycle rebuild; native-fresh
    # entries preserved) and R2 (learn-path index inserts hash at the route's
    # effective boundary).
    add_executable(prefix_hash_index_lifecycle_test
      tests/unit/prefix_hash_index_lifecycle_test.cpp
    )
    target_link_libraries(prefix_hash_index_lifecycle_test
      PRIVATE
      router_test_support
      GTest::gtest_main
    )
    gtest_discover_tests(prefix_hash_index_lifecycle_test)

    # AsyncPersistence Concurrency Stress Tests (Requires Seastar types)
    # Tests concurrent enqueue from multiple threads, backpressure enforcement,
    # queue depth accounting, and ClearAll under contention
    add_executable(async_persistence_concurrency_test
      tests/unit/async_persistence_concurrency_test.cpp
      src/async_persistence.cpp
      src/sqlite_persistence.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(async_persistence_concurrency_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
      ${SQLITE3_INCLUDE_DIRS}
    )
    target_link_libraries(async_persistence_concurrency_test
      PRIVATE
      Seastar::seastar
      ${SQLITE3_LIBRARIES}
      GTest::gtest_main
      GTest::gmock
    )
    gtest_discover_tests(async_persistence_concurrency_test)

    # TokenizerThreadPool Concurrency Stress Tests (Requires Seastar types)
    # Tests concurrent SPSC queue submit and stat reads, config accessor thread safety,
    # and queue boundary behavior under contention
    add_executable(tokenizer_thread_pool_concurrency_test
      tests/unit/tokenizer_thread_pool_concurrency_test.cpp
      src/tokenizer_thread_pool.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(tokenizer_thread_pool_concurrency_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(tokenizer_thread_pool_concurrency_test
      PRIVATE
      Seastar::seastar
      tokenizers_cpp
      GTest::gtest_main
    )
    gtest_discover_tests(tokenizer_thread_pool_concurrency_test)

    # Seastar Contract Test: Cross-Shard Exception Propagation
    # Boots a 2-shard reactor, throws std::bad_alloc inside a lambda passed
    # to seastar::smp::submit_to, and prints whether the initiating shard
    # observes the exception in its original type (caught as bad_alloc) or
    # repackaged into a different std::exception subclass (e.g.
    # seastar::broken_promise). The test always passes once the reactor
    # preconditions hold; the printed "[result] …" line is the artefact.
    #
    # Unlike the other Seastar-linked tests in this directory this one
    # actually starts the reactor, so it provides its own main() and does
    # NOT link GTest::gtest_main.
    add_executable(cross_shard_exception_propagation_test
      tests/unit/cross_shard_exception_propagation_test.cpp
    )
    target_include_directories(cross_shard_exception_propagation_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(cross_shard_exception_propagation_test
      PRIVATE
      Seastar::seastar
      GTest::gtest
    )
    gtest_discover_tests(cross_shard_exception_propagation_test)

    # Worker Affinity End-to-End Test
    # Boots a 2-shard reactor, runs the full snapshot → init → pin
    # pipeline, then reads pthread_getaffinity_np back on a real worker
    # thread to verify the kernel honoured the pin. Asserts the success-
    # path invariant (worker landed on a single non-reactor CPU) on hosts
    # with at least one non-reactor core; gracefully skips that assertion
    # on tight-fit CI runners (M=0 fallback path).
    #
    # Like cross_shard_exception_propagation_test this provides its own
    # main() and does NOT link GTest::gtest_main.
    add_executable(worker_affinity_test
      tests/unit/worker_affinity_test.cpp
      src/worker_affinity.cpp
    )
    target_include_directories(worker_affinity_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(worker_affinity_test
      PRIVATE
      Seastar::seastar
      GTest::gtest
    )
    gtest_discover_tests(worker_affinity_test)

    # Socket Deadline and Connection Close Test (BACKLOG section 31)
    # Boots a 1-shard reactor and times out reads and writes on a loopback peer
    # that stalls, destroying the connection each time. Its value is highest under
    # `make sanitize-test`. Like the two tests above it provides its own main()
    # and does NOT link GTest::gtest_main.
    add_executable(deadline_io_test
      tests/unit/deadline_io_test.cpp
    )
    target_include_directories(deadline_io_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(deadline_io_test
      PRIVATE
      Seastar::seastar
      absl::flat_hash_map
      GTest::gtest
    )
    gtest_discover_tests(deadline_io_test)

    # Client Stall Timeout Test (BACKLOG section 31)
    # Boots a 1-shard reactor and sends replies to loopback clients that stop
    # reading, read slowly or stay idle. Provides its own main(), like
    # deadline_io_test.
    add_executable(client_stall_timeout_test
      tests/unit/client_stall_timeout_test.cpp
      src/client_stall_timeout.cpp
    )
    target_include_directories(client_stall_timeout_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(client_stall_timeout_test
      PRIVATE
      Seastar::seastar
      GTest::gtest
    )
    gtest_discover_tests(client_stall_timeout_test)

    # API Listener Test (BACKLOG section 31)
    # Boots a 2-shard reactor and sends HTTP and HTTPS requests to a Seastar HTTP
    # server: every shard answers, and clients that stop reading or disconnect are
    # recognised. Provides its own main(), like deadline_io_test.
    add_executable(api_listener_test
      tests/unit/api_listener_test.cpp
      src/api_listener.cpp
      src/client_stall_timeout.cpp
    )
    target_include_directories(api_listener_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(api_listener_test
      PRIVATE
      Seastar::seastar
      OpenSSL::SSL
      OpenSSL::Crypto
      GTest::gtest
    )
    gtest_discover_tests(api_listener_test)
endif()

# Aggregate target that depends on every *_test executable. Lets CI build only
# the unit-test binaries (`ninja unit_tests`) instead of the default `all`,
# which would also pull in unused upstream targets like
# `opentelemetry_otlp_recordable` that are not deps of `ranvier_server` and
# may fail to compile due to upstream version skew.
get_property(_ranvier_all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
add_custom_target(unit_tests)
foreach(_t ${_ranvier_all_targets})
  if(_t MATCHES "_test$")
    add_dependencies(unit_tests ${_t})
  endif()
endforeach()

# =============================================================================
# Sanitizer Build (opt-in)
# =============================================================================
# Builds the unit-test executables with ASan + UBSan for the empirical sweep
# requested in BACKLOG §18 — catches the integer-overflow / cast findings
# (H2, H9) and any heap UAF along the request path with no harness work.
# Disabled by default: sanitisers slow tests several-fold and require clang
# to pick up the matching compiler-rt runtime that Dockerfile.sanitize ships.
#
# Each *_test target compiles its production source files in-tree (see e.g.
# radix_tree_test pulling in src/node_slab.cpp), so applying the flags to
# the test target is sufficient to instrument every translation unit the
# test exercises. The one exception is the router_test_support OBJECT library
# (BACKLOG §22.5): its production TUs are compiled once and shared by three
# router tests, so its name does not match the `_test$` filter below and it
# would otherwise escape instrumentation. The loop instruments it explicitly.
option(RANVIER_BUILD_SANITIZED "Build unit tests with ASan + UBSan (requires clang)" OFF)

if(RANVIER_BUILD_SANITIZED)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR
            "RANVIER_BUILD_SANITIZED=ON requires clang/clang++; got "
            "${CMAKE_CXX_COMPILER_ID}. Re-run cmake with "
            "-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++.")
    endif()

    # UBSan policy: vendored libraries (RapidJSON, Abseil, ...) contain
    # several UBSan-noisy idioms that aren't real bugs but that the
    # compiler can't distinguish from a genuine finding. We rely on
    # runtime suppressions in `tests/fuzz/ubsan-suppressions.txt` to
    # filter the noise, and on `halt_on_error=1` in `UBSAN_OPTIONS`
    # (set by `make sanitize-test` and the `sanitizer-tests.yml` job)
    # to abort on every unsuppressed finding.
    #
    # We intentionally do NOT pass `-fno-sanitize-recover=undefined`:
    # that flag makes the compiler emit `__ubsan_handle_*_abort`
    # variants which unconditionally `abort()` without consulting the
    # runtime suppression list, so any vendored-library noise becomes
    # un-suppressible and masks the real findings underneath. With the
    # recoverable handlers, suppressions fire as intended and
    # `halt_on_error=1` provides the abort-on-first-real-finding
    # behaviour that the no-recover flag was meant to belt-and-suspender.
    # Trade-off: running a sanitised test binary directly without
    # `UBSAN_OPTIONS=halt_on_error=1` will print but not abort on real
    # findings — every supported entry point (`make sanitize-test`,
    # `sanitizer-tests.yml`) sets the env var, so this only bites
    # ad-hoc invocations of the raw binary.
    set(_san_flags
        -fsanitize=address,undefined
        -fno-omit-frame-pointer)

    # Clang before 19 does not define __GCC_DESTRUCTIVE_SIZE, and libstdc++ then
    # leaves out std::hardware_destructive_interference_size, which
    # seastar/core/cacheline.hh needs: no test that includes it compiles. Take
    # the values from g++, which built Seastar, so that cache-line-aligned types
    # keep the library's layout (the value depends on the architecture).
    set(_san_defs "")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
        execute_process(
            COMMAND g++ -x c++ -dM -E /dev/null
            RESULT_VARIABLE _gcc_rc
            OUTPUT_VARIABLE _gcc_macros)
        if(NOT _gcc_rc EQUAL 0)
            message(FATAL_ERROR "RANVIER_BUILD_SANITIZED: cannot run g++ to read "
                "the cache-line sizes Seastar was built with (${_gcc_rc})")
        endif()
        foreach(_macro __GCC_DESTRUCTIVE_SIZE __GCC_CONSTRUCTIVE_SIZE)
            if(_gcc_macros MATCHES "#define ${_macro} ([0-9]+)")
                list(APPEND _san_defs "${_macro}=${CMAKE_MATCH_1}")
            else()
                message(FATAL_ERROR "RANVIER_BUILD_SANITIZED: g++ does not define ${_macro}")
            endif()
        endforeach()
    endif()

    # _ranvier_all_targets was captured above for the unit_tests aggregate
    # and lists every directly-defined target at that point — including all
    # *_test executables and the router_test_support OBJECT library. Fuzz
    # harnesses are added later and are excluded by construction (they bring
    # their own -fsanitize=fuzzer,address,undefined).
    #
    # router_test_support is matched explicitly: its shared production TUs
    # (router_service.cpp et al.) must be instrumented so the three router
    # tests that link it don't run uninstrumented core routing/gossip code.
    foreach(_t ${_ranvier_all_targets})
        if(_t MATCHES "_test$" OR _t STREQUAL "router_test_support")
            target_compile_definitions(${_t} PRIVATE ${_san_defs})
            target_compile_options(${_t} PRIVATE ${_san_flags})
            target_link_options(${_t} PRIVATE ${_san_flags})
        endif()
    endforeach()
endif()

# =============================================================================
# Fuzz Harnesses (opt-in)
# =============================================================================
# libFuzzer-based harnesses for boundaries identified in the request-lifecycle
# crash-risk audit. Disabled by default — they require clang and add
# -fsanitize=fuzzer,address,undefined to the harness binaries only. See
# tests/fuzz/README.md for usage.
option(RANVIER_BUILD_FUZZERS "Build libFuzzer harnesses (requires clang)" OFF)

if(RANVIER_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR
            "RANVIER_BUILD_FUZZERS=ON requires clang/clang++; got "
            "${CMAKE_CXX_COMPILER_ID}. Re-run cmake with "
            "-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++.")
    endif()

    set(_fuzz_flags -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)

    # RadixTree fuzzer (pure C++, no Seastar)
    add_executable(radix_tree_fuzz
      tests/fuzz/radix_tree_fuzz.cpp
      src/node_slab.cpp
    )
    target_include_directories(radix_tree_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(radix_tree_fuzz
      PRIVATE
      absl::inlined_vector
    )
    # Skip the DumpNode machinery (self-referential vector that Clang +
    # libstdc++ rejects but GCC + libstdc++ accepts). The fuzz harness only
    # exercises insert/lookup, never dump.
    target_compile_definitions(radix_tree_fuzz PRIVATE RANVIER_FUZZING)
    target_compile_options(radix_tree_fuzz PRIVATE ${_fuzz_flags})
    target_link_options(radix_tree_fuzz PRIVATE ${_fuzz_flags})

    # KV-event decoder fuzzer (pure C++, types.hpp only — no Seastar, no ZMQ).
    # Drives arbitrary msgpack at decode_kv_event_batch(), the widest-exposure
    # untrusted-input surface (vLLM KV-event stream over ZMQ). UBSan is
    # load-bearing here: finding A1 (float→uint64 timestamp cast) is UB the
    # sanitizer catches, not a logic error.
    add_executable(kv_event_decoder_fuzz
      tests/fuzz/kv_event_decoder_fuzz.cpp
    )
    target_include_directories(kv_event_decoder_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(kv_event_decoder_fuzz PRIVATE ${_fuzz_flags})
    target_link_options(kv_event_decoder_fuzz PRIVATE ${_fuzz_flags})

    # RequestRewriter fuzzer (pure C++, RapidJSON only)
    add_executable(request_rewriter_fuzz
      tests/fuzz/request_rewriter_fuzz.cpp
    )
    target_include_directories(request_rewriter_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(request_rewriter_fuzz
      PRIVATE
      rapidjson_interface
    )
    target_compile_options(request_rewriter_fuzz PRIVATE ${_fuzz_flags})
    target_link_options(request_rewriter_fuzz PRIVATE ${_fuzz_flags})

    # StreamParser fuzzer (requires Seastar types)
    if(Seastar_FOUND)
        add_executable(stream_parser_fuzz
          tests/fuzz/stream_parser_fuzz.cpp
          src/stream_parser.cpp
        )
        target_include_directories(stream_parser_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(stream_parser_fuzz
          PRIVATE
          Seastar::seastar
          absl::flat_hash_map
        )
        # Seastar's cacheline.hh uses std::hardware_destructive_interference_size,
        # which libstdc++ only defines when __GCC_DESTRUCTIVE_SIZE is set. GCC
        # predefines that macro; clang (which the fuzz build requires for
        # libFuzzer) does not, so the Seastar-linked harness fails to compile
        # under clang with "no member named hardware_destructive_interference_size
        # in namespace std". Supply the values GCC would on the x86_64 CI runner
        # (64-byte cache line) so libstdc++ exposes the constant. The pure-C++
        # harnesses above don't pull in Seastar headers, so they're unaffected.
        target_compile_options(stream_parser_fuzz PRIVATE
          ${_fuzz_flags}
          -D__GCC_DESTRUCTIVE_SIZE=64
          -D__GCC_CONSTRUCTIVE_SIZE=64
        )
        target_link_options(stream_parser_fuzz PRIVATE ${_fuzz_flags})
    else()
        message(STATUS "Seastar not found — skipping stream_parser_fuzz")
    endif()

    add_custom_target(fuzz_harnesses
      DEPENDS radix_tree_fuzz request_rewriter_fuzz kv_event_decoder_fuzz)
    if(Seastar_FOUND)
        add_dependencies(fuzz_harnesses stream_parser_fuzz)
    endif()
endif()
