# iOS: the platform descriptor of the in-tree iOS build, device and simulator (cmake/JagePlatform.cmake; manual 01, "iOS").
# A client's C# compiles for the RID of the tree's SDK (manual 22, "iOS").
if(JAGE_IOS_SDK STREQUAL "maccatalyst")
    set(_jage_ios_rid maccatalyst-arm64)
elseif(JAGE_IOS_SDK STREQUAL "iphonesimulator")
    set(_jage_ios_rid iossimulator-arm64)
else()
    set(_jage_ios_rid ios-arm64)
endif()
jage_platform_descriptor(NAME ios DISPLAY_NAME iOS FAMILY mobile GRAPHICS metal SHADER_TARGET metal RUNTIME_IDENTIFIER ${_jage_ios_rid} WINDOWED)
