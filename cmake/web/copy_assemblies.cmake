# The game's assemblies of a web build beside the runtime pack's framework (cmake/JageWebCSharp.cmake): every .dll the IL build wrote.
file(GLOB _dlls "${FROM}/*.dll")
file(COPY ${_dlls} DESTINATION "${TO}")
