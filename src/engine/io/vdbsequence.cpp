#include "vdbsequence.h"

#include <QDir>
#include <QFileInfo>
#include <QFloat16>
#include <QHash>
#include <QMutex>
#include <QRegularExpression>
#include <QSet>
#include <QThreadPool>
#include <QWaitCondition>
#include <cmath>
#include <list>

#include "engine/io/pipelinelibrary.h"

namespace
{
// "<anything><digits>.vdb": the digits are the frame number.
const QRegularExpression &numbered()
{
    static const QRegularExpression re(QStringLiteral("^(.*?)(\\d+)(\\.vdb)$"), QRegularExpression::CaseInsensitiveOption);
    return re;
}
} // namespace

QString VdbSequence::frameFile(const QString &file, int number)
{
    const QFileInfo info(file);
    const QRegularExpressionMatch m = numbered().match(info.fileName());
    if (!m.hasMatch())
        return file;
    const int width = int(m.captured(2).size());
    const QString digits = number < 0 ? QStringLiteral("-%1").arg(-number, width, 10, QLatin1Char('0'))
                                      : QStringLiteral("%1").arg(number, width, 10, QLatin1Char('0'));
    return info.dir().filePath(m.captured(1) + digits + m.captured(3));
}

int VdbSequence::frameNumber(const QString &file)
{
    const QRegularExpressionMatch m = numbered().match(QFileInfo(file).fileName());
    return m.hasMatch() ? m.captured(2).toInt() : -1;
}

bool VdbSequence::range(const QString &file, int *first, int *last)
{
    const QFileInfo info(file);
    const QRegularExpressionMatch m = numbered().match(info.fileName());
    if (!m.hasMatch())
        return false;
    const QString prefix = m.captured(1);
    bool any = false;
    const QStringList names = info.dir().entryList({ prefix + QStringLiteral("*.vdb") }, QDir::Files);
    for (const QString &name : names) {
        const QRegularExpressionMatch n = numbered().match(name);
        if (!n.hasMatch() || n.captured(1) != prefix)
            continue;
        const int number = n.captured(2).toInt();
        *first = any ? qMin(*first, number) : number;
        *last = any ? qMax(*last, number) : number;
        any = true;
    }
    return any;
}

VdbFramePtr VdbCache::read(const QString &path, int maxVoxels)
{
    auto frame = std::make_shared<VdbFrame>();
    frame->path = path;
    if (!QFileInfo::exists(path)) {
        frame->error = QStringLiteral("No file %1").arg(QDir::toNativeSeparators(path));
        return frame;
    }
    const PipelineLibrary &p = pipelineLibrary();
    if (!p.loaded) {
        frame->error = p.why;
        return frame;
    }
    char message[512] = {};
    LuneVdbVolume *v = p.vdbRead(QDir::toNativeSeparators(path).toUtf8().constData(), qMax(1, maxVoxels), message,
                                 int(sizeof(message)));
    if (!v) {
        frame->error = QString::fromUtf8(message);
        return frame;
    }
    frame->nx = v->nx;
    frame->ny = v->ny;
    frame->nz = v->nz;
    frame->step = v->step;
    frame->hasTemperature = v->hasTemperature != 0;
    frame->smokeGrid = QString::fromUtf8(v->smokeGrid);
    frame->temperatureGrid = QString::fromUtf8(v->temperatureGrid);
    frame->grids = QString::fromUtf8(v->grids);
    QMatrix4x4 m;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            m(r, c) = float(v->indexToWorld[r * 4 + c]);
    frame->indexToWorld = m;
    frame->voxelSize = QVector3D(m(0, 0), m(1, 0), m(2, 0)).length();
    const size_t voxels = size_t(v->nx) * size_t(v->ny) * size_t(v->nz);
    if (voxels > 0) {
        // Smoke and temperature into RGBA16F texels (the volume textures' format).
        std::vector<float> rgba(voxels * 4, 0.0f);
        for (size_t i = 0; i < voxels; ++i) {
            rgba[i * 4 + 0] = v->values[i * 2 + 0];
            rgba[i * 4 + 1] = v->values[i * 2 + 1];
        }
        frame->texels.resize(voxels * 4);
        qFloatToFloat16(reinterpret_cast<qfloat16 *>(frame->texels.data()), rgba.data(), qsizetype(rgba.size()));
    }
    p.vdbFree(v);
    return frame;
}

struct VdbCache::Private
{
    mutable QMutex mutex;
    QWaitCondition done;
    QThreadPool pool;
    quint64 budget = DefaultBudget;
    quint64 bytes = 0;
    struct Entry
    {
        VdbFramePtr frame;
        std::list<QString>::iterator use; // in `uses`: the most recent at the front
    };
    QHash<QString, Entry> frames;
    std::list<QString> uses;
    QSet<QString> reading;

    static QString key(const QString &path, int maxVoxels) { return path + QLatin1Char('|') + QString::number(maxVoxels); }

    // With the mutex held.
    void touch(Entry &e, const QString &key)
    {
        uses.erase(e.use);
        uses.push_front(key);
        e.use = uses.begin();
    }
    void insert(const QString &key, VdbFramePtr frame)
    {
        if (auto it = frames.find(key); it != frames.end()) {
            bytes -= it->frame->bytes();
            uses.erase(it->use);
            frames.erase(it);
        }
        uses.push_front(key);
        bytes += frame->bytes();
        frames.insert(key, { std::move(frame), uses.begin() });
        trim();
    }
    void trim()
    {
        // The newest one stays, whatever its size.
        while (bytes > budget && uses.size() > 1) {
            const QString oldest = uses.back();
            uses.pop_back();
            auto it = frames.find(oldest);
            if (it != frames.end()) {
                bytes -= it->frame->bytes();
                frames.erase(it);
            }
        }
    }
    void start(const QString &path, int maxVoxels)
    {
        const QString k = key(path, maxVoxels);
        if (frames.contains(k) || reading.contains(k))
            return;
        reading.insert(k);
        pool.start([this, path, maxVoxels, k] {
            VdbFramePtr frame = VdbCache::read(path, maxVoxels);
            QMutexLocker lock(&mutex);
            reading.remove(k);
            insert(k, std::move(frame));
            done.wakeAll();
        });
    }
};

VdbCache::VdbCache() : d(std::make_unique<Private>())
{
    // Reading is mostly decompression and I/O: two at a time keep up with playback without
    // taking the machine.
    d->pool.setMaxThreadCount(2);
}

VdbCache::~VdbCache()
{
    d->pool.waitForDone();
}

VdbCache &VdbCache::instance()
{
    static VdbCache cache;
    return cache;
}

VdbFramePtr VdbCache::frame(const QString &path, int maxVoxels, bool wait)
{
    const QString k = Private::key(path, maxVoxels);
    QMutexLocker lock(&d->mutex);
    if (auto it = d->frames.find(k); it != d->frames.end()) {
        d->touch(*it, k);
        return it->frame;
    }
    if (!wait) {
        d->start(path, maxVoxels);
        return nullptr;
    }
    if (d->reading.contains(k)) {
        while (d->reading.contains(k))
            d->done.wait(&d->mutex);
        if (auto it = d->frames.find(k); it != d->frames.end())
            return it->frame;
    }
    lock.unlock();
    VdbFramePtr frame = read(path, maxVoxels);
    lock.relock();
    d->insert(k, frame);
    return frame;
}

void VdbCache::prefetch(const QString &path, int maxVoxels)
{
    QMutexLocker lock(&d->mutex);
    d->start(path, maxVoxels);
}

void VdbCache::setBudget(quint64 bytes)
{
    QMutexLocker lock(&d->mutex);
    d->budget = bytes;
    d->trim();
}

quint64 VdbCache::bytes() const
{
    QMutexLocker lock(&d->mutex);
    return d->bytes;
}

void VdbCache::clear()
{
    QMutexLocker lock(&d->mutex);
    d->frames.clear();
    d->uses.clear();
    d->bytes = 0;
}
