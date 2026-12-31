# The .NET 10 SDK and the NativeAOT packages, pinned and SHA-512 checked, fetched into
# JAGE_DEPS_DIR like Slang; NuGet restores only from the local feed built here (manual chapter 22, "Toolchain").
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/JageUserFolder.cmake")
set(JAGE_DOTNET_SDK_VERSION "10.0.405")  # a move checks scripting.core_compile_copy (CoreCompile copied in csharp/Directory.Build.props)
set(JAGE_DOTNET_RUNTIME_VERSION "10.0.16")
# the RIDs an Android client's C# compiles for, on the host that packs the APK
set(JAGE_DOTNET_ANDROID_RIDS android-arm64 android-arm)
# the RIDs of an iOS client's C#: device, simulator, Mac Catalyst, compiled on the Mac that makes the bundle
set(JAGE_DOTNET_IOS_RIDS ios-arm64 iossimulator-arm64 maccatalyst-arm64)
set(_jage_csharp_default ON)
if(JAGE_EXTERNAL_PLATFORM_REPLACES_OS_SOURCES OR ANDROID OR JAGE_IOS)
    set(_jage_csharp_default OFF)
endif()
option(JAGE_CSHARP "Build the C# surface and host CoreCLR (needs the pinned .NET SDK)" ${_jage_csharp_default})
option(JAGE_CSHARP_AOT "Build the NativeAOT player of the C# test game" ${JAGE_CSHARP})
set(JAGE_DOTNET_ROOT "" CACHE PATH "An installed .NET SDK ${JAGE_DOTNET_SDK_VERSION} to use instead of the pinned download")
# Android's C#: the NativeAOT runtime packs of android-arm64 and android-arm, whose cryptography is Android's own, compiled on any host by its own ILCompiler (manual 22, "Android")
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.android-arm64 c0d9f666e402498691a7a515ffe80102cd1ff46264b804abe6e221244d23bdff3747e9de1e6fa3c5516bcc221746653c433b875d6341582d206b6f7aa84686c5)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.android-arm 2446f7f7c5dcaf324323c2bdd6f982eb5b94a8b17e7ad9caff655a0576f3bd80471c94f91f2f1b2b42f94bed6de617deaa25787e1fee2060d6b56c180c1a63aa)
# iOS's C#: the NativeAOT runtime packs of the three iOS RIDs, compiled on a Mac by its own ILCompiler (manual 22, "iOS")
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.ios-arm64 de69d11f879ccec19140793ecd146caea8a167b63b466b0ae44acf904626cdb76501a69cac1b81a86a57d557f88568b9febfa4ec1b420e724453f92f442ead58)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.iossimulator-arm64 9c3c994284fc654842722dd8aa433cbf61aeaaf87f22a7428e041e7ed2e48fe76fcd17ac313997a841f7b9a425c866dbf95b8bdf73ae7a104aa7a0b195c8bbf0)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.maccatalyst-arm64 c34fbdde065864d9005d45e4d9018a096c89a6c3ed7c59cb7a3be1993c350387b06428a360a8cc2d614b17afaf8106bb1766ded041cc9ad71e632a9fad900167)

set(JAGE_DEPS_DIR "${JAGE_DEFAULT_DEPS_DIR}" CACHE PATH "Downloaded dependencies, shared by every preset")
function(_jage_fetch url file sha512)
    jage_record_dep_file("${file}" SHA512 "${sha512}")
    if(EXISTS "${file}")
        return()  # written only after its hash matched
    endif()
    message(STATUS "Fetching ${url}")
    jage_download("${url}" "${file}" SHA512 ${sha512} _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "download failed: ${url}: ${_st}")
    endif()
endfunction()

# The first file of a .NET notice is the licence whose heading the label names.
function(_jage_dotnet_notice licence notices)
    file(STRINGS "${licence}" heading LIMIT_COUNT 2)
    if(heading MATCHES "^The MIT License [(]MIT[)] *(;|$)")
        set(label MIT)
    elseif(heading MATCHES "^MICROSOFT SOFTWARE LICENSE TERMS *;MICROSOFT [.]NET LIBRARY *$")
        set(label "MICROSOFT .NET LIBRARY")
    else()
        message(FATAL_ERROR "Unrecognised .NET licence heading in ${licence}: ${heading}")
    endif()
    jage_third_party_notice(${ARGN} LICENSE "${label}" FILES "${licence}" "${notices}")
endfunction()

# Tools without a licence file declare an expression in the package manifest.
function(_jage_dotnet_tool_notice nuspec mit notices)
    file(STRINGS "${nuspec}" expression REGEX "<license ")
    string(STRIP "${expression}" expression)
    file(STRINGS "${mit}" heading LIMIT_COUNT 1)
    if(NOT expression STREQUAL "<license type=\"expression\">MIT</license>" OR NOT heading STREQUAL "The MIT License (MIT)")
        message(FATAL_ERROR "Expected an MIT declaration in ${nuspec} and the MIT text in ${mit}")
    endif()
    jage_third_party_notice(${ARGN} ENGINE_ONLY LICENSE MIT FILES "${mit}" "${notices}")
endfunction()

# jage_csharp_assemblies(<path>...): every .dll a directory builds into csharp/bin, the list scripting.csharp_pathmap reads (manual 22)
function(jage_csharp_assemblies)
    foreach(_path IN LISTS ARGN)
        file(RELATIVE_PATH _rel "${JAGE_BINARY_ROOT}/csharp/bin" "${_path}")
        if(_rel MATCHES "^[.][.]/" OR IS_ABSOLUTE "${_rel}" OR NOT _rel MATCHES "[.]dll$")
            message(FATAL_ERROR "jage_csharp_assemblies: ${_path} is no .dll below ${JAGE_BINARY_ROOT}/csharp/bin")
        endif()
        set_property(GLOBAL APPEND PROPERTY JAGE_CSHARP_ASSEMBLIES "${_rel}")
    endforeach()
endfunction()
# writes <build>/csharp/assemblies.txt on every configure, deferred to the end of the top-level file so every directory has declared
function(jage_write_csharp_assemblies)
    get_property(_all GLOBAL PROPERTY JAGE_CSHARP_ASSEMBLIES)
    list(REMOVE_DUPLICATES _all)
    list(SORT _all)
    list(JOIN _all "\n" _text)
    file(WRITE "${JAGE_BINARY_ROOT}/csharp/assemblies.txt" "${_text}\n")
endfunction()

if(JAGE_CSHARP OR ANDROID)
    set(JAGE_DOTNET_FEED "${JAGE_DEPS_DIR}/dotnet-feed-${JAGE_DOTNET_RUNTIME_VERSION}")
    if(ANDROID)
        set(_jage_android_rids "${JAGE_PLATFORM_RUNTIME_IDENTIFIER}")
    else()
        set(_jage_android_rids ${JAGE_DOTNET_ANDROID_RIDS})
    endif()
    set(_v "${JAGE_DOTNET_RUNTIME_VERSION}")
    foreach(_rid IN LISTS _jage_android_rids)
        set(_pkg "microsoft.netcore.app.runtime.nativeaot.${_rid}")
        _jage_fetch("https://api.nuget.org/v3-flatcontainer/${_pkg}/${_v}/${_pkg}.${_v}.nupkg" "${JAGE_DOTNET_FEED}/${_pkg}.${_v}.nupkg" "${_jage_pkg_${_pkg}}")
        # an Android client's library carries the Android runtime pack's code: its licence and notices from the package itself
        set(_jage_android_notices "${JAGE_BINARY_ROOT}/csharp/notices/${_pkg}.${_v}")
        jage_extract_files("the notices of ${_pkg}" "${JAGE_DOTNET_FEED}/${_pkg}.${_v}.nupkg" "${_jage_android_notices}"
            LICENSE.TXT THIRD-PARTY-NOTICES.TXT)
        jage_third_party_notice(NAME ".NET NativeAOT runtime pack for Android (${_rid})" VERSION ${_v} LICENSE MIT
            URL "https://www.nuget.org/packages/Microsoft.NETCore.App.Runtime.NativeAOT.${_rid}" USE "Android builds with C#, compiled into the game's library"
            RUNTIME_FEATURE csharp RUNTIME_PLATFORM android FILES "${_jage_android_notices}/LICENSE.TXT" "${_jage_android_notices}/THIRD-PARTY-NOTICES.TXT")
    endforeach()
endif()

# a Mac that builds C# carries the packs of all three iOS RIDs; an iOS tree fetches its own for the notices its runtime ships
set(_jage_ios_rids "")
if(JAGE_IOS)
    set(_jage_ios_rids "${JAGE_PLATFORM_RUNTIME_IDENTIFIER}")
elseif(JAGE_CSHARP AND CMAKE_HOST_APPLE)
    set(_jage_ios_rids ${JAGE_DOTNET_IOS_RIDS})
endif()
if(_jage_ios_rids)
    set(JAGE_DOTNET_FEED "${JAGE_DEPS_DIR}/dotnet-feed-${JAGE_DOTNET_RUNTIME_VERSION}")
    set(_jage_ios_notices "")
    foreach(_rid IN LISTS _jage_ios_rids)
        set(_pkg "microsoft.netcore.app.runtime.nativeaot.${_rid}")
        set(_v "${JAGE_DOTNET_RUNTIME_VERSION}")
        _jage_fetch("https://api.nuget.org/v3-flatcontainer/${_pkg}/${_v}/${_pkg}.${_v}.nupkg" "${JAGE_DOTNET_FEED}/${_pkg}.${_v}.nupkg" "${_jage_pkg_${_pkg}}")
        set(_dir "${JAGE_BINARY_ROOT}/csharp/notices/${_pkg}.${_v}")
        jage_extract_files("the notices of ${_pkg}" "${JAGE_DOTNET_FEED}/${_pkg}.${_v}.nupkg" "${_dir}" LICENSE.TXT THIRD-PARTY-NOTICES.TXT)
        # One entry covers the packs only while their texts agree.
        if(_jage_ios_notices)
            foreach(_file LICENSE.TXT THIRD-PARTY-NOTICES.TXT)
                file(SHA256 "${_jage_ios_notices}/${_file}" _first)
                file(SHA256 "${_dir}/${_file}" _current)
                if(NOT _first STREQUAL _current)
                    message(FATAL_ERROR "${_pkg} needs a separate .NET notice for its ${_file}")
                endif()
            endforeach()
        else()
            set(_jage_ios_notices "${_dir}")
        endif()
    endforeach()
    list(JOIN _jage_ios_rids ", " _jage_ios_rid_text)
    _jage_dotnet_notice("${_jage_ios_notices}/LICENSE.TXT" "${_jage_ios_notices}/THIRD-PARTY-NOTICES.TXT"
        NAME ".NET NativeAOT runtime packs for iOS" VERSION ${JAGE_DOTNET_RUNTIME_VERSION}
        URL https://www.nuget.org/packages/Microsoft.NETCore.App.Runtime.NativeAOT.ios-arm64 USE "iOS builds with C# (${_jage_ios_rid_text}), compiled into the game's library"
        RUNTIME_FEATURE csharp RUNTIME_PLATFORM ios)
endif()

# a web build's C# compiles on the build host with the same SDK (cmake/JageWebCSharp.cmake)
if(NOT JAGE_CSHARP AND NOT JAGE_WEB_CSHARP)
    return()
endif()
if(JAGE_WEB_CSHARP AND NOT JAGE_DOTNET_FEED)
    set(JAGE_DOTNET_FEED "${JAGE_DEPS_DIR}/dotnet-feed-${JAGE_DOTNET_RUNTIME_VERSION}")
endif()

if(EMSCRIPTEN)
    set(_jage_dotnet_processor "${CMAKE_HOST_SYSTEM_PROCESSOR}")
else()
    set(_jage_dotnet_processor "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(_jage_dotnet_processor MATCHES "arm64|aarch64|ARM64")
    set(_jage_arch arm64)
else()
    set(_jage_arch x64)
endif()
if(APPLE OR (EMSCRIPTEN AND CMAKE_HOST_APPLE))
    set(JAGE_DOTNET_RID "osx-${_jage_arch}")
elseif(WIN32 OR (EMSCRIPTEN AND CMAKE_HOST_WIN32))
    set(JAGE_DOTNET_RID "win-${_jage_arch}")
else()
    set(JAGE_DOTNET_RID "linux-${_jage_arch}")
endif()
set(_jage_sdk_sha512_osx-arm64 4930fde3d05c805ea811953d18fdad639dc5b06d865a24a5cbfa19552ec136b5cd30795d73c9cac5df4ec7e3f8c9236df154d2edb3ee3adbee0156f674cf4543)
set(_jage_sdk_sha512_osx-x64 7bfabbb3225bf94932bbc22e2bd736b4198c4411845de25e0f20c890acc018d3748932e243110a378d328e4fef46869e484d74078b180fbf596f5ded22db77e5)
set(_jage_sdk_sha512_linux-x64 04194d97c08e371b9a91fa0617ad23dc6b228d3f7c776201c01af1433d569f95f3f30c88c6617c3bbc70f54eb8b4c4333a8b02bdb3ec80fb684dce54e2a37da5)
set(_jage_sdk_sha512_linux-arm64 edd11c67120c01ca567547f5eaf018fbff6dad7f3bf09b2528b81f4e52c99aec931be3a486552578b988937ef3fabf7a097e9d9fdc91473c79503ae3cee8d7bb)
set(_jage_sdk_sha512_win-x64 0f6f74b00a3a610520f722ae54ef00fdd5039df797eae23f42ed705a0d7d156759ca4aedbf888f5039d60d75e9a547e330e03e3f73a567a06c519fb09237c282)
set(_jage_sdk_sha512_win-arm64 a96be4113967276934d3824b673339ed64eb1ec5420b101540453b7d47a235597885541de1cd0aba92d6b7ddb287d98681dbc9fa017cf431a66ec7dd20e6b8be)
# NuGet package SHA-512 from the nuget.org catalog (packageHash)
set(_jage_pkg_microsoft.dotnet.ilcompiler f483a2b39f4fd8ea55dda33e61bd8e2349c24322a97eda5a4d6ad0dbac9c6653a843b99e2c60646b8b1260256f916a3bf5aad6e261f59181791fcef4e90b208a)
set(_jage_pkg_microsoft.net.illink.tasks b2023cadc3f15cb00e3884aa214f9d91ea67a0871b95733c273b630c47976aecc1614e426b7a0ac4f39ecd9a9a77f4261ab8c5852e430b8dab3626ac8ce07caa)
set(_jage_pkg_runtime.osx-arm64.microsoft.dotnet.ilcompiler ca9c676f2e41a585878f608a048c31444fbb915cd127c874e53bb8e70a836ef2b929e798f2f4621e9976be005895d1b896f2f0dfd587690c6abadc743f864586)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.osx-arm64 2922f0821b4e246df5136feac2a142962a8aa1be46e5be5b447948041bb4c64bb68f484dd96cf232c466559057939e2420e1e9a5a8916a8a48447c3af3765282)
set(_jage_pkg_microsoft.netcore.app.runtime.osx-arm64 cdd420a0417cd6506e5d08174a9b6f2ceb115f3748f4f12eb6ff2e157e363738a528ffd86ae83eaf6d2e03509bac40b1c19ff0330862e94759d7bd5cca196732)
set(_jage_pkg_runtime.osx-x64.microsoft.dotnet.ilcompiler b8342dedecab6051a53b94c6174b83094e184455f40048694fa4ede2ad138a2dba16cab9bd29bd87508116452f7dd6c49f14aaaadf2a56465faa7c5df4c6dc22)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.osx-x64 7206184a0c689eb10d53cd494630d735bc863a31c90139965b87a2f4e1b769a56d3d37948b464a6bc319f13ede0bca0ad36f6dcadbb6173b52aacfe539a5e5dc)
set(_jage_pkg_microsoft.netcore.app.runtime.osx-x64 c5cb937e1f645ccfcc28aac05680bcdb0f99ca401cd4dcc8c5bf9ed655af5e603436f9d729e55781a39a826efc9e3f76bf0ca24382d5370a999b8dbb84ba1e82)
set(_jage_pkg_runtime.linux-x64.microsoft.dotnet.ilcompiler 803eed4775fe42171f78d4067e3b53ae16ffa99953bb58630019fc03a0d6d0bf1030471a1fe18ad3fd68d24c6f37657a6455046996537d3566f95f455ed73849)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.linux-x64 b357e49d9c985312c2e6c878196cecf8578110fcfcbe2908e2acb0ea104f74a006bb34c3ce5d3a72d17a4c6030bb3aaf0118bd07a454e44286973344d4474fc0)
set(_jage_pkg_microsoft.netcore.app.runtime.linux-x64 b4581ec53b743884f3505b4fd80cb8b3a00cc50e41536e4ce29ee23f965577778fa3ba91c7921b3824857962a1dfb890696b259950401bffb160ea7d7aa7d130)
set(_jage_pkg_runtime.linux-arm64.microsoft.dotnet.ilcompiler 51b808f1ab819d4153d192e5e77dd6e2e129ed38fea9babc8e34db9bbbbaee62c9f08a6031de5462bd3d5d4dc15e6a433c7fa93db52c466bbfda863ddff977a0)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.linux-arm64 6362c9845a21da67515bcb8a7bfd6866d748499a46df4aeb4fafa5e90062cce84206e651a52d225f5b31fcfcb3e8c039091a0cca6a9616088d788dcb55ae9b46)
set(_jage_pkg_microsoft.netcore.app.runtime.linux-arm64 720899c79ef1007b7f90e37fa3ea0c91303712668e336614485684e0e37c4d22ed6528e050f863e963876310d5c880b058dbfa7bee0e839ae7ab0be7f07262fb)
set(_jage_pkg_runtime.win-x64.microsoft.dotnet.ilcompiler 458fe77e44639755eb610a9df32047f94b104c758594e8998dc10bc0644922c1c357bc28f6461ad95cf88a72ec368a4708af90a07b422cd010da59be4421acc7)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.win-x64 e8a777ab496cc4ad58a559827bcff50bba53dcf7ac4f9b7988e57c8ed4eea09a4179d93da48f9bd976d20153df7df07c9be24b9a0ef25cad6b01dfc9d5b2e68b)
set(_jage_pkg_microsoft.netcore.app.runtime.win-x64 827548a84efcc434130d8be0b4f997783df862f3133ac344df53059a76130370be5ad7d6f3d64e75a35a4ac038e2ae5d289c3112dc72d562a0561250985c56f4)
set(_jage_pkg_runtime.win-arm64.microsoft.dotnet.ilcompiler a97b0e5ae480a537159a4fae8e3fab5d88de88e0c417a939a246374906a03b3895438ebf6fff6bbc01d15746d24f0a7266c50c6f7b8232deb99888c42d4c3011)
set(_jage_pkg_microsoft.netcore.app.runtime.nativeaot.win-arm64 a18ba54df6cb86243c493f3d479951c44bfdd1a3e3ca92c4a3f793888368fd65359801bdbc467cd062b0be4715787316acc293edef5b483bb59eb2665ff4381b)
set(_jage_pkg_microsoft.netcore.app.runtime.win-arm64 0513df0402dfec2d3f6eed0a7d57fd6c30b94d251cc7ea0bcb7b81ad220a3d0eede84ef3032520100cac348e8ce716ae4dda8faad4d14731df0ebd48c50b06c6)

if(JAGE_DOTNET_ROOT)
    if(NOT EXISTS "${JAGE_DOTNET_ROOT}/sdk/${JAGE_DOTNET_SDK_VERSION}")
        message(FATAL_ERROR "JAGE_DOTNET_ROOT ${JAGE_DOTNET_ROOT} has no SDK ${JAGE_DOTNET_SDK_VERSION}")
    endif()
    set(JAGE_DOTNET_HOME "${JAGE_DOTNET_ROOT}")
else()
    set(JAGE_DOTNET_HOME "${JAGE_DEPS_DIR}/dotnet-sdk-${JAGE_DOTNET_SDK_VERSION}-${JAGE_DOTNET_RID}")
    if(NOT EXISTS "${JAGE_DOTNET_HOME}/sdk/${JAGE_DOTNET_SDK_VERSION}")
        if(WIN32 OR (EMSCRIPTEN AND CMAKE_HOST_WIN32))
            set(_ext zip)
        else()
            set(_ext tar.gz)
        endif()
        set(_name "dotnet-sdk-${JAGE_DOTNET_SDK_VERSION}-${JAGE_DOTNET_RID}.${_ext}")
        # the download is 234 to 304 MB the extracted SDK no longer needs
        jage_fetch_archive(".NET SDK ${JAGE_DOTNET_SDK_VERSION}" "https://builds.dotnet.microsoft.com/dotnet/Sdk/${JAGE_DOTNET_SDK_VERSION}/${_name}" "${JAGE_DEPS_DIR}/${_name}"
            SHA512 ${_jage_sdk_sha512_${JAGE_DOTNET_RID}} "${JAGE_DOTNET_HOME}" "sdk/${JAGE_DOTNET_SDK_VERSION}" FLAT DELETE_ARCHIVE)
    endif()
    jage_record_dep_file("${JAGE_DOTNET_HOME}/sdk/${JAGE_DOTNET_SDK_VERSION}/dotnet.dll")
endif()
if(WIN32 OR (EMSCRIPTEN AND CMAKE_HOST_WIN32))
    set(JAGE_DOTNET "${JAGE_DOTNET_HOME}/dotnet.exe")
else()
    set(JAGE_DOTNET "${JAGE_DOTNET_HOME}/dotnet")
endif()
set(JAGE_NETHOST_DIR "${JAGE_DOTNET_HOME}/packs/Microsoft.NETCore.App.Host.${JAGE_DOTNET_RID}/${JAGE_DOTNET_RUNTIME_VERSION}/runtimes/${JAGE_DOTNET_RID}/native")
if(NOT EXISTS "${JAGE_NETHOST_DIR}/nethost.h")
    message(FATAL_ERROR "the .NET SDK at ${JAGE_DOTNET_HOME} has no nethost for ${JAGE_DOTNET_RID}")
endif()

# the local feed: every package a NativeAOT publish for this host, for Android and on a Mac for iOS restores
set(JAGE_DOTNET_PACKAGES "${JAGE_DEPS_DIR}/dotnet-packages-${JAGE_DOTNET_RUNTIME_VERSION}")
if(NOT EMSCRIPTEN)
    foreach(_pkg microsoft.dotnet.ilcompiler microsoft.net.illink.tasks runtime.${JAGE_DOTNET_RID}.microsoft.dotnet.ilcompiler
            microsoft.netcore.app.runtime.nativeaot.${JAGE_DOTNET_RID} microsoft.netcore.app.runtime.${JAGE_DOTNET_RID})
        set(_v ${JAGE_DOTNET_RUNTIME_VERSION})
        _jage_fetch("https://api.nuget.org/v3-flatcontainer/${_pkg}/${_v}/${_pkg}.${_v}.nupkg" "${JAGE_DOTNET_FEED}/${_pkg}.${_v}.nupkg" "${_jage_pkg_${_pkg}}")
    endforeach()
endif()

if(WIN32 AND NOT EMSCRIPTEN)
    set(_v "${JAGE_DOTNET_RUNTIME_VERSION}")
    set(_shared "${JAGE_DOTNET_HOME}/shared/Microsoft.NETCore.App/${_v}")
    file(GLOB _readers RELATIVE "${_shared}" "${_shared}/Microsoft.DiaSymReader.Native.*.dll")
    list(PREPEND _readers coreclr.dll)
    list(JOIN _readers ", " _examples)
    _jage_dotnet_notice("${JAGE_DOTNET_HOME}/LICENSE.txt" "${JAGE_DOTNET_HOME}/ThirdPartyNotices.txt"
        NAME ".NET runtime" VERSION ${_v} URL https://github.com/dotnet/runtime
        USE "Windows CoreCLR files under dotnet/host/fxr/ and dotnet/shared/Microsoft.NETCore.App/ (including ${_examples}). Text from .NET SDK ${JAGE_DOTNET_SDK_VERSION} LICENSE.txt"
        RUNTIME_FEATURE csharp RUNTIME_FILE dotnet/)
    jage_agreed_terms(TITLE ".NET" FILE dotnet.txt TEXT "${JAGE_DOTNET_HOME}/LICENSE.txt" COVERS dotnet/)

    set(_pkg "microsoft.netcore.app.runtime.nativeaot.${JAGE_DOTNET_RID}")
    set(_aot "${JAGE_BINARY_ROOT}/csharp/notices/${_pkg}.${_v}")
    jage_extract_files("the notices of ${_pkg}" "${JAGE_DOTNET_FEED}/${_pkg}.${_v}.nupkg" "${_aot}" LICENSE.TXT THIRD-PARTY-NOTICES.TXT)
    _jage_dotnet_notice("${_aot}/LICENSE.TXT" "${_aot}/THIRD-PARTY-NOTICES.TXT"
        NAME ".NET NativeAOT runtime pack for Windows (${JAGE_DOTNET_RID})" VERSION ${_v}
        URL "https://www.nuget.org/packages/Microsoft.NETCore.App.Runtime.NativeAOT.${JAGE_DOTNET_RID}"
        USE "Windows runtime compiled into game/JageGame.dll (NativeAOT pack LICENSE.TXT)"
        RUNTIME_FEATURE csharp RUNTIME_FILE game/JageGame.dll)

    set(_pkg "runtime.${JAGE_DOTNET_RID}.microsoft.dotnet.ilcompiler")
    set(_ilc "${JAGE_BINARY_ROOT}/csharp/notices/${_pkg}.${_v}")
    set(_nuspec "runtime.${JAGE_DOTNET_RID}.Microsoft.DotNet.ILCompiler.nuspec")
    jage_extract_files("the notices of ${_pkg}" "${JAGE_DOTNET_FEED}/${_pkg}.${_v}.nupkg" "${_ilc}" "${_nuspec}" THIRD-PARTY-NOTICES.TXT)
    _jage_dotnet_tool_notice("${_ilc}/${_nuspec}" "${_aot}/LICENSE.TXT" "${_ilc}/THIRD-PARTY-NOTICES.TXT"
        NAME ".NET ILCompiler tools for Windows (${JAGE_DOTNET_RID})" VERSION ${_v} URL "https://www.nuget.org/packages/${_pkg}"
        USE "NativeAOT build tools (${_nuspec} licence expression, MIT text from the NativeAOT pack)")
elseif(EMSCRIPTEN)
    _jage_dotnet_notice("${JAGE_DOTNET_HOME}/LICENSE.txt" "${JAGE_DOTNET_HOME}/ThirdPartyNotices.txt"
        NAME ".NET runtime" VERSION ${JAGE_DOTNET_RUNTIME_VERSION} URL https://github.com/dotnet/runtime
        USE "web C# build tools on the host" ENGINE_ONLY)
else()
    _jage_dotnet_notice("${JAGE_DOTNET_HOME}/LICENSE.txt" "${JAGE_DOTNET_HOME}/ThirdPartyNotices.txt"
        NAME ".NET runtime" VERSION ${JAGE_DOTNET_RUNTIME_VERSION} URL https://github.com/dotnet/runtime
        USE "builds with C# (CoreCLR in the editor, NativeAOT in games)" RUNTIME_FEATURE csharp)
endif()
if(EMSCRIPTEN AND JAGE_WEB_CSHARP)
    # The browser runtime and WebAssembly SDK tasks use the same release.
    set(JAGE_WEB_MONO_VERSION "${JAGE_DOTNET_RUNTIME_VERSION}")
    set(_jage_pkg_microsoft.netcore.app.runtime.mono.multithread.browser-wasm 225d0461ca43e7fb88f30b6e4b2a187bd0a44e7f8de965b25e876de7449ae47ded21b0ae6171d9dce6404a48f4fa511ac666e61269ba6d9d52c6a70756ddbf0e)
    set(_jage_pkg_microsoft.net.runtime.webassembly.sdk 793174b2541f5c201acfc6ab96edb0b3f46dfe1ee478e25e41230b1bc90bfa105d8ef5a41ae944f56214c33aa1c983b812c160230cd817930bc15bf7d6e501d7)
    set(_probe_microsoft.netcore.app.runtime.mono.multithread.browser-wasm runtimes/browser-wasm/native/libmonosgen-2.0.a)
    set(_probe_microsoft.net.runtime.webassembly.sdk tasks/net10.0/WasmAppBuilder.dll)
    set(_probe_microsoft.net.illink.tasks tools/net/illink.dll)
    foreach(_pkg microsoft.netcore.app.runtime.mono.multithread.browser-wasm microsoft.net.runtime.webassembly.sdk microsoft.net.illink.tasks)
        set(_file "${JAGE_DOTNET_FEED}/${_pkg}.${JAGE_WEB_MONO_VERSION}.nupkg")
        set(_url "https://api.nuget.org/v3-flatcontainer/${_pkg}/${JAGE_WEB_MONO_VERSION}/${_pkg}.${JAGE_WEB_MONO_VERSION}.nupkg")
        _jage_fetch("${_url}" "${_file}" "${_jage_pkg_${_pkg}}")
        jage_fetch_archive("${_pkg}" "${_url}" "${_file}" SHA512 "${_jage_pkg_${_pkg}}"
            "${JAGE_DEPS_DIR}/${_pkg}-${JAGE_WEB_MONO_VERSION}" "${_probe_${_pkg}}" FLAT)
    endforeach()
endif()
file(CONFIGURE OUTPUT "${JAGE_BINARY_ROOT}/csharp/NuGet.config" CONTENT [[<?xml version="1.0" encoding="utf-8"?>
<configuration>
  <packageSources>
    <clear />
    <add key="jage-pinned" value="@JAGE_DOTNET_FEED@" />
  </packageSources>
  <config>
    <add key="globalPackagesFolder" value="@JAGE_DOTNET_PACKAGES@" />
  </config>
</configuration>
]] @ONLY)
file(CONFIGURE OUTPUT "${JAGE_BINARY_ROOT}/jage-dotnet-root.txt" CONTENT "${JAGE_DOTNET_HOME}\n")

# the temp folder of the build's dotnet calls, kept with the build tree, and NuGet's scratch shared with the engine's calls in the user cache
# (platform::engine_cache_directory(), manual 01, "Temp folders")
set(JAGE_DOTNET_TEMP "${JAGE_BINARY_ROOT}/csharp/tmp")
file(MAKE_DIRECTORY "${JAGE_DOTNET_TEMP}")
if(CMAKE_HOST_APPLE)
    jage_user_folder(_jage_user_cache "$ENV{HOME}/Library/Caches")
elseif(CMAKE_HOST_WIN32 AND NOT "$ENV{LOCALAPPDATA}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}" _jage_user_cache)
    jage_user_folder(_jage_user_cache "${_jage_user_cache}")
    string(APPEND _jage_user_cache "/cache")
elseif(CMAKE_HOST_WIN32)
    # the engine's fallback without the variable: the known folder LocalAppData
    file(TO_CMAKE_PATH "$ENV{USERPROFILE}/AppData/Local" _jage_user_cache)
    jage_user_folder(_jage_user_cache "${_jage_user_cache}")
    string(APPEND _jage_user_cache "/cache")
elseif(NOT "$ENV{XDG_CACHE_HOME}" STREQUAL "")
    jage_user_folder(_jage_user_cache "$ENV{XDG_CACHE_HOME}")
else()
    jage_user_folder(_jage_user_cache "$ENV{HOME}/.cache")
endif()
file(TO_CMAKE_PATH "${_jage_user_cache}/nuget-scratch" JAGE_NUGET_SCRATCH)
# every dotnet call: scripting::dotnet_environment's set (ctest scripting.dotnet_environment), the engine's homes; ZERO_AR_DATE keeps the NativeAOT archive deterministic
set(JAGE_DOTNET_ENV TMPDIR=${JAGE_DOTNET_TEMP} TEMP=${JAGE_DOTNET_TEMP} TMP=${JAGE_DOTNET_TEMP} NUGET_SCRATCH=${JAGE_NUGET_SCRATCH} DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 DOTNET_GENERATE_ASPNET_CERTIFICATE=0 DOTNET_ADD_GLOBAL_TOOLS_TO_PATH=0 DOTNET_CLI_UI_LANGUAGE=en
    DOTNET_CLI_HOME=${JAGE_BINARY_ROOT}/csharp/home NUGET_PACKAGES=${JAGE_DOTNET_PACKAGES} DOTNET_ROOT=${JAGE_DOTNET_HOME}
    DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 MSBUILDDISABLENODEREUSE=1 DOTNET_MULTILEVEL_LOOKUP=0 ZERO_AR_DATE=1)
# PathMap comes from csharp/Directory.Build.props, JageSourceRoot adds the tree to it (manual 22)
set(JAGE_DOTNET_ARGS -c Release --nologo -v:minimal -nodeReuse:false -p:UseSharedCompilation=false -p:JageBuildRoot=${JAGE_BINARY_ROOT}
    -p:RestoreConfigFile=${JAGE_BINARY_ROOT}/csharp/NuGet.config -p:RestorePackagesPath=${JAGE_DOTNET_PACKAGES} -p:JageSourceRoot=${JAGE_ROOT})
message(STATUS "C#: .NET SDK ${JAGE_DOTNET_SDK_VERSION} at ${JAGE_DOTNET_HOME} (${JAGE_DOTNET_RID})")
