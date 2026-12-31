# The toolchain of the shipped Linux engine and its players (manual 28, "Linux clients"): Valve's Steam Runtime 3 "sniper" SDK, whose glibc 2.31
# is the floor every result keeps, with the Clang and the CMake the tree needs. Pinned by digest: SDK 3.0.20261110.268881; toolchain.sh pins the rest. A
# change here is built by hand, loaded into every runner and pinned in run.sh (manual 01, "Steam Runtime images").
FROM registry.gitlab.steamos.cloud/steamrt/sniper/sdk@sha256:ee829e4437aa6470b1c094ce52b99f4723ac4b32ccd0c8e13e8750a9949d728c
COPY toolchain.sh tries.sh cmake.txt /opt/toolchain/
RUN bash /opt/toolchain/toolchain.sh
