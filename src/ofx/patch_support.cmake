# GPL-3.0-only. Both permissions in LICENSE.permissions.md apply.
# The external Open Effects Association Support license permits modifications.
# Retain the original headers in the generated copies and stage the SDK notice.
function(patch_support name original replacement expected_count)
    set(source "${support}/Library/${name}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" contents)
    string(REPLACE "${original}" "" stripped "${contents}")
    string(LENGTH "${contents}" before)
    string(LENGTH "${stripped}" after)
    string(LENGTH "${original}" length)
    math(EXPR expected "${length} * ${expected_count}")
    math(EXPR removed "${before} - ${after}")
    if(NOT removed EQUAL expected)
        message(FATAL_ERROR "Unsupported OpenFX Support revision in ${name}. Review the build-local patch.")
    endif()
    string(REPLACE "${original}" "${replacement}" contents "${contents}")
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${name}" CONTENT "${contents}" @ONLY)
endfunction()

patch_support(ofxsLog.cpp "static int gIndent = 0;" "static thread_local int gIndent = 0;" 1)
patch_support(ofxsImageEffect.cpp "return new Image(imageHandle);" [=[
    try {
      return new Image(imageHandle);
    } catch (...) {
      OFX::Private::gEffectSuite->clipReleaseImage(imageHandle);
      throw;
    }]=] 2)
