# Runs after qsb on one .qsb (cmake -P, from add_custom_command(... APPEND) in CMakeLists.txt).
#
# qsb's PRECOMPILE gives fxc 30 seconds; a shader that takes longer (path_trace.comp: ~36 s at
# /O1) stays HLSL source in the .qsb, without an error, and Direct3D 11 compiles it at runtime,
# on the GUI thread, at every launch (the window frozen for half a minute). Here: if the .qsb
# still holds HLSL 50 and no DXBC, compile it with fxc with no time limit and add the DXBC
# (qsb -r), which QRhi's D3D11 backend prefers to the source. qsb -r gives the DXBC no native
# resource binding map: the renderer copies the HLSL's when it loads the shader
# (withDxbcBindingMaps() in shadernames.h), else Direct3D 11 binds by the wrong registers.
#
#   -DQSB=<qsb.exe> -DFXC=<fxc.exe> -DFILE=<the .qsb>
if(NOT EXISTS "${FILE}")
    message(FATAL_ERROR "precompile_hlsl: ${FILE} not found")
endif()
execute_process(COMMAND "${QSB}" --dump "${FILE}" OUTPUT_VARIABLE dump RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "precompile_hlsl: qsb --dump ${FILE} failed")
endif()
if(dump MATCHES "DXBC 50" OR NOT dump MATCHES "HLSL 50")
    return() # qsb precompiled it (or there's no HLSL): nothing to do
endif()
if(NOT FXC OR NOT EXISTS "${FXC}")
    message(WARNING "precompile_hlsl: ${FILE} has no DXBC and fxc wasn't found: Direct3D 11 will compile it at runtime")
    return()
endif()

set(hlsl "${FILE}.hlsl")
set(dxbc "${FILE}.dxbc")
execute_process(COMMAND "${QSB}" --extract hlsl,50 -o "${hlsl}" "${FILE}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "precompile_hlsl: extracting the HLSL of ${FILE} failed")
endif()
get_filename_component(name "${FILE}" NAME)
message(STATUS "precompile_hlsl: ${name}: fxc took over qsb's 30 s, compiling without a time limit")
execute_process(COMMAND "${FXC}" /nologo /E main /T cs_5_0 /O1 /Fo "${dxbc}" "${hlsl}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "precompile_hlsl: fxc failed on ${FILE}:\n${err}")
endif()
execute_process(COMMAND "${QSB}" -r "dxbc,50,${dxbc}" -o "${FILE}" "${FILE}" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "precompile_hlsl: adding the DXBC to ${FILE} failed")
endif()
file(REMOVE "${hlsl}" "${dxbc}")
