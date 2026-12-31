#!/usr/bin/env bash
# Installs the compiler and the CMake of the shipped Linux engine into the image of the Dockerfile beside this file: the versions written here and no others.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
LLVM='1:18.1.8~++20240731024919+3b5b5c1ec4a3-1~exp1~20240731145017.142'
LLVM_KEY=8b2a587ffd672c4687e7581dad4b2f6c1bb2ad6b480cd9771ba2ff48e0b8c75d
PACKAGES=(clang-18 lld-18 llvm-18)
stop() { echo "toolchain: $*" >&2; exit 1; }
tries() { "$HERE/tries.sh" "$@"; }

key=/etc/apt/trusted.gpg.d/llvm.asc
tries curl -fsSL --connect-timeout 30 --max-time 120 https://apt.llvm.org/llvm-snapshot.gpg.key -o "$key" || stop "apt.llvm.org gave no signing key"
echo "$LLVM_KEY  $key" | sha256sum --check --status || stop "the signing key of apt.llvm.org is not the one this image is made with"
echo "deb http://apt.llvm.org/bullseye/ llvm-toolchain-bullseye-18 main" > /etc/apt/sources.list.d/llvm.list
tries apt-get update -qq -o APT::Update::Error-Mode=any || stop "a package list was not loaded"
for package in "${PACKAGES[@]}"; do
    apt-cache madison "$package" | awk '{ print $3 }' | grep -qxF "$LLVM" || stop "apt.llvm.org no longer offers $package $LLVM, and the engine is built with no other compiler"
done
wanted=("${PACKAGES[@]/%/=$LLVM}" python3-venv mesa-vulkan-drivers)
tries apt-get install -y -qq --no-install-recommends --download-only "${wanted[@]}" || stop "the packages were not loaded"
apt-get install -y -qq --no-install-recommends "${wanted[@]}"
rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*.deb
for t in clang clang++ lld ld.lld llvm-objcopy llvm-strip llvm-ar llvm-ranlib; do ln -sf "/usr/lib/llvm-18/bin/$t" "/usr/local/bin/$t"; done
said=$(clang --version | head -1)
number=${LLVM#*:}
[ "$said" = "Debian clang version ${number/\~/ (})" ] || stop "the compiler is \"$said\" and not Clang $LLVM, with which the engine is built"

python3 -X utf8 -m venv /opt/cmake4
tries /opt/cmake4/bin/pip install --quiet --disable-pip-version-check --no-cache-dir --only-binary :all: --require-hashes -r "$HERE/cmake.txt" || stop "PyPI gave no CMake of the version and hash in cmake.txt"
ln -sf /opt/cmake4/bin/cmake /usr/local/bin/cmake
ln -sf /opt/cmake4/bin/ctest /usr/local/bin/ctest
want=$(sed -nE 's/^cmake==([0-9.]+).*/\1/p' "$HERE/cmake.txt")
said=$(cmake --version | head -1)
[ "$said" = "cmake version $want" ] || stop "\"$said\" is not CMake $want"

# Clang takes the headers and libraries of the runtime's GCC 14
printf -- '--gcc-install-dir=/usr/lib/gcc-14/lib/gcc/x86_64-linux-gnu/14\n' | tee /usr/lib/llvm-18/bin/clang.cfg > /usr/lib/llvm-18/bin/clang++.cfg
ln -sf /usr/lib/gcc/x86_64-linux-gnu/10/libgcc_s.so /usr/lib/gcc/x86_64-linux-gnu/10/libgcc_eh.a /usr/lib/gcc-14/lib/gcc/x86_64-linux-gnu/14/
