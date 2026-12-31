# Windows: the platform descriptor of the in-tree Windows build (cmake/JagePlatform.cmake).
jage_platform_descriptor(NAME windows DISPLAY_NAME Windows FAMILY desktop GRAPHICS d3d12 SHADER_TARGET dxil
                         RUNTIME_IDENTIFIER win-${JAGE_PLATFORM_RID_ARCH} WINDOWED)
