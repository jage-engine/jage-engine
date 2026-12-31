# The engine for Android (presets android-arm64 and android-arm32, toolchain cmake/JageAndroidToolchain.cmake; manual 01, "Android").
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Android" OR NOT (CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a" OR CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a"))
    message(FATAL_ERROR "an Android build of JAGE is arm64-v8a or armeabi-v7a through the presets android-arm64 and android-arm32 (got ${CMAKE_SYSTEM_NAME}, ${CMAKE_ANDROID_ARCH_ABI})")
endif()
# what the device cannot run is off: Slang and the ASTC encoder run on the host, CoreCLR has no Android hosting here, the suites are host executables
foreach(_jage_android_off JAGE_SHADER_COMPILER JAGE_CSHARP JAGE_BUILD_TESTS JAGE_ASTC_ENCODER)
    if(${_jage_android_off})
        message(FATAL_ERROR "Android (${CMAKE_ANDROID_ARCH_ABI}) builds with ${_jage_android_off}=OFF (manual 01, \"Android\")")
    endif()
endforeach()
message(STATUS "Android: NDK ${JAGE_ANDROID_NDK_VERSION} at ${JAGE_ANDROID_NDK}, ${CMAKE_ANDROID_ARCH_ABI}, minSdk ${JAGE_ANDROID_MIN_SDK}, ${ANDROID_STL}")

# what of the NDK is linked into every image: LLVM's C++ runtime and builtins, Bionic's start and end objects
jage_third_party_notice(NAME "Android NDK C++ runtime (libc++, libc++abi, libunwind, compiler-rt builtins)" VERSION ${JAGE_ANDROID_NDK_VERSION}
    LICENSE "Apache-2.0 WITH LLVM-exception" URL https://developer.android.com/ndk USE "Android builds, linked into every image"
    FILES "${ANDROID_TOOLCHAIN_ROOT}/NOTICE")
jage_third_party_notice(NAME "Android NDK Bionic start and end objects (crtbegin, crtend)" VERSION ${JAGE_ANDROID_NDK_VERSION}
    LICENSE "BSD-2-Clause, BSD-3-Clause, ISC, MIT, Apache-2.0 and others (Bionic NOTICE)" URL https://developer.android.com/ndk USE "Android builds, linked into every image"
    FILES "${CMAKE_SYSROOT}/NOTICE")

# the ARCore SDK of the ARCore backend (engine/ar/src/arcore) and of an AR app's APK
include(JageArCore)
# the Khronos validation layer a development APK packs (manual 28, "The validation layer")
include(JageVulkanValidationLayers)

# every ELF image the build links matches its ABI's page alignment (16 KB on arm64-v8a, 4 KB on armeabi-v7a)
enable_testing()
find_package(Python3 COMPONENTS Interpreter REQUIRED)
jage_python_test(NAME android.elf_alignment COMMAND ${JAGE_ROOT}/tools/ci/check_elf_alignment.py --abi ${CMAKE_ANDROID_ARCH_ABI} ${JAGE_BINARY_ROOT})
set_tests_properties(android.elf_alignment PROPERTIES RESOURCE_LOCK jage_android_build_tree)
# no engine home on Android, so no launcher: the configured tree has no jage_launcher target (manual 01, "Engine packages")
add_test(NAME android.launcher_left_out COMMAND ${CMAKE_COMMAND} -DBUILD=${JAGE_BINARY_ROOT} -P ${JAGE_ROOT}/cli/launcher_left_out.cmake)

if(CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    # the test game's APK, packed by the host's jage build with the Android SDK and checked with its tools (manual 28, "Android")
    if(CMAKE_HOST_APPLE)
        set(_jage_host_preset macos-clang)
    else()
        set(_jage_host_preset linux-clang)
    endif()
    set(JAGE_ANDROID_HOST_JAGE "${JAGE_ROOT}/build/${_jage_host_preset}/cli/jage" CACHE FILEPATH "The host's jage that packs the APK of android.apk")
    # the C# test game's IL from the same host build, which android.apk compiles for Bionic with NativeAOT (manual 22, "Android")
    set(JAGE_ANDROID_HOST_CSHARP_GAME "${JAGE_ROOT}/build/${_jage_host_preset}/csharp/bin/TestGame.dll" CACHE FILEPATH "The host's C# test game android.apk packs")
    if(CMAKE_HOST_APPLE)
        set(_jage_host_module_suffix .dylib)
    else()
        set(_jage_host_module_suffix .so)
    endif()
    set(JAGE_ANDROID_HOST_GAME "${JAGE_ROOT}/build/${_jage_host_preset}/scripting/libjage_testgame${_jage_host_module_suffix}" CACHE FILEPATH "The host's C++ test game the shader census of android.apk plays")
    # the host's build tree, which the part installed installs: the installed engine builds the C# test game for this runtime (manual 01, "Installing the engine")
    set(JAGE_ANDROID_HOST_BUILD "${JAGE_ROOT}/build/${_jage_host_preset}" CACHE PATH "The host's build tree that android.apk_installed installs")
    # the android-arm32 build tree packed beside arm64-v8a in every two-ABI APK test (manual 28, "Android")
    set(JAGE_ANDROID_ARM32_BUILD "${JAGE_ROOT}/build/android-arm32" CACHE PATH "The android-arm32 build tree that android.apk packs beside arm64-v8a")
    # the APK test's parts with their limits in s: they end a part that hangs, so each is about three times its longest on a loaded runner (manual 28, "Android")
    foreach(_part_limit IN ITEMS cpp:1800 twin-even:900 twin-odd:900 kiosk:1800 test-scene:1800 keystore:1500 ar-kiosk:900 csharp:1800 java:2100 installed:900 bundle:600)
        string(REPLACE ":" ";" _part_limit "${_part_limit}")
        list(GET _part_limit 0 _part)
        list(GET _part_limit 1 _limit)
        if(NOT _limit MATCHES "^[1-9][0-9]*$")
            message(FATAL_ERROR "android.apk part '${_part}': limit '${_limit}' is no whole number of seconds")
        endif()
        if(_part STREQUAL "cpp")
            set(_name android.apk)
        elseif(_part STREQUAL "bundle")
            # the store bundle: bundletool 1.18.3 in JAGE_BUNDLETOOL, skipped in one line while it is unset (manual 28, "Android store bundle")
            set(_name android.aab)
        else()
            string(REPLACE "-" "_" _name "android.apk_${_part}")
        endif()
        jage_python_test(NAME ${_name} COMMAND ${JAGE_ROOT}/tools/ci/check_apk.py --part ${_part} --jage ${JAGE_ANDROID_HOST_JAGE} --root ${JAGE_ROOT}
            --runtime ${JAGE_BINARY_ROOT}/player/runtime --runtime-arm32 ${JAGE_ANDROID_ARM32_BUILD}/player/runtime
            --module ${JAGE_BINARY_ROOT}/scripting/libjage_testgame.so --module-arm32 ${JAGE_ANDROID_ARM32_BUILD}/scripting/libjage_testgame.so
            --census-module ${JAGE_ANDROID_HOST_GAME}
            --plugin ${JAGE_BINARY_ROOT}/scripting/libjage_testplugin.so --plugin-arm32 ${JAGE_ANDROID_ARM32_BUILD}/scripting/libjage_testplugin.so
            --assembly ${JAGE_ANDROID_HOST_CSHARP_GAME}
            --readelf ${CMAKE_READELF} --work ${JAGE_BINARY_ROOT}/android-apk --host-build ${JAGE_ANDROID_HOST_BUILD} --cmake ${CMAKE_COMMAND})
        # the parts share one work folder: --work below the build tree that android.elf_alignment walks, or the CI's tmpfs (manual 01, "Temp folders")
        set_tests_properties(${_name} PROPERTIES TIMEOUT ${_limit} RESOURCE_LOCK jage_android_build_tree)
        if(_part STREQUAL "bundle")
            set_tests_properties(${_name} PROPERTIES SKIP_RETURN_CODE 77)
        endif()
        if(_part STREQUAL "cpp")
            set_tests_properties(${_name} PROPERTIES FIXTURES_SETUP jage_android_apk)
        else()
            set_tests_properties(${_name} PROPERTIES FIXTURES_REQUIRED jage_android_apk)
        endif()
    endforeach()
endif()
