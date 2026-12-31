# macOS: the platform descriptor of the in-tree macOS build (cmake/JagePlatform.cmake).
jage_platform_descriptor(NAME macos DISPLAY_NAME macOS FAMILY desktop GRAPHICS metal SHADER_TARGET metal
                         RUNTIME_IDENTIFIER osx-${JAGE_PLATFORM_RID_ARCH} WINDOWED)
