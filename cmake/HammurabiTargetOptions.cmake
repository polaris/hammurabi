# Per-target build settings for hammurabi's own code.
#
# Both functions set options PRIVATE, so they never leak to consumers of a target.
# Third-party and generated code is excluded by simply not calling them on those targets.

function(hammurabi_target_warnings target)
    target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
            -Wimplicit-fallthrough # in GCC's -Wextra, but not in clang's
            $<$<BOOL:${HAMMURABI_WARNINGS_AS_ERRORS}>:-Werror>)
endfunction()

# HAMMURABI_SANITIZERS is passed straight to -fsanitize=, e.g. "address,undefined" or "thread".
function(hammurabi_target_sanitizers target)
    if(NOT HAMMURABI_SANITIZERS)
        return()
    endif()
    target_compile_options(${target} PRIVATE -fsanitize=${HAMMURABI_SANITIZERS} -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=${HAMMURABI_SANITIZERS})
    if(HAMMURABI_FUZZ)
        # Coverage instrumentation everywhere, the decoders' libraries included, so that libFuzzer can see which
        # branches an input reached and steer towards new ones. Only decode_fuzzer links libFuzzer itself.
        target_compile_options(${target} PRIVATE -fsanitize=fuzzer-no-link)
    endif()
endfunction()

function(hammurabi_target_clang_tidy target)
    if(HAMMURABI_CLANG_TIDY)
        find_program(HAMMURABI_CLANG_TIDY_EXE clang-tidy REQUIRED)
        set(command "${HAMMURABI_CLANG_TIDY_EXE}")
        # Without this, clang-tidy only prints its warnings and the build still succeeds.
        if(HAMMURABI_WARNINGS_AS_ERRORS)
            list(APPEND command "--warnings-as-errors=*")
        endif()
        set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${command}")
    endif()
endfunction()
