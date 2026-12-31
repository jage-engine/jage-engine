# Android: the platform descriptor of the in-tree Android build (cmake/JagePlatform.cmake); C# is NativeAOT for .NET's Android RIDs.
if(CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a")
    set(_jage_android_rid android-arm)
else()
    set(_jage_android_rid android-arm64)
endif()
jage_platform_descriptor(NAME android DISPLAY_NAME Android FAMILY mobile GRAPHICS vulkan SHADER_TARGET spirv
                         RUNTIME_IDENTIFIER ${_jage_android_rid} WINDOWED)
