#pragma once

#include <QMatrix4x4>
#include <QString>
#include <QtGlobal>
#include <memory>
#include <vector>

// OpenVDB files read for a Fluid Volume in File mode (FluidVolume::File; docs/rendering.md,
// "VDB import"): a sequence of files, one per frame, as Houdini writes them ("pyro.0001.vdb",
// "pyro.0002.vdb", ...), each turned into what FluidSystem draws.

// A frame of a sequence: the smoke and the temperature on a dense grid (lune_vdb_read(): over
// the smoke grid's active voxels, averaged down to at most a voxel limit along the longest axis).
struct VdbFrame
{
    QString path;
    int nx = 0, ny = 0, nz = 0;         // 0: no smoke in this frame (or no file: see `error`)
    QMatrix4x4 indexToWorld;            // voxel (i, j, k) -> world, its center
    float voxelSize = 0.0f;             // world units (the grid's first axis)
    int step = 1;                       // the file's voxels per voxel here, along each axis
    bool hasTemperature = false;
    // RGBA16F texels, nx * ny * nz * 4 halves (smoke, temperature, 0, 0), x fastest, then y, z.
    std::vector<quint16> texels;
    QString smokeGrid, temperatureGrid, grids;
    QString error;                      // why it couldn't be read ("" when it was)
    quint64 bytes() const { return quint64(texels.size()) * 2 + 256; }
};
using VdbFramePtr = std::shared_ptr<const VdbFrame>;

namespace VdbSequence
{
// The file of frame `number` in the sequence `file` belongs to: the digits right before ".vdb"
// replaced by `number`, as many digits as there were (at least). A name without such digits is
// a single file, the same at every frame.
QString frameFile(const QString &file, int number);
// The number in a sequence file's name (-1: none, a single file).
int frameNumber(const QString &file);
// The sequence's first and last numbers on disk (false: none found). A single file: false.
bool range(const QString &file, int *first, int *last);
} // namespace VdbSequence

// The frames read, shared by every FluidSystem of the process, within a memory budget (the
// least recently used dropped first). Reading happens on worker threads: frame() returns what's
// there and starts reading what isn't.
class VdbCache
{
public:
    static constexpr quint64 DefaultBudget = 2048ull * 1024 * 1024;

    static VdbCache &instance();

    // The frame of `path` at `maxVoxels` (along the longest axis), if read; otherwise null, and
    // it's read in the background (a missing or unreadable file gives a frame with `error`).
    // `wait`: read it now on this thread instead (command line, tests).
    VdbFramePtr frame(const QString &path, int maxVoxels, bool wait = false);
    // Starts reading these in the background, if they aren't there or on their way.
    void prefetch(const QString &path, int maxVoxels);
    void setBudget(quint64 bytes);
    quint64 bytes() const;
    void clear();

    // Reads one file now (any thread): what frame() does in the background.
    static VdbFramePtr read(const QString &path, int maxVoxels);

private:
    VdbCache();
    ~VdbCache();
    struct Private;
    std::unique_ptr<Private> d;
};
