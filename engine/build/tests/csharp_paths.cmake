# build.csharp_paths: a game assembly built under two build roots is byte-identical (the PathMap of csharp/Directory.Build.props).
foreach(n one two/deeper)
    file(REMOVE_RECURSE "${OUT}/${n}")
    execute_process(COMMAND ${CMAKE_COMMAND} -E env ${ENV} "${DOTNET}" build "${PROJECT}" -c Release --nologo -v:quiet -nodeReuse:false
        -p:UseSharedCompilation=false "-p:JageBuildRoot=${OUT}/${n}" "-p:JageGeneratedDir=${GENERATED}" "-p:RestoreConfigFile=${NUGET_CONFIG}"
        "-p:RestorePackagesPath=${PACKAGES}" -o "${OUT}/${n}/bin" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "dotnet build under ${OUT}/${n} failed: ${out}${err}")
    endif()
endforeach()
file(SHA256 "${OUT}/one/bin/TestGame.dll" a)
file(SHA256 "${OUT}/two/deeper/bin/TestGame.dll" b)
file(REMOVE_RECURSE "${OUT}")
if(NOT a STREQUAL b)
    message(FATAL_ERROR "TestGame.dll differs between two build roots: ${a} and ${b}")
endif()
message("TestGame.dll identical under two build roots: ${a}")
