cmake_minimum_required(VERSION 3.24)

# Guard older transitive FetchContent subprojects under CMake 4.x.
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

project(llgss
    VERSION 0.1.0
    DESCRIPTION "Low-Latency Game Streaming Service (C++20 WebRTC host daemon)"
    LANGUAGES CXX
)

# ------------------------------------------------------------------------------
# Language & global compiler settings
# ------------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8 /Zc:__cplusplus /permissive-)
endif()

# ------------------------------------------------------------------------------
# Options
# ------------------------------------------------------------------------------
option(LLGSS_BUILD_TESTS "Build LLGSS GoogleTest suites" ON)
option(LLGSS_BUILD_SPIKES "Build standalone validation spikes" ON)
option(LLGSS_ENABLE_SYNTHETIC_MODE "Enable --synthetic test streaming mode in llgss daemon" ON)
option(LLGSS_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(LLGSS_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(LLGSS_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

if(LLGSS_ENABLE_TSAN AND (LLGSS_ENABLE_ASAN OR LLGSS_ENABLE_UBSAN))
    message(FATAL_ERROR "TSan cannot be combined with ASan or UBSan")
endif()

# ------------------------------------------------------------------------------
# Sanitizers (applied to LLGSS targets; keep clean separation from third-party)
# ------------------------------------------------------------------------------
add_library(llgss_warnings INTERFACE)
add_library(llgss_sanitizers INTERFACE)

if(MSVC)
    target_compile_options(llgss_warnings INTERFACE /W4)
else()
    target_compile_options(llgss_warnings INTERFACE -Wall -Wextra -Wpedantic)
endif()

set(_llgss_san_flags "")
if(LLGSS_ENABLE_ASAN)
    list(APPEND _llgss_san_flags -fsanitize=address -fno-omit-frame-pointer)
endif()
if(LLGSS_ENABLE_UBSAN)
    list(APPEND _llgss_san_flags -fsanitize=undefined -fno-omit-frame-pointer)
endif()
if(LLGSS_ENABLE_TSAN)
    list(APPEND _llgss_san_flags -fsanitize=thread -fno-omit-frame-pointer)
endif()

if(_llgss_san_flags AND NOT MSVC)
    # Apply to LLGSS targets cleanly; pass linker flags so sanitizer runtimes link.
    target_compile_options(llgss_sanitizers INTERFACE ${_llgss_san_flags})
    target_link_options(llgss_sanitizers INTERFACE ${_llgss_san_flags})
    # Also instrument FetchContent targets under TSan/ASan so cross-boundary std::mutex/allocs stay clean.
    add_compile_options(${_llgss_san_flags})
    add_link_options(${_llgss_san_flags})
endif()

# ------------------------------------------------------------------------------
# Dependencies: FetchContent (libdatachannel, GoogleTest)
# ------------------------------------------------------------------------------
include(FetchContent)

# libdatachannel (WebRTC UDP/SRTP + WebSocket stack, no monolithic libwebrtc)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(NO_MEDIA OFF CACHE BOOL "" FORCE)
set(NO_WEBSOCKET OFF CACHE BOOL "" FORCE)
set(USE_GNUTLS OFF CACHE BOOL "" FORCE)
set(USE_NICE OFF CACHE BOOL "" FORCE)
set(PREFER_SYSTEM_LIB OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG v0.25.0
    GIT_SHALLOW TRUE
    GIT_SUBMODULES_RECURSE TRUE
)
FetchContent_MakeAvailable(libdatachannel)

if(LLGSS_BUILD_TESTS)
    include(CTest)
    enable_testing()

    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK ON CACHE BOOL "" FORCE)

    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.18.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(googletest)
    include(GoogleTest)
endif()

# ------------------------------------------------------------------------------
# Dependencies: FFmpeg, Opus, OpenSSL, PipeWire (pkg-config / dynamic-load safe)
# Never hard-link libcuda or libnvidia-encode anywhere in LLGSS.
# ------------------------------------------------------------------------------
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

add_library(llgss_ffmpeg INTERFACE)
add_library(llgss_opus INTERFACE)
add_library(llgss_pipewire_headers INTERFACE)

if(NOT WIN32)
    find_package(PkgConfig REQUIRED)

    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
        libavcodec
        libavutil
        libswscale
        libswresample
    )
    target_link_libraries(llgss_ffmpeg INTERFACE PkgConfig::FFMPEG)

    pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)
    target_link_libraries(llgss_opus INTERFACE PkgConfig::OPUS)

    # PipeWire is exposed as headers-only here; platform adapters load dynamically
    # or link strictly inside src/platform/linux/ (never leaking into src/core/).
    pkg_check_modules(PIPEWIRE QUIET libpipewire-0.3 libspa-0.2)
    if(PIPEWIRE_FOUND)
        target_include_directories(llgss_pipewire_headers SYSTEM INTERFACE ${PIPEWIRE_INCLUDE_DIRS})
        target_compile_definitions(llgss_pipewire_headers INTERFACE LLGSS_HAS_PIPEWIRE=1)
    else()
        target_compile_definitions(llgss_pipewire_headers INTERFACE LLGSS_HAS_PIPEWIRE=0)
    endif()
else()
    # Windows discovery via FFMPEG_ROOT / OPUS_ROOT / pkg-config (e.g. vcpkg).
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET libavcodec libavutil libswscale libswresample)
        pkg_check_modules(OPUS QUIET IMPORTED_TARGET opus)
    endif()

    if(TARGET PkgConfig::FFMPEG)
        target_link_libraries(llgss_ffmpeg INTERFACE PkgConfig::FFMPEG)
    else()
        find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS "$ENV{FFMPEG_ROOT}/include" "${FFMPEG_ROOT}/include")
        find_library(AVCODEC_LIB NAMES avcodec HINTS "$ENV{FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/lib")
        find_library(AVUTIL_LIB NAMES avutil HINTS "$ENV{FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/lib")
        find_library(SWSCALE_LIB NAMES swscale HINTS "$ENV{FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/lib")
        find_library(SWRESAMPLE_LIB NAMES swresample HINTS "$ENV{FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/lib")
        if(NOT FFMPEG_INCLUDE_DIR OR NOT AVCODEC_LIB OR NOT AVUTIL_LIB)
            message(FATAL_ERROR "FFmpeg libraries not found. Set FFMPEG_ROOT or install via vcpkg.")
        endif()
        target_include_directories(llgss_ffmpeg SYSTEM INTERFACE ${FFMPEG_INCLUDE_DIR})
        target_link_libraries(llgss_ffmpeg INTERFACE ${AVCODEC_LIB} ${AVUTIL_LIB} ${SWSCALE_LIB} ${SWRESAMPLE_LIB})
    endif()

    if(TARGET PkgConfig::OPUS)
        target_link_libraries(llgss_opus INTERFACE PkgConfig::OPUS)
    else()
        find_path(OPUS_INCLUDE_DIR opus/opus.h HINTS "$ENV{OPUS_ROOT}/include" "${OPUS_ROOT}/include")
        find_library(OPUS_LIB NAMES opus HINTS "$ENV{OPUS_ROOT}/lib" "${OPUS_ROOT}/lib")
        if(NOT OPUS_INCLUDE_DIR OR NOT OPUS_LIB)
            message(FATAL_ERROR "libopus not found. Set OPUS_ROOT or install via vcpkg.")
        endif()
        target_include_directories(llgss_opus SYSTEM INTERFACE ${OPUS_INCLUDE_DIR})
        target_link_libraries(llgss_opus INTERFACE ${OPUS_LIB})
    endif()
endif()

# Shared dependency bundle for LLGSS daemon and smoke tests.
add_library(llgss_media_deps INTERFACE)
target_link_libraries(llgss_media_deps INTERFACE
    LibDataChannel::LibDataChannel
    llgss_ffmpeg
    llgss_opus
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

# ------------------------------------------------------------------------------
# Phase 1 shared platform-agnostic core library
# ------------------------------------------------------------------------------
add_library(llgss_core STATIC
    src/core/latency_histogram.cpp
    src/core/telemetry.cpp
    src/core/bitrate_controller.cpp
    src/core/pipeline_coordinator.cpp
)
target_include_directories(llgss_core
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(llgss_core
    PUBLIC Threads::Threads
    PRIVATE llgss_warnings llgss_sanitizers
)

# ------------------------------------------------------------------------------
# Phase 2 platform-agnostic encoding engine & runtime GPU prober
# ------------------------------------------------------------------------------
add_library(llgss_codec STATIC
    src/codec/h264_annexb.cpp
    src/codec/encoder_config.cpp
    src/codec/hardware_prober.cpp
    src/codec/ffmpeg_video_encoder.cpp
    src/codec/opus_audio_encoder.cpp
)
target_include_directories(llgss_codec
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(llgss_codec
    PUBLIC llgss_core
    PRIVATE llgss_ffmpeg llgss_opus llgss_warnings llgss_sanitizers
)

# ------------------------------------------------------------------------------
# Phase 3 platform-agnostic WebRTC transport & signaling server
# ------------------------------------------------------------------------------
add_library(llgss_net STATIC
    src/net/sdp_profile.cpp
    src/net/signaling_protocol.cpp
    src/net/http_static.cpp
    src/net/tls_cert.cpp
    src/net/webrtc_transport.cpp
    src/net/signaling_server.cpp
)
target_include_directories(llgss_net
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(llgss_net
    PUBLIC
        llgss_core
        llgss_codec
        LibDataChannel::LibDataChannel
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    PRIVATE
        llgss_warnings
        llgss_sanitizers
)
if(WIN32)
    target_link_libraries(llgss_net PUBLIC ws2_32)
endif()

# ------------------------------------------------------------------------------
# Headless synthetic test fakes (shared by test suites and optional daemon mode)
# ------------------------------------------------------------------------------
if(LLGSS_BUILD_TESTS OR LLGSS_ENABLE_SYNTHETIC_MODE)
    add_library(llgss_test_fakes STATIC
        tests/fakes/synthetic_video_capture.cpp
        tests/fakes/synthetic_audio_capture.cpp
    )
    target_include_directories(llgss_test_fakes
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(llgss_test_fakes
        PUBLIC llgss_core
        PRIVATE llgss_warnings llgss_sanitizers
    )
endif()

# ------------------------------------------------------------------------------
# Phase 4 Linux capture adapter (strictly gated to Linux)
# ------------------------------------------------------------------------------
set(LLGSS_HAS_LINUX_CAPTURE OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    pkg_check_modules(LLGSS_PIPEWIRE REQUIRED libpipewire-0.3 libspa-0.2)
    pkg_check_modules(LLGSS_LIBSYSTEMD REQUIRED libsystemd)
    pkg_check_modules(LLGSS_LIBDRM REQUIRED libdrm)

    add_library(llgss_platform_linux STATIC
        src/platform/linux/spa_format_parser.cpp
        src/platform/linux/portal_token_store.cpp
        src/platform/linux/dmabuf_fallback.cpp
        src/platform/linux/xdg_portal_session.cpp
        src/platform/linux/pipewire_video_capture.cpp
        src/platform/linux/pipewire_audio_capture.cpp
    )
    target_include_directories(llgss_platform_linux
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_include_directories(llgss_platform_linux SYSTEM PRIVATE
        ${LLGSS_PIPEWIRE_INCLUDE_DIRS}
        ${LLGSS_LIBSYSTEMD_INCLUDE_DIRS}
        ${LLGSS_LIBDRM_INCLUDE_DIRS}
    )
    target_compile_definitions(llgss_platform_linux PRIVATE
        LLGSS_HAS_LINUX_CAPTURE=1
    )
    target_link_libraries(llgss_platform_linux
        PUBLIC
            llgss_core
            llgss_codec
        PRIVATE
            ${LLGSS_PIPEWIRE_LIBRARIES}
            ${LLGSS_LIBSYSTEMD_LIBRARIES}
            ${LLGSS_LIBDRM_LIBRARIES}
            llgss_warnings
            llgss_sanitizers
    )
    target_link_directories(llgss_platform_linux PRIVATE
        ${LLGSS_PIPEWIRE_LIBRARY_DIRS}
        ${LLGSS_LIBSYSTEMD_LIBRARY_DIRS}
        ${LLGSS_LIBDRM_LIBRARY_DIRS}
    )
    set(LLGSS_HAS_LINUX_CAPTURE ON)
endif()

# ------------------------------------------------------------------------------
# Daemon executable (Phase 3 synthetic + Phase 4 live Linux WebRTC streaming)
# ------------------------------------------------------------------------------
add_executable(llgss src/main.cpp)
target_compile_definitions(llgss PRIVATE
    LLGSS_DEFAULT_WEB_DIR="web"
    LLGSS_ENABLE_SYNTHETIC_MODE=$<IF:$<BOOL:${LLGSS_ENABLE_SYNTHETIC_MODE}>,1,0>
    LLGSS_HAS_LINUX_CAPTURE=$<IF:$<BOOL:${LLGSS_HAS_LINUX_CAPTURE}>,1,0>
)
target_link_libraries(llgss PRIVATE
    llgss_core
    llgss_codec
    llgss_net
    llgss_warnings
    llgss_sanitizers
)
if(LLGSS_ENABLE_SYNTHETIC_MODE)
    target_link_libraries(llgss PRIVATE llgss_test_fakes)
endif()
if(LLGSS_HAS_LINUX_CAPTURE)
    target_link_libraries(llgss PRIVATE llgss_platform_linux)
endif()

# ------------------------------------------------------------------------------
# Phase 0 standalone LG webOS WebRTC validation spike
# ------------------------------------------------------------------------------
if(LLGSS_BUILD_SPIKES AND NOT WIN32)
    add_subdirectory(spikes/webos_webrtc_probe)
endif()

# ------------------------------------------------------------------------------
# Tests
# ------------------------------------------------------------------------------
if(LLGSS_BUILD_TESTS)
    add_executable(llgss_smoke_tests tests/unit/test_phase0_smoke.cpp)
    target_link_libraries(llgss_smoke_tests PRIVATE
        llgss_media_deps
        llgss_warnings
        llgss_sanitizers
        GTest::gtest_main
    )
    gtest_discover_tests(llgss_smoke_tests
        PROPERTIES LABELS "unit;sanitizer"
    )

    add_executable(llgss_core_tests
        tests/unit/test_spsc_ring_buffer.cpp
        tests/unit/test_pipeline_coordinator.cpp
        tests/unit/test_synthetic_fakes.cpp
        tests/unit/test_network_config.cpp
        tests/unit/test_latency_histogram.cpp
        tests/unit/test_bitrate_controller.cpp
        tests/unit/test_telemetry.cpp
    )
    target_link_libraries(llgss_core_tests PRIVATE
        llgss_core
        llgss_test_fakes
        llgss_warnings
        llgss_sanitizers
        GTest::gtest_main
    )
    gtest_discover_tests(llgss_core_tests
        PROPERTIES LABELS "unit;sanitizer"
    )

    add_executable(llgss_codec_unit_tests
        tests/unit/test_h264_annexb.cpp
        tests/unit/test_encoder_config_and_prober.cpp
        tests/unit/test_opus_audio_encoder.cpp
    )
    target_link_libraries(llgss_codec_unit_tests PRIVATE
        llgss_codec
        llgss_warnings
        llgss_sanitizers
        GTest::gtest_main
    )
    gtest_discover_tests(llgss_codec_unit_tests
        PROPERTIES LABELS "unit;sanitizer"
    )

    add_executable(llgss_codec_integration_tests
        tests/integration/test_codec_integration.cpp
    )
    target_link_libraries(llgss_codec_integration_tests PRIVATE
        llgss_codec
        llgss_test_fakes
        llgss_ffmpeg
        llgss_opus
        llgss_warnings
        llgss_sanitizers
        GTest::gtest_main
    )
    gtest_discover_tests(llgss_codec_integration_tests
        PROPERTIES LABELS "integration;sanitizer"
    )

    add_executable(llgss_codec_hil_tests
        tests/integration/test_codec_hil.cpp
    )
    target_link_libraries(llgss_codec_hil_tests PRIVATE
        llgss_codec
        llgss_test_fakes
        llgss_warnings
        llgss_sanitizers
        GTest::gtest_main
    )
    gtest_discover_tests(llgss_codec_hil_tests
        PROPERTIES LABELS "hil"
    )

    add_executable(llgss_net_unit_tests
        tests/unit/test_rtp_timestamp.cpp
        tests/unit/test_signaling_protocol.cpp
        tests/unit/test_http_static.cpp
        tests/unit/test_webrtc_config_and_sdp.cpp
    )
    target_link_libraries(llgss_net_unit_tests PRIVATE
        llgss_net
        llgss_warnings
        llgss_sanitizers
        GTest::gtest_main
    )
    gtest_discover_tests(llgss_net_unit_tests
        PROPERTIES LABELS "unit;sanitizer"
    )

    add_executable(llgss_net_integration_tests
        tests/integration/test_webrtc_loopback.cpp
        tests/integration/test_phase5_fault_injection.cpp
    )
    target_link_libraries(llgss_net_integration_tests PRIVATE
        llgss_net
        llgss_test_fakes
        llgss_warnings
        llgss_sanitizers
        GTest::gtest_main
    )
    gtest_discover_tests(llgss_net_integration_tests
        PROPERTIES LABELS "integration;sanitizer"
    )

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        if(LLGSS_HAS_LINUX_CAPTURE)
            add_executable(llgss_linux_unit_tests
                tests/unit/test_spa_format_parser.cpp
                tests/unit/test_portal_token_store.cpp
                tests/unit/test_dmabuf_fallback.cpp
                tests/unit/test_linux_capture_raii.cpp
            )
            target_include_directories(llgss_linux_unit_tests SYSTEM PRIVATE
                ${LLGSS_PIPEWIRE_INCLUDE_DIRS}
                ${LLGSS_LIBDRM_INCLUDE_DIRS}
            )
            target_link_libraries(llgss_linux_unit_tests PRIVATE
                llgss_platform_linux
                llgss_warnings
                llgss_sanitizers
                GTest::gtest_main
            )
            gtest_discover_tests(llgss_linux_unit_tests
                PROPERTIES LABELS "unit;sanitizer"
            )

            add_executable(llgss_linux_integration_tests
                tests/integration/test_pipewire_audio_loopback.cpp
            )
            target_link_libraries(llgss_linux_integration_tests PRIVATE
                llgss_platform_linux
                llgss_warnings
                llgss_sanitizers
            )
            add_test(
                NAME llgss_pipewire_audio_loopback
                COMMAND $<TARGET_FILE:llgss_linux_integration_tests>
            )
            set_tests_properties(llgss_pipewire_audio_loopback PROPERTIES
                LABELS "integration;sanitizer"
                SKIP_RETURN_CODE 77
                TIMEOUT 30
            )

            add_executable(llgss_linux_hil_tests
                tests/integration/test_linux_capture_hil.cpp
            )
            target_link_libraries(llgss_linux_hil_tests PRIVATE
                llgss_platform_linux
                llgss_warnings
                llgss_sanitizers
            )
            add_test(
                NAME llgss_linux_capture_hil
                COMMAND $<TARGET_FILE:llgss_linux_hil_tests>
            )
            set_tests_properties(llgss_linux_capture_hil PROPERTIES
                LABELS "hil"
                SKIP_RETURN_CODE 77
                TIMEOUT 120
            )
        endif()

        find_program(READELF_EXECUTABLE readelf)
        if(READELF_EXECUTABLE)
            add_test(
                NAME llgss_linkage_audit
                COMMAND ${CMAKE_COMMAND}
                    -DREADELF=${READELF_EXECUTABLE}
                    -DBINARY=$<TARGET_FILE:llgss>
                    -P ${CMAKE_SOURCE_DIR}/cmake/CheckNoProprietaryLinkage.cmake
            )
            set_tests_properties(llgss_linkage_audit PROPERTIES LABELS "unit")

            add_test(
                NAME llgss_codec_linkage_audit
                COMMAND ${CMAKE_COMMAND}
                    -DREADELF=${READELF_EXECUTABLE}
                    -DBINARY=$<TARGET_FILE:llgss_codec_integration_tests>
                    -P ${CMAKE_SOURCE_DIR}/cmake/CheckNoProprietaryLinkage.cmake
            )
            set_tests_properties(llgss_codec_linkage_audit PROPERTIES LABELS "unit")

            add_test(
                NAME llgss_net_linkage_audit
                COMMAND ${CMAKE_COMMAND}
                    -DREADELF=${READELF_EXECUTABLE}
                    -DBINARY=$<TARGET_FILE:llgss_net_integration_tests>
                    -P ${CMAKE_SOURCE_DIR}/cmake/CheckNoProprietaryLinkage.cmake
            )
            set_tests_properties(llgss_net_linkage_audit PROPERTIES LABELS "unit")

            if(TARGET llgss_linux_integration_tests)
                add_test(
                    NAME llgss_linux_linkage_audit
                    COMMAND ${CMAKE_COMMAND}
                        -DREADELF=${READELF_EXECUTABLE}
                        -DBINARY=$<TARGET_FILE:llgss_linux_integration_tests>
                        -P ${CMAKE_SOURCE_DIR}/cmake/CheckNoProprietaryLinkage.cmake
                )
                set_tests_properties(llgss_linux_linkage_audit PROPERTIES LABELS "unit")
            endif()
        endif()

        find_program(PYTHON3_EXECUTABLE python3)
        if(PYTHON3_EXECUTABLE)
            add_test(
                NAME llgss_e2e_webrtc
                COMMAND ${PYTHON3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tests/e2e/test_webrtc_e2e.py
                    --binary $<TARGET_FILE:llgss>
                    --web-dir ${CMAKE_SOURCE_DIR}/web
            )
            set_tests_properties(llgss_e2e_webrtc PROPERTIES
                LABELS "e2e"
                SKIP_RETURN_CODE 77
                TIMEOUT 60
            )

            add_test(
                NAME llgss_e2e_latency_smoke
                COMMAND ${PYTHON3_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tests/e2e/benchmark_latency.py
                    --binary $<TARGET_FILE:llgss>
                    --web-dir ${CMAKE_SOURCE_DIR}/web
                    --no-browser
                    --duration-sec 5
                    --interval-sec 1
                    --warmup-sec 1
            )
            set_tests_properties(llgss_e2e_latency_smoke PROPERTIES
                LABELS "e2e"
                SKIP_RETURN_CODE 77
                TIMEOUT 30
            )
        endif()
    endif()
endif()
