#pragma once

#include <QString>
#include <QtGlobal>
#include <vector>

#include "materialcompiler.h"
#include "nodegraph.h"
#include "nodelibrary.h"

// Particle graphs: what acts on an emitter's particles, as a node graph of its own
// (ParticleEmitter::graph), compiled into the simulation shader.
//
// The graph ends in a Particle Output, whose input is the acceleration (units / s^2) the
// particle gets at each step. Force nodes (particle_nodes.glsl, the author's) take the
// acceleration so far and add their own, so they chain: Scene Forces -> Vortex -> Output.
// Inputs can read the particle being simulated with expr(): `p` (Particle), `s` (Step) and
// `time` are in scope.
//
// Built-in nodes:
//   Scene Forces   every Force component of the scene (the default graph has just this, so an
//                  emitter without a graph behaves as before graphs)
//   Object         an entity of the scene, followed through the simulation: its position and
//                  axes at each step, to put a force on it (e.g. a vortex around a moving object)
//   Curve          a curve entity, followed like an Object: per particle, the curve's nearest
//                  point, the direction along it there, how far along (0..1) and how far away
//                  (curveNearest() in particles.comp, over the curve's samples)
//   To Smoke       in the chain like a force: the particles feed a Fluid Volume's smoke (as a
//                  source of its simulation, or as the smoke itself in Particles mode, see
//                  FluidSystem); settings, not inputs (Smoke below)
//   To Liquid      in the chain like a force (the acceleration passes through): the particles
//                  are drawn as a liquid, one smooth surface of drops (LiquidRenderer) with a
//                  material of the scene on it, as a mesh would have (Liquid below). Settings,
//                  not inputs: editing them never simulates again
//
// compile() gives
//
//   vec3 graphAcceleration(Particle p, Step s, float time)
//   {
//       mat4 n4_m = forces[s.objects.x + 0u].transform;   // Object (slot 0)
//       vec3 n4_position = n4_m[3].xyz; ...
//       vec3 n2_result;
//       node_vortex(vec3(0.0), (p.position.xyz), n4_position, graphParams[0].x, ..., n2_result);
//       return n2_result;
//   }
//
// with the library's node functions before it; it replaces the default graphAcceleration()
// between the markers in particles.comp. Unlinked values read graphParams[] (SimBuf), so
// editing one doesn't compile anything again. Object slots: the CPU puts each referenced
// entity's transform, per step, after that step's forces (Step.objects).
namespace ParticleGraph
{
constexpr int MaxParams = 32;  // must match MAX_GRAPH_PARAMS in particles.comp
constexpr int MaxObjects = 8;
constexpr int MaxCurves = 8;
inline const QString BeginMarker = QStringLiteral("//@graph-begin");
inline const QString EndMarker = QStringLiteral("//@graph-end");

// How a liquid emitter's particles are drawn (the To Liquid node's settings).
struct Liquid
{
    bool enabled = false;          // the graph has a To Liquid node in its chain
    quint64 material = 0;          // the scene material on the surface (MaterialId; 0: plain water)
    float radius = 0.05f;          // the drops' radius (world units); 0: half the particle's size
    float smoothing = 1.0f;        // the smoothing filter's width, in drop radii

    bool operator==(const Liquid &) const = default;
};

// How a smoke emitter's particles feed a Fluid Volume (the To Smoke node's settings).
struct Smoke
{
    bool enabled = false;       // the graph has a To Smoke node in its chain
    quint64 volume = 0;         // the Fluid Volume entity (0: none)
    float density = 1.0f;       // smoke per particle (per second when simulated)
    float temperature = 0.0f;   // heat per particle, the same way
    float velocity = 0.5f;      // share of the particle's velocity given to the gas (0..1)
    float radius = 0.0f;        // reach of a particle's smoke (world units); 0: half its size

    bool operator==(const Smoke &) const = default;
};

struct Compiled
{
    QString code;                       // replaces the default graphAcceleration(); empty on error
    std::vector<MaterialParam> params;  // graphParams[i] <- params[i]
    std::vector<quint64> objects;       // object slot i <- this entity (0: none, identity)
    std::vector<quint64> curves;        // curve slot i <- this curve entity (0: none, no samples)
    Liquid liquid;                      // To Liquid's settings (enabled: there is one)
    Smoke smoke;                        // To Smoke's settings (enabled: there is one)
    QString error;

    bool ok() const { return error.isEmpty(); }
};

Compiled compile(const NodeGraph &graph, const NodeLibrary &library);

// A new emitter graph: Scene Forces into the Particle Output.
NodeGraph defaultGraph();

// `source` (particles.comp) with the part between the markers replaced by `code`; empty if
// the markers are missing.
QString insertInto(const QString &source, const QString &code);
} // namespace ParticleGraph
