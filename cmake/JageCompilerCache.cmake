# Compiler cache: ccache (sccache on Windows when ccache is absent) in front of every C, C++ and
# Objective-C++ compile, so a second worktree of the same commit, or a rebuild after a branch switch, takes its
# objects from the cache instead of compiling them again.
#
# JAGE_COMPILER_CACHE: auto (use the cache when found, the default), on (a missing cache tool is an error),
# off. The cache is never required: a runner without ccache configures and builds as before. A launcher the
# caller already set (CMAKE_CXX_COMPILER_LAUNCHER on the command line or in a toolchain file) wins.
#
# The launcher is set here as plain variables before any target exists, so every target of the tree and of the
# add_subdirectory dependencies (Opus, SPIRV-Cross) inherits it; the variables are not cache entries, so a
# configure with JAGE_COMPILER_CACHE=off after one with auto drops the launcher again.
set(JAGE_COMPILER_CACHE "auto" CACHE STRING "Compiler cache in front of the compiler: auto, on or off")
set_property(CACHE JAGE_COMPILER_CACHE PROPERTY STRINGS auto on off)
if(NOT JAGE_COMPILER_CACHE MATCHES "^(auto|on|off)$")
    message(FATAL_ERROR "JAGE_COMPILER_CACHE must be auto, on or off (got '${JAGE_COMPILER_CACHE}')")
endif()

# JAGE_CCACHE_COMPILERCHECK: how ccache identifies the compiler. content (the default) hashes the compiler binary. version hashes the id and
# version CMake detected: Apple's /usr/bin/clang is a shim whose bytes stay the same across Xcode versions, so after an Xcode update `content`
# would hand back objects of the old compiler. The environment variable of the same name sets the default (tools/ci/ccache.sh --github on the Mac runner).
set(_jage_compilercheck_default "content")
if(DEFINED ENV{JAGE_CCACHE_COMPILERCHECK})
    set(_jage_compilercheck_default "$ENV{JAGE_CCACHE_COMPILERCHECK}")
endif()
set(JAGE_CCACHE_COMPILERCHECK "${_jage_compilercheck_default}" CACHE STRING "How ccache identifies the compiler: content or version")
set_property(CACHE JAGE_CCACHE_COMPILERCHECK PROPERTY STRINGS content version)
if(NOT JAGE_CCACHE_COMPILERCHECK MATCHES "^(content|version)$")
    message(FATAL_ERROR "JAGE_CCACHE_COMPILERCHECK must be content or version (got '${JAGE_CCACHE_COMPILERCHECK}')")
endif()

# JAGE_COMPILER_CACHE_REMOTE: ccache remote storage shared by machines (manual 01, "Shared compiler cache"), passed as CCACHE_REMOTE_STORAGE;
# the default is the environment variable of the same name at configure. off keeps every remote storage away, a ccache.conf's included;
# empty leaves ccache's own configuration. With a remote, Apple's /usr/bin shim is keyed by the detected version as JAGE_CCACHE_COMPILERCHECK=version
# does: other machines' objects meet this one's, and the shim's bytes are the same for every Xcode.
set(JAGE_COMPILER_CACHE_REMOTE "$ENV{JAGE_COMPILER_CACHE_REMOTE}" CACHE STRING "ccache remote storage shared by machines, off for none, empty for ccache's own setting")

set(JAGE_COMPILER_CACHE_TOOL "" CACHE INTERNAL "The compiler cache tool in use, empty for none")
if(NOT JAGE_COMPILER_CACHE STREQUAL "off")
    if(CMAKE_CXX_COMPILER_LAUNCHER)
        message(STATUS "Compiler cache: CMAKE_CXX_COMPILER_LAUNCHER is set (${CMAKE_CXX_COMPILER_LAUNCHER}), JAGE_COMPILER_CACHE leaves it alone")
    else()
        find_program(JAGE_CCACHE_PROGRAM ccache)
        set(_jage_cache_program "${JAGE_CCACHE_PROGRAM}")
        set(_jage_cache_tool "ccache")
        if(NOT _jage_cache_program AND WIN32)
            find_program(JAGE_SCCACHE_PROGRAM sccache)
            set(_jage_cache_program "${JAGE_SCCACHE_PROGRAM}")
            set(_jage_cache_tool "sccache")
        endif()
        if(_jage_cache_program)
            set(_jage_launcher "${_jage_cache_program}")
            if(_jage_cache_tool STREQUAL "ccache")
                # Per build, independent of the user's ccache.conf: paths below the top-level source tree and the engine are
                # hashed relative to the build directory (CCACHE_BASEDIR), so the same commit checked out in two
                # directories, one worktree under the repository and one under /tmp, yields identical keys; the
                # build directory itself stays out of the hash (CCACHE_NOHASHDIR), because the objects carry only
                # the mapped path (-ffile-prefix-map in JageOptions); and the compiler is identified by content,
                # not by mtime, which a fresh checkout of a toolchain or a CI image changes (or by its detected version, JAGE_CCACHE_COMPILERCHECK).
                set(_jage_compilercheck "content")
                set(_jage_remote "")
                if(JAGE_COMPILER_CACHE_REMOTE STREQUAL "off")
                    set(_jage_remote "CCACHE_REMOTE_STORAGE=")
                elseif(NOT JAGE_COMPILER_CACHE_REMOTE STREQUAL "")
                    set(_jage_remote "CCACHE_REMOTE_STORAGE=${JAGE_COMPILER_CACHE_REMOTE}")
                endif()
                set(_jage_shim_by_version FALSE)
                if(CMAKE_HOST_APPLE AND NOT JAGE_COMPILER_CACHE_REMOTE MATCHES "^(|off)$" AND CMAKE_CXX_COMPILER MATCHES "^/usr/bin/")
                    set(_jage_shim_by_version TRUE)
                endif()
                if(JAGE_CCACHE_COMPILERCHECK STREQUAL "version" OR _jage_shim_by_version)
                    string(REGEX REPLACE "[^A-Za-z0-9._-]" "_" _jage_compiler_identity "${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}")
                    set(_jage_compilercheck "string:${_jage_compiler_identity}")
                endif()
                # the base is the deepest directory holding the top-level source tree and the engine, so the engine's sources of a build
                # that adds it as a subproject (core.module_dirs, rhi.external_platform, a module repository beside the checkout) hit too
                set(_jage_cache_base "${CMAKE_SOURCE_DIR}")
                string(FIND "${JAGE_ROOT}/" "${_jage_cache_base}/" _jage_cache_at)
                while(NOT _jage_cache_at EQUAL 0)
                    get_filename_component(_jage_cache_parent "${_jage_cache_base}" DIRECTORY)
                    if(_jage_cache_parent STREQUAL _jage_cache_base)
                        break()
                    endif()
                    set(_jage_cache_base "${_jage_cache_parent}")
                    string(FIND "${JAGE_ROOT}/" "${_jage_cache_base}/" _jage_cache_at)
                endwhile()
                if(NOT _jage_cache_at EQUAL 0 OR _jage_cache_base STREQUAL "/")
                    set(_jage_cache_base "${CMAKE_SOURCE_DIR}")
                endif()
                set(_jage_launcher "${CMAKE_COMMAND};-E;env;CCACHE_BASEDIR=${_jage_cache_base};CCACHE_NOHASHDIR=1;CCACHE_COMPILERCHECK=${_jage_compilercheck}")
                if(_jage_remote)
                    list(APPEND _jage_launcher "${_jage_remote}")
                endif()
                list(APPEND _jage_launcher "${_jage_cache_program}")
            endif()
            foreach(_lang C CXX OBJC OBJCXX)
                set(CMAKE_${_lang}_COMPILER_LAUNCHER "${_jage_launcher}")
            endforeach()
            set(JAGE_COMPILER_CACHE_TOOL "${_jage_cache_tool}" CACHE INTERNAL "")
            if(_jage_cache_tool STREQUAL "ccache" AND NOT JAGE_COMPILER_CACHE_REMOTE MATCHES "^(|off)$")
                message(STATUS "Compiler cache: ${_jage_cache_tool} (${_jage_cache_program}), remote storage ${JAGE_COMPILER_CACHE_REMOTE}, compiler check ${_jage_compilercheck}")
            else()
                message(STATUS "Compiler cache: ${_jage_cache_tool} (${_jage_cache_program})")
            endif()
        elseif(JAGE_COMPILER_CACHE STREQUAL "on")
            message(FATAL_ERROR "JAGE_COMPILER_CACHE=on but neither ccache nor sccache was found")
        else()
            message(STATUS "Compiler cache: none found, compiling without")
        endif()
    endif()
endif()
