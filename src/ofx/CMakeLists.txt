# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
if(WIN32)
    if(NOT MSVC OR NOT MSVC_CXX_ARCHITECTURE_ID STREQUAL "x64")
        message(FATAL_ERROR "Windows OFX requires MSVC targeting x64. Select -A x64 in Visual Studio.")
    endif()
    if(FILMKORN_ENABLE_METAL)
        message(FATAL_ERROR "Metal requires Apple silicon. Disable FILMKORN_ENABLE_METAL on Windows.")
    endif()
    add_compile_definitions(NOMINMAX NOGDI)
elseif(NOT APPLE)
    message(FATAL_ERROR "Filmkorn OFX supports macOS and Windows x64 builds")
endif()
set(support "${FILMKORN_OFX_SDK}/Support")
set(headers "${FILMKORN_OFX_SDK}/OpenFX-1.4/include")
include(patch_support.cmake)
set(support_sources
    "${support}/Library/ofxsCore.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/ofxsImageEffect.cpp"
    "${support}/Library/ofxsInteract.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/ofxsLog.cpp"
    "${support}/Library/ofxsMultiThread.cpp"
    "${support}/Library/ofxsParams.cpp"
    "${support}/Library/ofxsProperty.cpp"
    "${support}/Library/ofxsPropertyValidation.cpp")
add_library(filmkorn_ofx_support STATIC ${support_sources})
target_include_directories(filmkorn_ofx_support PRIVATE "${support}/Library" PUBLIC "${headers}" "${support}/include")
set_target_properties(filmkorn_ofx_support PROPERTIES CXX_VISIBILITY_PRESET hidden)

function(filmkorn_bundle target source bundle_id)
    set(stage "${CMAKE_BINARY_DIR}/ofx/${target}.ofx.bundle")
    set(bundle_executable "${target}.ofx")
    add_library(${target} MODULE ${source})
    target_link_libraries(${target} PRIVATE filmkorn_ofx_support)
    set_target_properties(${target} PROPERTIES PREFIX "" SUFFIX ".ofx")
    if(WIN32)
        set(stage "${CMAKE_BINARY_DIR}/ofx/$<CONFIG>/${target}.ofx.bundle")
    endif()
    set(icon "${PROJECT_SOURCE_DIR}/img/decoder-icon-sm.png")
    if(target STREQUAL "FilmkornDecoder" AND EXISTS "${icon}")
        # Resolve looks up the PNG by plug-in ID. Finder metadata breaks codesign.
        if(APPLE)
            set(copy_icon /bin/cp -X)
        else()
            set(copy_icon ${CMAKE_COMMAND} -E copy_if_different)
        endif()
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${icon}")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${stage}/Contents/Resources"
            COMMAND ${copy_icon} "${icon}"
                "${stage}/Contents/Resources/${bundle_id}.png" VERBATIM)
    endif()
    if(WIN32)
        set_target_properties(${target} PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY "${stage}/Contents/Win64"
            RUNTIME_OUTPUT_DIRECTORY "${stage}/Contents/Win64")
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${support}/LICENSE")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${stage}/Contents/Resources"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${support}/LICENSE"
                "${stage}/Contents/Resources/OpenFX-Support-LICENSE.txt" VERBATIM)
        return()
    endif()
    set_target_properties(${target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden LIBRARY_OUTPUT_DIRECTORY "${stage}/Contents/MacOS")
    configure_file(Info.plist "${stage}/Contents/Info.plist" @ONLY)
    configure_file("${support}/LICENSE" "${stage}/Contents/Resources/OpenFX-Support-LICENSE.txt" COPYONLY)
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
        "${stage}/Contents/Info.plist" "${support}/LICENSE")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND /usr/bin/codesign --force --sign - "${stage}" VERBATIM)
endfunction()

filmkorn_bundle(FilmkornDiagnostic diagnostic.cpp org.cineprint.diagnostic)
filmkorn_bundle(FilmkornFlatField flat_effect.cpp org.cineprint.flatfield)

filmkorn_bundle(FilmkornNegative negative_effect.cpp org.cineprint.negative)

filmkorn_bundle(FilmkornDecoder decoder_effect.cpp org.filmkorn.decoder)

option(FILMKORN_ENABLE_METAL "Build the optional Apple Silicon Metal backend" OFF)
if(FILMKORN_ENABLE_METAL)
    set(metal_arch "${CMAKE_OSX_ARCHITECTURES}")
    if(NOT metal_arch)
        set(metal_arch "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(NOT metal_arch STREQUAL "arm64")
        message(FATAL_ERROR "FILMKORN_ENABLE_METAL requires a single arm64 macOS target")
    endif()
    add_subdirectory(../metal "${CMAKE_CURRENT_BINARY_DIR}/metal")
    foreach(target IN ITEMS FilmkornFlatField FilmkornNegative FilmkornDecoder)
        target_compile_definitions(${target} PRIVATE FILMKORN_METAL)
        target_link_libraries(${target} PRIVATE filmkorn_metal)
    endforeach()
    option(FILMKORN_TEST_DECODER_TRANSPORT "Read paired combined OFX samples for Resolve validation" OFF)
    if(FILMKORN_TEST_DECODER_TRANSPORT)
        if(NOT BUILD_TESTING)
            message(FATAL_ERROR "FILMKORN_TEST_DECODER_TRANSPORT requires BUILD_TESTING")
        endif()
        target_sources(filmkorn_metal PRIVATE "${PROJECT_SOURCE_DIR}/tests/decoder_transport.mm")
        target_compile_definitions(FilmkornDecoder PRIVATE FILMKORN_TEST_DECODER_TRANSPORT)
        target_include_directories(FilmkornDecoder PRIVATE "${PROJECT_SOURCE_DIR}/tests")
    endif()
    option(FILMKORN_TEST_HANDOFF "Trace the Metal handoff between effects" OFF)
    if(FILMKORN_TEST_HANDOFF)
        if(NOT BUILD_TESTING)
            message(FATAL_ERROR "FILMKORN_TEST_HANDOFF requires BUILD_TESTING")
        endif()
        target_sources(filmkorn_metal PRIVATE "${PROJECT_SOURCE_DIR}/tests/handoff_probe.mm")
        foreach(target IN ITEMS FilmkornFlatField FilmkornNegative)
            target_compile_definitions(${target} PRIVATE FILMKORN_TEST_HANDOFF)
            target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/tests")
        endforeach()
    endif()
else()
    target_link_libraries(FilmkornDecoder PRIVATE filmkorn_decoder)
    target_link_libraries(FilmkornFlatField PRIVATE filmkorn_flat_profile)
    target_link_libraries(FilmkornNegative PRIVATE filmkorn_flat_profile)
endif()

if(BUILD_TESTING)
    add_executable(check_diagnostic_window ../../tests/check_diagnostic_window.cpp)
    target_include_directories(check_diagnostic_window PRIVATE "${headers}" "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME diagnostic_window COMMAND check_diagnostic_window)

    add_executable(check_gpu_recovery ../../tests/check_gpu_recovery.cpp ../windows_gpu/renderer.cpp)
    target_include_directories(check_gpu_recovery PRIVATE "${headers}" . ../windows_gpu)
    target_link_libraries(check_gpu_recovery PRIVATE filmkorn_decoder)
    add_test(NAME gpu_renderer_recovery COMMAND check_gpu_recovery)
endif()

if(BUILD_TESTING)
    add_executable(check_flat_render ../../tests/check_flat_render.cpp)
    target_include_directories(check_flat_render PRIVATE "${headers}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(check_flat_render PRIVATE filmkorn_flat_profile ${CMAKE_DL_LIBS})
    add_test(NAME flat_profile_and_ofx_cpu
        COMMAND Python3::Interpreter -B "${PROJECT_SOURCE_DIR}/tests/check_flat_workflow.py"
            $<TARGET_FILE:filmkorn-flat-profile> $<TARGET_FILE:check_flat_render>
            $<TARGET_FILE:FilmkornFlatField>)

    add_executable(check_negative_render ../../tests/check_negative_render.cpp)
    target_include_directories(check_negative_render PRIVATE "${headers}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(check_negative_render PRIVATE filmkorn_flat_profile ${CMAKE_DL_LIBS})
    add_test(NAME negative_calibration_and_ofx_cpu
        COMMAND check_negative_render $<TARGET_FILE:FilmkornNegative>)
endif()

if(BUILD_TESTING)
    add_executable(check_bundle_actions ../../tests/check_bundle_actions.cpp)
    if(FILMKORN_ENABLE_METAL)
        enable_language(OBJCXX)
        target_sources(check_bundle_actions PRIVATE ../../tests/decoder_action_metal.mm)
        target_compile_definitions(check_bundle_actions PRIVATE FILMKORN_ACTION_METAL)
        target_compile_options(check_bundle_actions PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
        set_target_properties(check_bundle_actions PROPERTIES OBJCXX_STANDARD 17 OBJCXX_STANDARD_REQUIRED ON)
        target_link_libraries(check_bundle_actions PRIVATE "-framework Metal" "-framework Foundation")
    endif()
    target_include_directories(check_bundle_actions PRIVATE "${headers}" "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(check_bundle_actions PRIVATE filmkorn_decoder ${CMAKE_DL_LIBS})
    set(action_test Python3::Interpreter -B "${PROJECT_SOURCE_DIR}/tests/check_action_reports.py"
        $<TARGET_FILE:check_bundle_actions>)
    foreach(effect IN ITEMS FlatField Negative)
        add_test(NAME bundle_actions_${effect} COMMAND ${action_test} $<TARGET_FILE:Filmkorn${effect}>)
        add_test(NAME resolve_fields_${effect} COMMAND ${action_test} $<TARGET_FILE:Filmkorn${effect}> resolve)
        set_tests_properties(bundle_actions_${effect} resolve_fields_${effect} PROPERTIES TIMEOUT 90)
    endforeach()
endif()

if(BUILD_TESTING)
    add_test(NAME bundle_actions_Decoder COMMAND check_bundle_actions $<TARGET_FILE:FilmkornDecoder>)
    add_test(NAME resolve_fields_Decoder COMMAND check_bundle_actions $<TARGET_FILE:FilmkornDecoder> resolve)
    add_test(NAME resolve_free_fields_Decoder COMMAND check_bundle_actions $<TARGET_FILE:FilmkornDecoder> resolve-free)
    add_test(NAME bundle_decoder_setup COMMAND check_bundle_actions $<TARGET_FILE:FilmkornDecoder> setup)
    add_test(NAME bundle_decoder_transitions COMMAND check_bundle_actions $<TARGET_FILE:FilmkornDecoder> transitions)
    add_test(NAME bundle_decoder_platform_comparison COMMAND check_bundle_actions $<TARGET_FILE:FilmkornDecoder> compare)
    add_test(NAME bundle_decoder_transaction_faults COMMAND check_bundle_actions $<TARGET_FILE:FilmkornDecoder> faults)
    set_tests_properties(bundle_decoder_transaction_faults PROPERTIES TIMEOUT 360)
    # Includes native large-reference acquisition and repeated full-window renders under TSan.
    set_tests_properties(bundle_decoder_transitions PROPERTIES TIMEOUT 300)
    foreach(test IN ITEMS bundle_decoder_setup bundle_actions_Decoder resolve_fields_Decoder resolve_free_fields_Decoder)
        set_tests_properties(${test} PROPERTIES TIMEOUT 90 ENVIRONMENT
            "FILMKORN_CORRECTION_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/${test}-corrections")
    endforeach()
endif()

option(FILMKORN_WINDOWS_GPU "Add CUDA and OpenCL to the Windows x64 Decoder" OFF)
if(FILMKORN_WINDOWS_GPU)
    if(NOT WIN32)
        message(FATAL_ERROR "FILMKORN_WINDOWS_GPU requires Windows x64")
    endif()
    add_subdirectory(../windows_gpu "${CMAKE_CURRENT_BINARY_DIR}/windows_gpu")
    target_link_libraries(FilmkornDecoder PRIVATE filmkorn_windows_gpu)
    target_compile_definitions(FilmkornDecoder PRIVATE FILMKORN_WINDOWS_GPU)
endif()
