#pragma once

#include <rhi/qshader.h>

// SPIRV-Cross renames uniform block members named like GLSL built-in functions in the GLSL it
// writes (a member `step` becomes `_step`), but the shader's reflection keeps the original
// name. Qt's OpenGL backend sets uniform blocks member by member, looking each one up by its
// reflected name: a renamed member is never found and reads as 0. Struct members don't clash
// with functions, so this puts the reflected names back in every GLSL variant of `shader`
// (other variants are left as they are). Every shader the renderer loads or bakes goes
// through it; it also calls withDxbcBindingMaps().
QShader withReflectedMemberNames(QShader shader);

// Direct3D 11 binds resources by the registers in a variant's native resource binding map,
// and without one takes the GLSL binding numbers as registers (wrong ones: SPIRV-Cross numbers
// the registers of each kind from 0; a sampler past 15 is refused). Bytecode added after qsb
// has none: precompile_hlsl.cmake's `qsb -r`, and AsyncShader. This gives each DXBC variant
// without a map the map of the HLSL it was compiled from (the same registers).
QShader withDxbcBindingMaps(QShader shader);
