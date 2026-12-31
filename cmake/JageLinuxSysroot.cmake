# The files a link against the Steam Runtime's C library reads, as a sysroot (cmake -DDST=<player/runtime/sysroot> -P; manual 28, "Linux clients"):
# `jage build` links a game's C# against them, so a client keeps this glibc whatever Linux builds it. No header, no program, nothing of it in a game.
# linux-sysroot.sha256 names every file and pins its bytes to the packages of the SDK image tools/ci/steam-runtime/Dockerfile pins.
set(_list "${CMAKE_CURRENT_LIST_DIR}/linux-sysroot.sha256")
file(STRINGS "${_list}" _rows)
file(REMOVE_RECURSE "${DST}")
foreach(_row IN LISTS _rows)
    string(SUBSTRING "${_row}" 0 64 _hash)
    string(SUBSTRING "${_row}" 66 -1 _file)
    file(REAL_PATH "/${_file}" _real)
    if(NOT EXISTS "${_real}")
        message(FATAL_ERROR "JageLinuxSysroot: /${_file} is missing: the portable engine is built in the image of tools/ci/steam-runtime")
    endif()
    file(SHA256 "${_real}" _found)
    if(NOT _found STREQUAL _hash)
        message(FATAL_ERROR "JageLinuxSysroot: /${_file} is not the file ${_list} pins: build in the image of tools/ci/steam-runtime, or renew the list and the sources named in this script with the image")
    endif()
    get_filename_component(_folder "${DST}/${_file}" DIRECTORY)
    file(MAKE_DIRECTORY "${_folder}")
    file(COPY_FILE "${_real}" "${DST}/${_file}")
endforeach()
file(WRITE "${DST}/version.txt" "glibc 2.31\n")
file(MAKE_DIRECTORY "${DST}/licenses")
file(COPY_FILE /usr/share/common-licenses/LGPL-2.1 "${DST}/licenses/LGPL-2.1.txt")
file(COPY_FILE /usr/share/common-licenses/GPL-3 "${DST}/licenses/GPL-3.txt")
file(COPY_FILE /usr/share/doc/libc6/copyright "${DST}/licenses/glibc-copyright.txt")
file(COPY_FILE /usr/share/doc/libgcc-10-dev/copyright "${DST}/licenses/gcc-10-copyright.txt")
file(WRITE "${DST}/NOTICE.txt" "This folder holds unmodified files of the GNU C Library and of GCC's runtime. JAGE Engine's `jage build` links a Linux game against them; no game contains them.

GNU C Library (LGPL-2.1-or-later, licenses/LGPL-2.1.txt and licenses/glibc-copyright.txt)
  Debian packages libc6 and libc6-dev 2.31-13+deb11u14, source package glibc 2.31-13+deb11u14:
  https://snapshot.debian.org/package/glibc/2.31-13%2Bdeb11u14/

GCC runtime library (GPL-3.0-or-later WITH GCC-exception-3.1, licenses/GPL-3.txt and licenses/gcc-10-copyright.txt)
  packages libgcc-10-dev and libgcc-s1 10.3.0-3+steamrt3.1+bsrt3.1, source package gcc-10 10.3.0-3+steamrt3.1:
  https://repo.steampowered.com/steamrt3/apt/pool/main/g/gcc-10/

Both sources as Valve's Steam Runtime SDK 3.0.20261110.268881 was built from them:
  https://repo.steampowered.com/steamrt-images-sniper/snapshots/3.0.20261110.268881/sources/
")
