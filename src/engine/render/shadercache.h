#pragma once

#include <rhi/qrhi.h>
#include <rhi/qshader.h>

// The shaders the renderer bakes at runtime (node materials, particle graphs) reach QRhi as
// HLSL source on Direct3D 11, and QRhi compiles them with D3DCompile when their pipeline is
// created: on the GUI thread, seconds for a big one (a particle graph's simulation: ~10 s),
// at every launch. This compiles the HLSL once and keeps the bytecode (DXBC) on disk, keyed by
// the source: the next time the same shader comes back with its DXBC added, which QRhi uses
// instead of the source, so nothing is compiled.
//
// `shader` as it is on any other backend, when it has no HLSL 5.0, or already has DXBC. A
// failed compile leaves the shader as it is (QRhi compiles it again and reports the error).
// The cache: QStandardPaths::CacheLocation/shaders, the most recently used files kept.
QShader withCachedBytecode(QRhi *rhi, QShader shader);
