# =============================================================================
# cmake/sanitizers.cmake — RAC_SANITIZER switch
#
# RAC_SANITIZER ∈ { "" | "asan" | "tsan" | "ubsan" } — set at the root
# CMakeLists.txt and read here. Call `rac_enable_sanitizer()` once at the root,
# before the first add_subdirectory(): subdirectories and fetched dependencies
# inherit the flags, so memory errors inside them are reported too.
#
# Notes:
#   - asan + tsan are mutually exclusive on the same binary.
#   - msan needs a stdlib build with msan-instrumented libc++; not supported
#     by default. ubsan + asan can be combined; we keep them separate to keep
#     the option matrix small.
# =============================================================================

function(rac_enable_sanitizer)
    if(NOT RAC_SANITIZER)
        return()
    endif()

    if(NOT (CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU"))
        message(FATAL_ERROR "RAC_SANITIZER=${RAC_SANITIZER} requires Clang or GCC, not ${CMAKE_CXX_COMPILER_ID}")
    endif()

    if(RAC_SANITIZER STREQUAL "asan")
        set(_flags -fsanitize=address -fno-omit-frame-pointer)
    elseif(RAC_SANITIZER STREQUAL "tsan")
        set(_flags -fsanitize=thread -fno-omit-frame-pointer)
    elseif(RAC_SANITIZER STREQUAL "ubsan")
        set(_flags -fsanitize=undefined -fno-sanitize-recover=undefined)
    else()
        message(FATAL_ERROR "RAC_SANITIZER='${RAC_SANITIZER}' is not one of: asan tsan ubsan")
    endif()

    add_compile_options(${_flags})
    add_link_options(${_flags})
endfunction()
