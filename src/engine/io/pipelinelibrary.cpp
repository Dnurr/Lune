#include "pipelinelibrary.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLibrary>
#include <type_traits>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
PipelineLibrary load()
{
    PipelineLibrary p;
    // Never unloaded: the functions stay valid for the whole process.
    static QLibrary library;
    // In pipeline/ next to the executable, with the libraries it links. Windows looks for those
    // in the DLL's own folder only when asked (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR), which QLibrary
    // doesn't: loaded here first, QLibrary then finds it loaded.
    const QString path = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("pipeline/lune_pipeline"));
#ifdef Q_OS_WIN
    const QString dll = QDir::toNativeSeparators(path + QStringLiteral(".dll"));
    HMODULE preload = LoadLibraryExW(reinterpret_cast<const wchar_t *>(dll.utf16()), nullptr,
                                     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#endif
    library.setFileName(path);
    const bool loaded = library.load();
#ifdef Q_OS_WIN
    if (preload)
        FreeLibrary(preload); // QLibrary holds its own reference
#endif
    if (!loaded) {
        p.why = QFileInfo::exists(path + QStringLiteral(".dll"))
                    ? QStringLiteral("lune_pipeline.dll didn't load (%1).").arg(library.errorString())
                    : QStringLiteral("This Lune was built without OpenVDB and Alembic (third_party/vcpkg-pipeline, "
                                     "see docs/rendering.md, \"Simulation export\").");
        return p;
    }
    auto version = reinterpret_cast<LunePipelineVersionFn>(library.resolve("lune_pipeline_version"));
    if (!version || version() != LUNE_PIPELINE_VERSION) {
        p.why = QStringLiteral("lune_pipeline.dll is from another build of Lune.");
        library.unload();
        return p;
    }
    bool all = true;
    auto get = [&](auto &fn, const char *name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(library.resolve(name));
        all = all && fn != nullptr;
    };
    get(p.libraries, "lune_pipeline_libraries");
    get(p.vdbWrite, "lune_vdb_write");
    get(p.abcOpen, "lune_abc_open");
    get(p.abcAddObject, "lune_abc_add_object");
    get(p.abcWriteMesh, "lune_abc_write_mesh");
    get(p.abcWriteTransform, "lune_abc_write_transform");
    get(p.abcAddCamera, "lune_abc_add_camera");
    get(p.abcWriteCamera, "lune_abc_write_camera");
    get(p.abcClose, "lune_abc_close");
    get(p.vdbRead, "lune_vdb_read");
    get(p.vdbFree, "lune_vdb_free");
    get(p.abcReadOpen, "lune_abc_read_open");
    get(p.abcReadObjectCount, "lune_abc_read_object_count");
    get(p.abcReadObject, "lune_abc_read_object");
    get(p.abcReadTimeRange, "lune_abc_read_time_range");
    get(p.abcReadTransform, "lune_abc_read_transform");
    get(p.abcReadMesh, "lune_abc_read_mesh");
    get(p.abcFreeMesh, "lune_abc_free_mesh");
    get(p.abcReadCamera, "lune_abc_read_camera");
    get(p.abcReadClose, "lune_abc_read_close");
    if (!all) {
        p = PipelineLibrary();
        p.why = QStringLiteral("lune_pipeline.dll lacks some functions.");
        library.unload();
        return p;
    }
    p.loaded = true;
    return p;
}
} // namespace

const PipelineLibrary &pipelineLibrary()
{
    static const PipelineLibrary library = load(); // thread-safe initialization
    return library;
}
