# One warning set for every compiler; MSVC runs as the second compiler in CI.
function(jage_apply_warnings target)
    jage_apply_warning_flags(${target})
    jage_apply_exception_mode(${target})
endfunction()

function(jage_apply_warning_flags target)
    if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # /bigobj: a large test file holds more sections than a plain object file (C1128); clang-cl switches by itself
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /Zc:preprocessor /bigobj)
        if(JAGE_WERROR)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        # clang-cl reads -Wall as -Weverything (MSVC's /Wall); /W4 is its -Wall -Wextra.
        if(MSVC)
            target_compile_options(${target} PRIVATE /W4 /utf-8)
        else()
            target_compile_options(${target} PRIVATE -Wall -Wextra)
        endif()
        target_compile_options(${target} PRIVATE
            -Wpedantic -Wshadow -Wconversion -Wsign-conversion
            -Wnon-virtual-dtor -Wold-style-cast -Wcast-align -Wunused -Woverloaded-virtual
            -Wnull-dereference -Wdouble-promotion -Wformat=2 -Wimplicit-fallthrough)
        # a view into a temporary, which JAGE_LIFETIMEBOUND makes visible, is an error with JAGE_WERROR (manual 02, "Views into temporaries")
        target_compile_options(${target} PRIVATE -Wdangling -Wdangling-gsl -Wreturn-stack-address)
        if(MSVC)
            # After -Wpedantic, which turns it back on: the Windows SDK's IID_PPV_ARGS expands to __uuidof.
            target_compile_options(${target} PRIVATE -Wno-language-extension-token)
        endif()
        if(JAGE_WERROR)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# JAGE code does not throw and does not require C++ exceptions (manual 02 "Errors"). With
# JAGE_EXCEPTIONS=OFF (the presets macos-noexcept and linux-noexcept, and console toolchains) every JAGE target compiles
# with -fno-exceptions -fno-rtti, the way console toolchains and shipped game builds compile; the engine has no
# dynamic_cast or typeid, so RTTI goes with exceptions. The flags reach JAGE targets only, through
# jage_apply_warnings: fetched dependencies (SPIRV-Cross, Opus) keep the flags they were written for, and SPIRV-Cross,
# which reports every error by throwing, is called from one boundary file compiled with exceptions
# (jage_exception_boundary). JAGE_NO_EXCEPTIONS_BUILD tells the core test which mode the build was configured in.
function(jage_apply_exception_mode target)
    if(JAGE_EXCEPTIONS)
        return()
    endif()
    if(MSVC)
        message(FATAL_ERROR "JAGE_EXCEPTIONS=OFF is the GCC-style Clang driver mode (macOS, Linux and console toolchains); MSVC and clang-cl build with exceptions")
    endif()
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fno-exceptions -fno-rtti>)
    target_compile_definitions(${target} PRIVATE JAGE_NO_EXCEPTIONS_BUILD=1)
endfunction()

# The source files of a target that call third-party code whose only error channel is a C++ exception: they compile with
# exceptions in every configuration and catch at the boundary, so nothing thrown leaves them. Today that is
# engine/shaders/src/spirv_msl.cpp and spirv_glsl.cpp, the SPIRV-Cross calls of the Slang build.
function(jage_exception_boundary)
    if(NOT JAGE_EXCEPTIONS)
        set_source_files_properties(${ARGN} PROPERTIES COMPILE_OPTIONS "-fexceptions")
    endif()
endfunction()

# nanobind needs exceptions and RTTI, also in the noexcept presets.
function(jage_exception_boundary_target target)
    jage_apply_warning_flags(${target})
    if(NOT JAGE_EXCEPTIONS)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fexceptions -frtti>)
    endif()
endfunction()
