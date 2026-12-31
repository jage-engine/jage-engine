# Linux: the platform descriptor of the in-tree Linux build (cmake/JagePlatform.cmake), whose player opens an X11 window (manual 04, "Linux desktop").
jage_platform_descriptor(NAME linux DISPLAY_NAME Linux FAMILY desktop GRAPHICS vulkan SHADER_TARGET spirv WINDOWED
                         RUNTIME_IDENTIFIER linux-${JAGE_PLATFORM_RID_ARCH})
