#!/usr/bin/env bash
# What a Windows machine of GitHub gets before a build, from the checkout in Git's shell: CMake, the compiler and sccache at one version each,
# checked by their hashes. The steps after it find CMake and sccache on the PATH, the compiler's folder in LLVM and Visual Studio's setup in VCVARS.
set -euo pipefail

tries="$PWD/tools/ci/steam-runtime/tries.sh"
bash "$tries" python -m pip install --quiet --only-binary :all: --require-hashes -r tools/ci/steam-runtime/cmake.txt
python -c "import cmake; print(cmake.CMAKE_BIN_DIR)" >> "$GITHUB_PATH"
studio=$("/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe" -latest -property installationPath)
printf 'VCVARS=%s\\VC\\Auxiliary\\Build\\vcvars64.bat\n' "$studio" >> "$GITHUB_ENV"
# the compiler of the release, not the machine's own
llvm=clang+llvm-23.1.3-x86_64-pc-windows-msvc
bash "$tries" curl -sSfL -o "$RUNNER_TEMP/llvm.tar.zst" "https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.3/${llvm/+/%2B}.tar.zst"
cd "$RUNNER_TEMP"
echo "7e69dc07a4536b79ff24a651a2611990bf8eaab17ea560f1092707c4f31ba01d  llvm.tar.zst" | sha256sum -c -
mkdir llvm
zstd -dc --long=31 llvm.tar.zst | tar -xf - -C llvm --strip-components=1 --wildcards "$llvm/bin/*" "$llvm/lib/clang/*"
rm llvm.tar.zst
echo "LLVM=$(cygpath -w "$PWD/llvm/bin")" >> "$GITHUB_ENV"
sccache="sccache-v0.23.0-x86_64-pc-windows-msvc"
bash "$tries" curl -sSfL -o sccache.tar.gz "https://github.com/mozilla/sccache/releases/download/v0.23.0/$sccache.tar.gz"
echo "46af930d69ee37e5a2153813d726b77597517c77a01d0744c56e2d19a4e7bc9d  sccache.tar.gz" | sha256sum -c -
tar -xzf sccache.tar.gz "$sccache/sccache.exe"
cygpath -w "$PWD/$sccache" >> "$GITHUB_PATH"
