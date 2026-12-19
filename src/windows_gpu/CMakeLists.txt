# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
find_program(nvcc nvcc HINTS "${CUDAToolkit_ROOT}/bin" REQUIRED)
find_library(cudart cudart_static HINTS "${CUDAToolkit_ROOT}/lib/x64" REQUIRED)
find_path(opencl_headers CL/cl.h REQUIRED)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS parameters.h process.inc kernel.inc)
file(READ parameters.h layout)
file(READ process.inc processing)
file(READ kernel.inc kernel)
configure_file(opencl.in opencl_source.hpp @ONLY)

# Use the standalone compiler without requiring a CUDA Visual Studio extension.
set(obj "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/cuda.obj")
add_custom_command(OUTPUT "${obj}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
    COMMAND "${nvcc}" -std=c++17 -O2 -arch=sm_75
        -Xcompiler "/MT$<$<CONFIG:Debug>:d>,/fp:strict,/EHsc"
        --fmad=false --ftz=false --prec-div=true --prec-sqrt=true
        -c "${CMAKE_CURRENT_SOURCE_DIR}/cuda.cu" -o "${obj}"
    DEPENDS cuda.cu backend.hpp parameters.h process.inc kernel.inc VERBATIM)
add_library(filmkorn_windows_gpu STATIC renderer.cpp opencl.cpp "${obj}")
target_include_directories(filmkorn_windows_gpu PUBLIC . PRIVATE "${opencl_headers}"
    "${CMAKE_CURRENT_BINARY_DIR}" ../ofx "${headers}")
target_link_libraries(filmkorn_windows_gpu PUBLIC filmkorn_decoder PRIVATE "${cudart}")

if(BUILD_TESTING)
    set(import "${CMAKE_CURRENT_BINARY_DIR}/test_opencl.lib")
    add_custom_command(OUTPUT "${import}" COMMAND "${CMAKE_AR}" /machine:x64
        "/def:${CMAKE_CURRENT_SOURCE_DIR}/test_opencl.def" "/out:${import}" DEPENDS test_opencl.def VERBATIM)
    add_executable(check_windows_gpu EXCLUDE_FROM_ALL ../../tests/check_windows_gpu.cpp "${import}")
    target_include_directories(check_windows_gpu PRIVATE . "${headers}" ../ofx
        "${opencl_headers}" "${CUDAToolkit_ROOT}/include")
    target_link_libraries(check_windows_gpu PRIVATE filmkorn_windows_gpu "${import}")
endif()

if(BUILD_TESTING)
    add_executable(check_opencl_completion ../../tests/check_opencl_completion.cpp)
    target_include_directories(check_opencl_completion PRIVATE . "${opencl_headers}" "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME opencl_command_completion COMMAND check_opencl_completion)
endif()
