#include "engine/render/shadercache.h"
#include "engine/render/shadernames.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>

#include <atomic>
#include <mutex>
#include <thread>

#ifdef Q_OS_WIN
#include <d3dcompiler.h>
#endif

struct AsyncShader::Compile
{
    std::atomic<bool> done { false };
    QByteArray bytecode; // set before `done`; empty if the compile failed
    QString path;        // where it goes in the cache
    QByteArray entry;
};

namespace {

const QShaderKey HlslKey(QShader::HlslShader, QShaderVersion(50));
const QShaderKey DxbcKey(QShader::DxbcShader, QShaderVersion(50));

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

std::mutex &cacheMutex() // the renderers of a render farm bake on their own threads
{
    static std::mutex mutex;
    return mutex;
}

QString cacheDir()
{
    static const QString dir = [] {
        const QString d = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/shaders");
        QDir().mkpath(d);
        // Once per run: only the KeepFiles most recently used (a hit refreshes a file's time).
        const QFileInfoList files = QDir(d).entryInfoList({ QStringLiteral("*.dxbc") }, QDir::Files, QDir::Time);
        for (qsizetype i = KeepFiles; i < files.size(); ++i)
            QFile::remove(files[i].absoluteFilePath());
        return d;
    }();
    return dir;
}

// On the worker thread: touches nothing but its arguments.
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

AsyncShader::AsyncShader(QRhi *rhi, QShader baked)
    : m_shader(std::move(baked))
{
#ifdef Q_OS_WIN
    if (!rhi || rhi->backend() != QRhi::D3D11 || !m_shader.isValid())
        return;
    const QShaderCode hlsl = m_shader.shader(HlslKey);
    const char *profile = target(m_shader.stage());
    if (hlsl.shader().isEmpty() || !m_shader.shader(DxbcKey).shader().isEmpty() || !profile)
        return;

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView(CacheVersion));
    hash.addData(QByteArrayView(profile));
    hash.addData(hlsl.entryPoint());
    hash.addData(hlsl.shader());
    const QString path = cacheDir() + QLatin1Char('/') + QString::fromLatin1(hash.result().toHex()) + QStringLiteral(".dxbc");
    {
        std::lock_guard lock(cacheMutex());
        QFile file(path);
        // ReadWrite for setFileTime(), only when it's there (else it would create it).
        if (file.exists() && file.open(QIODevice::ReadWrite)) {
            const QByteArray bytecode = file.readAll();
            if (!bytecode.isEmpty()) {
                file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
                m_shader.setShader(DxbcKey, QShaderCode(bytecode, hlsl.entryPoint()));
                m_shader = withDxbcBindingMaps(std::move(m_shader)); // the HLSL's registers
                return;
            }
        }
    }
    m_compile = std::make_shared<Compile>();
    m_compile->path = path;
    m_compile->entry = hlsl.entryPoint();
    // Detached: closing Lune (or dropping the shader) never waits for it; the result is
    // simply not used.
    std::thread([compile = m_compile, source = hlsl.shader(), profile] {
        compile->bytecode = ::compile(source, compile->entry, profile);
        compile->done.store(true, std::memory_order_release);
    }).detach();
#else
    Q_UNUSED(rhi);
#endif
}

bool AsyncShader::ready()
{
    if (!m_compile)
        return true;
    if (!m_compile->done.load(std::memory_order_acquire))
        return false;
    if (!m_compile->bytecode.isEmpty()) {
        m_shader.setShader(DxbcKey, QShaderCode(m_compile->bytecode, m_compile->entry));
        m_shader = withDxbcBindingMaps(std::move(m_shader)); // the HLSL's registers
        std::lock_guard lock(cacheMutex());
        QSaveFile out(m_compile->path);
        if (out.open(QIODevice::WriteOnly)) {
            out.write(m_compile->bytecode);
            out.commit();
        }
    }
    m_compile.reset();
    return true;
}
