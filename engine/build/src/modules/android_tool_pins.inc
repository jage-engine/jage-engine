// The Android module's archives per host: file, size, SHA-256 and unpacked bytes of each publisher's file (manual 28, "Platform modules").

constexpr std::string_view kBuildToolsUnix[] = {"aapt2", "zipalign", "lib/d8.jar", "lib/apksigner.jar"};
constexpr std::string_view kBuildToolsWindows[] = {"aapt2.exe", "zipalign.exe", "lib/d8.jar", "lib/apksigner.jar"};
constexpr std::string_view kPlatformFiles[] = {"android.jar"};
constexpr std::string_view kAdbUnix[] = {"adb"};
constexpr std::string_view kAdbWindows[] = {"adb.exe"};
constexpr std::string_view kNdkMacos[] = {"toolchains/llvm/prebuilt/darwin-x86_64/bin/clang", "toolchains/llvm/prebuilt/darwin-x86_64/bin/llvm-objcopy"};
constexpr std::string_view kNdkLinux[] = {"toolchains/llvm/prebuilt/linux-x86_64/bin/clang", "toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objcopy"};
constexpr std::string_view kNdkWindows[] = {"toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe", "toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-objcopy.exe"};
constexpr std::string_view kJdkUnix[] = {"bin/java", "bin/javac", "bin/keytool"};
constexpr std::string_view kJdkWindows[] = {"bin/java.exe", "bin/javac.exe", "bin/keytool.exe"};
constexpr std::string_view kBundletoolFiles[] = {"bundletool-all-1.18.3.jar"};

constexpr ToolArchive kBuildToolsArchives[] = {
    {"macos-arm64", "https://dl.google.com/android/repository/build-tools_r36_macosx.zip", "build-tools_r36_macosx.zip", "04e7f3a72044de4926fa038fa0e251a37bba1e1c3fb8beab6f8401bfd9eb4bf3", 79121749, 197088898, "zip", 1, "", kBuildToolsUnix},
    {"linux-x64", "https://dl.google.com/android/repository/build-tools_r36_linux.zip", "build-tools_r36_linux.zip", "5d9ac77fb6ff43d9da518a337b4fcf8f9097113df531d99ccefe80ef7ce8250b", 63737259, 153141817, "zip", 1, "", kBuildToolsUnix},
    {"windows-x64", "https://dl.google.com/android/repository/build-tools_r36_windows.zip", "build-tools_r36_windows.zip", "aa1095cb14d83e483818a748a2c06faaeb8e601561b06a356a119a1b2ca280d3", 58699878, 143241305, "zip", 1, "", kBuildToolsWindows},
};
constexpr ToolArchive kPlatformArchives[] = {
    {"", "https://dl.google.com/android/repository/platform-36_r02.zip", "platform-36_r02.zip", "37607369a28c5b640b3a7998868d45898ebcb777565a0e85f9acf36f29631d2e", 65878410, 106177284, "zip", 1, "", kPlatformFiles},
};
constexpr ToolArchive kPlatformToolsArchives[] = {
    {"macos-arm64", "https://dl.google.com/android/repository/platform-tools_r37.0.3-darwin.zip", "platform-tools_r37.0.3-darwin.zip", "df21339b9371fef9b19264404338dc686f59a88a1dce634b963da344909001d6", 16597626, 40235542, "zip", 1, "", kAdbUnix},
    {"linux-x64", "https://dl.google.com/android/repository/platform-tools_r37.0.3-linux.zip", "platform-tools_r37.0.3-linux.zip", "214548146cadb2ca3508143d8a1d4be4c59de5bb837253e3ede89ed74cf450d1", 9571024, 22869813, "zip", 1, "", kAdbUnix},
    {"windows-x64", "https://dl.google.com/android/repository/platform-tools_r37.0.3-win.zip", "platform-tools_r37.0.3-win.zip", "89d108360a3bf2924d3bea837239edaccc22fd6ff5befd3787c4348a9fe4f09d", 8188601, 17857924, "zip", 1, "", kAdbWindows},
};
constexpr ToolArchive kNdkArchives[] = {
    {"macos-arm64", "https://dl.google.com/android/repository/android-ndk-r30-darwin.zip", "android-ndk-r30-darwin.zip", "d125634de97b26deb1e1bb1a562f9d839aa5803d1784a1e414485f5ccbe6739f", 974984488, 2987419829, "zip", 1, "", kNdkMacos},
    {"linux-x64", "https://dl.google.com/android/repository/android-ndk-r30-linux.zip", "android-ndk-r30-linux.zip", "753611f410d002cfcd3f3dc2ef49aad532089d3180b436c060a90bf0fcb64df2", 738633529, 2347519582, "zip", 1, "", kNdkLinux},
    {"windows-x64", "https://dl.google.com/android/repository/android-ndk-r30-windows.zip", "android-ndk-r30-windows.zip", "b830098aaf18b67a42eb831c404e15e5f2990a474f054ac145b0bc957ac6d729", 727980788, 2158087806, "zip", 1, "", kNdkWindows},
};
constexpr ToolArchive kJdkArchives[] = {
    {"macos-arm64", "https://github.com/adoptium/temurin25-binaries/releases/download/jdk-25.0.5.1%2B2/OpenJDK25U-jdk_aarch64_mac_hotspot_25.0.5.1_2.tar.gz", "OpenJDK25U-jdk_aarch64_mac_hotspot_25.0.5.1_2.tar.gz", "248353ea41be39d5d2c1c67c7ce0ae4d1668966aacd0c5308464bc1be42f677b", 136452381, 307813618, "tar.gz", 1, "Contents/Home", kJdkUnix},
    {"linux-x64", "https://github.com/adoptium/temurin25-binaries/releases/download/jdk-25.0.5.1%2B2/OpenJDK25U-jdk_x64_linux_hotspot_25.0.5.1_2.tar.gz", "OpenJDK25U-jdk_x64_linux_hotspot_25.0.5.1_2.tar.gz", "760f91b22c3efc9bd1b64ff950598231be82928cc807e30691a0e7a2995a62c0", 141362230, 316675383, "tar.gz", 1, "", kJdkUnix},
    {"windows-x64", "https://github.com/adoptium/temurin25-binaries/releases/download/jdk-25.0.5.1%2B2/OpenJDK25U-jdk_x64_windows_hotspot_25.0.5.1_2.zip", "OpenJDK25U-jdk_x64_windows_hotspot_25.0.5.1_2.zip", "849d380ab0a64d9098e7d3a2de28beb73841c3b255c8284f019ccd8748c5eb5b", 141295462, 304162101, "zip", 1, "", kJdkWindows},
};
constexpr ToolArchive kBundletoolArchives[] = {
    {"", "https://github.com/google/bundletool/releases/download/1.18.3/bundletool-all-1.18.3.jar", "bundletool-all-1.18.3.jar", "a099cfa1543f55593bc2ed16a70a7c67fe54b1747bb7301f37fdfd6d91028e29", 32520401, 32520401, "file", 0, "", kBundletoolFiles},
};

constexpr ToolVersionKey kBuildToolsKeys[] = {{"source.properties", "Pkg.Revision", "36.0.0"}};
constexpr ToolVersionKey kPlatformKeys[] = {{"source.properties", "AndroidVersion.ApiLevel", "36"}, {"source.properties", "Pkg.Revision", "2"}};
constexpr ToolVersionKey kPlatformToolsKeys[] = {{"source.properties", "Pkg.Revision", "37.0.3"}};
constexpr ToolVersionKey kNdkKeys[] = {{"source.properties", "Pkg.BaseRevision", "30.0.16248370"}};
constexpr ToolVersionKey kJdkKeys[] = {{"release", "JAVA_VERSION", "25.0.5.1"}, {"release", "SEMANTIC_VERSION", "25.0.5.1+2"}};

constexpr ToolPart kParts[] = {
    {"build-tools", "Android SDK build-tools", "36.0.0", "android-sdk-license", "android-sdk/build-tools/36.0.0", kBuildToolsArchives, kBuildToolsKeys, false},
    {"platform", "Android SDK platform", "36.2", "android-sdk-license", "android-sdk/platforms/android-36", kPlatformArchives, kPlatformKeys, false, true},
    {"platform-tools", "Android SDK platform-tools (adb)", "37.0.3", "android-sdk-license", "android-sdk/platform-tools", kPlatformToolsArchives, kPlatformToolsKeys, false, true},
    {"ndk", "Android NDK", "30.0.16248370", "android-sdk-license", "android-sdk/ndk/30.0.16248370", kNdkArchives, kNdkKeys, true},
    {"jdk", "Eclipse Temurin JDK", "25.0.5.1+2", "temurin-gpl2-classpath", "jdk/temurin-25.0.5.1+2", kJdkArchives, kJdkKeys, false},
    {"bundletool", "bundletool (Android store bundles)", "1.18.3", "apache-2.0", "bundletool/1.18.3", kBundletoolArchives, {}, false, false, true},
};

constexpr ToolLicence kLicences[] = {
    {"android-sdk-license", "Android Software Development Kit License Agreement", "https://developer.android.com/studio/terms", true},
    {"temurin-gpl2-classpath", "GNU General Public License, version 2, with the Classpath Exception (Eclipse Temurin)", "https://adoptium.net/docs/faq/", false},
    {"apache-2.0", "Apache License 2.0 (bundletool)", "https://github.com/google/bundletool/blob/1.18.3/LICENSE", false},
};
