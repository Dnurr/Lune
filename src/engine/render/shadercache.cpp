#include "engine/render/shadercache.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>

#include <mutex>

#ifdef Q_OS_WIN
#include <d3dcompiler.h>
#endif

namespace {

#ifdef Q_OS_WIN
// Changes when the way the bytecode is made changes (target, flags): older files are then
// never found again, and go with the pruning.
constexpr char CacheVersion[] = "lune-dxbc-1";
constexpr qsizetype KeepFiles = 1000; // the most recently used; the rest is deleted at startup

const char *target(QShader::Stage stage)
{
    switch (stage) {
    case QShader::VertexStage: return "vs_5_0";
    case QShader::TessellationControlStage: return "hs_5_0";
    case QShader::TessellationEvaluationStage: return "ds_5_0";
    case QShader::GeometryStage: return "gs_5_0";
    case QShader::FragmentStage: return "ps_5_0";
    case QShader::ComputeStage: return "cs_5_0";
    }
    return nullptr;
}

QString cacheDir()
{
    static const QString dir = [] {
        const QString d = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/shaders");
        QDir().mkpath(d);
        // Once per run: only the KeepFiles most recently used (a hit refreshes a file's time).
        QFileInfoList files = QDir(d).entryInfoList({ QStringLiteral("*.dxbc") }, QDir::Files, QDir::Time);
        for (qsizetype i = KeepFiles; i < files.size(); ++i)
            QFile::remove(files[i].absoluteFilePath());
        return d;
    }();
    return dir;
}

QByteArray compile(const QByteArray &source, const QByteArray &entry, const char *profile)
{
    ID3DBlob *bytecode = nullptr;
    ID3DBlob *errors = nullptr;
    // Flags 0, like QRhi's own runtime compile: the same bytecode it would have made.
    const HRESULT hr = D3DCompile(source.constData(), size_t(source.size()), nullptr, nullptr, nullptr,
                                  entry.constData(), profile, 0, 0, &bytecode, &errors);
    QByteArray result;
    if (SUCCEEDED(hr) && bytecode)
        result = QByteArray(static_cast<const char *>(bytecode->GetBufferPointer()), qsizetype(bytecode->GetBufferSize()));
    if (bytecode)
        bytecode->Release();
    if (errors)
        errors->Release();
    return result;
}
#endif

} // namespace

QShader withCachedBytecode(QRhi *rhi, QShader shader)
{
#ifdef Q_OS_WIN
    if (!rhi || rhi->backend() != QRhi::D3D11 || !shader.isValid())
        return shader;
    const QShaderKey hlslKey(QShader::HlslShader, QShaderVersion(50));
    const QShaderKey dxbcKey(QShader::DxbcShader, QShaderVersion(50));
    const QShaderCode hlsl = shader.shader(hlslKey);
    const char *profile = target(shader.stage());
    if (hlsl.shader().isEmpty() || !shader.shader(dxbcKey).shader().isEmpty() || !profile)
        return shader;

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(CacheVersion));
    hash.addData(QByteArrayView(profile));
    hash.addData(hlsl.entryPoint());
    hash.addData(hlsl.shader());
    const QString path = cacheDir() + QLatin1Char('/') + QString::fromLatin1(hash.result().toHex()) + QStringLiteral(".dxbc");

    static std::mutex mutex; // the renderers of a render farm bake on their own threads
    QByteArray bytecode;
    {
        std::lock_guard lock(mutex);
        QFile file(path);
        // ReadWrite for setFileTime(), only when it's there (else it would create it).
        if (file.exists() && file.open(QIODevice::ReadWrite)) {
            bytecode = file.readAll();
            if (!bytecode.isEmpty())
                file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
        }
    }
    if (bytecode.isEmpty()) {
        bytecode = compile(hlsl.shader(), hlsl.entryPoint(), profile);
        if (bytecode.isEmpty())
            return shader;
        std::lock_guard lock(mutex);
        QSaveFile out(path);
        if (out.open(QIODevice::WriteOnly)) {
            out.write(bytecode);
            out.commit();
        }
    }
    shader.setShader(dxbcKey, QShaderCode(bytecode, hlsl.entryPoint()));
#else
    Q_UNUSED(rhi);
#endif
    return shader;
}
