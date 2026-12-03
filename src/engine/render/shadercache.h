#pragma once

#include <rhi/qrhi.h>
#include <rhi/qshader.h>

#include <memory>

// The shaders the renderer bakes at runtime (node materials, particle graphs) reach QRhi as
// HLSL source on Direct3D 11, and QRhi compiles them with D3DCompile when their pipeline is
// created: on the GUI thread, seconds for a big one (a particle graph's simulation: ~10 s).
// AsyncShader compiles the HLSL on a worker thread instead, and keeps the bytecode (DXBC) on
// disk, keyed by the source: the next time the same shader is ready at once. With its DXBC
// added QRhi uses that instead of the source, so creating the pipeline compiles nothing.
//
// On other backends, without HLSL 5.0, or with DXBC already, the shader is ready as baked. A
// failed compile leaves it as baked too (QRhi compiles it again and reports the error).
// The cache: QStandardPaths::CacheLocation/shaders, the most recently used files kept.
class AsyncShader
{
public:
    AsyncShader() = default;
    // The bytecode from the cache now, else a compile started on a worker thread.
    AsyncShader(QRhi *rhi, QShader baked);

    // True once the shader can be used (never blocks): then shader() has its bytecode. Call
    // it again on later frames while false. The finished compile is written to the cache here.
    bool ready();
    const QShader &shader() const { return m_shader; }

private:
    struct Compile; // the worker's result, shared with it (the worker is never waited for)
    QShader m_shader;
    std::shared_ptr<Compile> m_compile;
};
