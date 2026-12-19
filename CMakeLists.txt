# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
cmake_minimum_required(VERSION 3.21)
project(FilmkornDecoder LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Header-only Boost.Multiprecision and Hash2. A release include tree is
# sufficient on CI, with no platform-specific binary package or installation.
find_path(FILMKORN_BOOST_INCLUDE_DIR boost/hash2/sha2.hpp
    HINTS ENV BOOST_ROOT PATH_SUFFIXES include REQUIRED)

# Seed the new option from the old cache entry when reusing an existing build.
set(FILMKORN_OFX_SDK "${CINEPRINT_OFX_SDK}" CACHE PATH "Resolve Developer/OpenFX directory for the OFX bundles")
if(MSVC)
    add_compile_options(/fp:strict /utf-8)
    if(FILMKORN_OFX_SDK)
        # A tester can load the bundle without installing the Visual C++ runtime.
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-fno-fast-math -ffp-contract=off)
endif()

add_library(filmkorn_core STATIC
    src/core/scanner_signal.cpp
    src/core/flat_field.cpp
    src/core/negative.cpp
    src/core/inverse_limit.cpp
    src/core/precision.cpp
)
target_include_directories(filmkorn_core SYSTEM PRIVATE "${FILMKORN_BOOST_INCLUDE_DIR}")
target_include_directories(filmkorn_core PUBLIC src/core)

add_library(filmkorn_flat_profile STATIC src/profile/flat_profile.cpp)
target_include_directories(filmkorn_flat_profile PUBLIC src/profile)
target_include_directories(filmkorn_flat_profile SYSTEM PRIVATE "${FILMKORN_BOOST_INCLUDE_DIR}")
target_link_libraries(filmkorn_flat_profile PUBLIC filmkorn_core)
add_executable(filmkorn-flat-profile src/profile/main.cpp)
target_link_libraries(filmkorn-flat-profile PRIVATE filmkorn_flat_profile)

add_library(filmkorn_decoder STATIC
    src/decoder/decoder.cpp
    src/decoder/balance.cpp
    src/decoder/reversal.cpp
    src/decoder/scanner_white.cpp
    src/decoder/automatic.cpp
    src/decoder/previous_correction.cpp
    src/decoder/geometry.cpp
    src/decoder/record.cpp
    src/decoder/calibration_record.cpp
    src/decoder/spatial.cpp
    src/decoder/roll_statistics.cpp
    src/decoder/film.cpp
)
if(WIN32)
    target_sources(filmkorn_decoder PRIVATE src/decoder/private_cache_windows.cpp)
    target_link_libraries(filmkorn_decoder PRIVATE advapi32)
else()
    target_sources(filmkorn_decoder PRIVATE src/decoder/private_cache_posix.cpp)
endif()
target_include_directories(filmkorn_decoder PUBLIC src/decoder)
find_package(Threads REQUIRED)
target_link_libraries(filmkorn_decoder PUBLIC filmkorn_flat_profile Threads::Threads)

include(CTest)
if(BUILD_TESTING)
    add_executable(check_numeric_environment tests/check_numeric_environment.cpp)
    add_test(NAME numeric_environment COMMAND check_numeric_environment)

    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    include("${PROJECT_SOURCE_DIR}/tests/local.cmake" OPTIONAL)
    add_test(NAME portable_flat_profile
        COMMAND Python3::Interpreter -B "${PROJECT_SOURCE_DIR}/tests/check_flat_workflow.py"
            $<TARGET_FILE:filmkorn-flat-profile>)
    add_executable(check_inverse_limits tests/check_inverse_limits.cpp)
    target_link_libraries(check_inverse_limits PRIVATE filmkorn_core)
    add_test(NAME inverse_limits COMMAND check_inverse_limits)
    add_executable(check_saved_base tests/check_saved_base.cpp)
    target_link_libraries(check_saved_base PRIVATE filmkorn_flat_profile)
    add_test(NAME saved_film_base COMMAND check_saved_base)
    add_executable(check_resolution tests/check_resolution.cpp)
    target_link_libraries(check_resolution PRIVATE filmkorn_decoder)
    add_test(NAME capture_resolution COMMAND check_resolution)
    add_executable(check_calibration_record tests/check_calibration_record.cpp)
    target_link_libraries(check_calibration_record PRIVATE filmkorn_decoder)
    add_test(NAME calibration_record COMMAND check_calibration_record)
    add_executable(check_film tests/check_film.cpp)
    target_link_libraries(check_film PRIVATE filmkorn_decoder)
    add_test(NAME film_measurements COMMAND check_film)

    add_executable(check_spatial tests/check_spatial.cpp)
    target_link_libraries(check_spatial PRIVATE filmkorn_decoder)
    add_test(NAME spatial_correction COMMAND check_spatial)

    add_executable(check_framing tests/check_framing.cpp)
    target_link_libraries(check_framing PRIVATE filmkorn_decoder)
    add_test(NAME capture_framing COMMAND check_framing)
    add_executable(check_automatic tests/check_automatic.cpp)
    target_link_libraries(check_automatic PRIVATE filmkorn_decoder)
    add_test(NAME automatic_calibration_contract
        COMMAND Python3::Interpreter -B "${PROJECT_SOURCE_DIR}/tests/automatic_vectors.py"
            $<TARGET_FILE:check_automatic>)
    add_executable(check_reversal tests/check_reversal.cpp)
    target_link_libraries(check_reversal PRIVATE filmkorn_decoder)
    add_test(NAME reversal COMMAND check_reversal)
    add_executable(check_balance tests/check_balance.cpp)
    target_link_libraries(check_balance PRIVATE filmkorn_decoder)
    add_test(NAME roll_balance COMMAND check_balance)
    add_executable(check_managed tests/check_managed.cpp)
    target_link_libraries(check_managed PRIVATE filmkorn_decoder)
    add_test(NAME managed_input_contract COMMAND check_managed)
    add_executable(check_combined tests/check_combined.cpp)
    target_link_libraries(check_combined PRIVATE filmkorn_decoder)
    add_test(NAME combined_decoder_contract
        COMMAND Python3::Interpreter -B "${PROJECT_SOURCE_DIR}/tests/combined_vectors.py"
            $<TARGET_FILE:check_combined>)
    set(core_vectors "${CMAKE_CURRENT_BINARY_DIR}/core_vectors.hpp")
    add_custom_command(
        OUTPUT "${core_vectors}"
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_core_vectors.py" "${core_vectors}"
        DEPENDS tests/generate_core_vectors.py
        VERBATIM
    )
    add_executable(check_core tests/check_core.cpp "${core_vectors}")
    target_include_directories(check_core PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(check_core PRIVATE filmkorn_core)
    add_test(NAME mathematical_core COMMAND check_core)
endif()

if(FILMKORN_OFX_SDK)
    add_subdirectory(src/ofx)
endif()
