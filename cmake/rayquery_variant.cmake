# The ray query variant of a compute shader (RtPathTracer): the same source with #version 460,
# GL_EXT_ray_query and LUNE_RAY_QUERY defined (raytrace.glsl then traces with ray queries).
# cmake -DIN=<shader> -DOUT=<variant> -P rayquery_variant.cmake
file(READ "${IN}" source)
string(REGEX REPLACE "^#version [0-9]+[^\n]*"
       "#version 460\n#extension GL_EXT_ray_query : require\n#define LUNE_RAY_QUERY 1" source "${source}")
file(WRITE "${OUT}" "${source}")
