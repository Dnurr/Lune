// The caustic photon map of the traced render (PhotonMap, docs/rendering.md "Photon caustics"):
// included by photon_clear.comp, photon_trace.comp, photon_grid.comp and path_trace.comp. Needs
// #extension GL_GOOGLE_include_directive in the including shader; uses bindings 13 and 14.
//
// Every sample of the traced render gets a photon map of its own: photon_trace.comp shoots
// photonCounts.w photons from the lights toward the glass and stores the ones that reach a
// diffuse surface through glass (the caustic light); photon_grid.comp files them in a hash grid
// of cells photonGrid.x wide; path_trace.comp gathers the ones within photonGrid.y of its
// diffuse hits. The radius shrinks from sample to sample (progressive photon mapping), and the
// accumulation's average converges to the caustic.
//
// Declarations and lookups (Claude); what a photon is and how it's used is the Author's.
//
// One storage buffer holds it all (D3D11 gives a compute shader 8 buffer and image slots, and
// path_trace.comp needs the rest): a header, then 32-bit words: the grid's cells, the chains,
// the photons. photonAt() and storePhoton() read and write the photons through it.
//
// PHOTONS_READ_ONLY (path_trace.comp, which only gathers): the buffer is declared readonly (QRhi
// binds it for loads; D3D maps writable buffers to the scarce slots) and storePhoton() isn't
// there.
#ifdef PHOTONS_READ_ONLY
#define PHOTON_ACCESS readonly
#else
#define PHOTON_ACCESS
#endif

layout(std140, binding = 13) uniform PhotonBuf {
    vec4 photonGrid;    // x: a grid cell's size (= the radius), y: this sample's gather radius,
                        // z: photons emitted this sample (float), w: 1 if the photon map is on
    uvec4 photonCounts; // x: the most photons stored, y: grid cells (a power of two), z: this
                        // sample's index (for random numbers), w: photons emitted this sample
    vec4 photonTarget;  // where the glass is, to aim at: xyz the center of a sphere around every
                        // transmissive instance, w its radius
};

layout(std430, binding = 14) PHOTON_ACCESS buffer PhotonData {
    uvec4 photonHeader; // x: how many photons were stored this sample (may exceed photonCounts.x:
                        // the ones beyond it are dropped)
    uint photonWords[]; // [0, cells): each cell's first photon; [cells, cells + capacity): each
                        // photon's next in its cell; then 12 words per photon (Photon)
};

// A stored photon. position.xyz: where it landed (world); power.rgb: the flux it carries
// (linear, in the lights' units); direction.xyz: the way it was travelling (unit, toward the
// surface). The w components are free (the Author's: storePhoton() writes 1, 0, 0).
struct Photon
{
    vec4 position;
    vec4 power;
    vec4 direction;
};

const uint PHOTON_NONE = 0xffffffffu;

bool photonsOn() { return photonGrid.w > 0.5; }
float photonRadius() { return photonGrid.y; }
// How many photons this sample's map holds.
uint photonCount() { return min(photonHeader.x, photonCounts.x); }

// Where things are in photonWords.
uint photonNextWord(uint i) { return photonCounts.y + i; }
uint photonWord(uint i) { return photonCounts.y + photonCounts.x + 12u * i; }

// Photon i (i < photonCount()).
Photon photonAt(uint i)
{
    uint w = photonWord(i);
    Photon p;
    p.position = uintBitsToFloat(uvec4(photonWords[w], photonWords[w + 1u], photonWords[w + 2u], photonWords[w + 3u]));
    p.power = uintBitsToFloat(uvec4(photonWords[w + 4u], photonWords[w + 5u], photonWords[w + 6u], photonWords[w + 7u]));
    p.direction = uintBitsToFloat(uvec4(photonWords[w + 8u], photonWords[w + 9u], photonWords[w + 10u], photonWords[w + 11u]));
    return p;
}

// The grid cell a world point is in.
ivec3 photonCell(vec3 p) { return ivec3(floor(p / photonGrid.x)); }

// A cell's slot (cells far apart may share one: check each photon's distance).
uint photonSlot(ivec3 c)
{
    uint h = uint(c.x) * 73856093u ^ uint(c.y) * 19349663u ^ uint(c.z) * 83492791u;
    return h & (photonCounts.y - 1u);
}

// The first photon of cell c's chain, and the next one after photon i (PHOTON_NONE at the end).
// To visit every photon within the radius of P: the 27 cells around photonCell(P), each chain
// followed to its end, each photon's distance to P checked.
uint photonFirst(ivec3 c) { return photonWords[photonSlot(c)]; }
uint photonAfter(uint i) { return photonWords[photonNextWord(i)]; }

#ifndef PHOTONS_READ_ONLY
// Stores a photon (photon_trace.comp); dropped if the map is full.
void storePhoton(vec3 position, vec3 power, vec3 direction)
{
    uint i = atomicAdd(photonHeader.x, 1u);
    if (i >= photonCounts.x)
        return;
    uint w = photonWord(i);
    uvec4 a = floatBitsToUint(vec4(position, 1.0));
    uvec4 b = floatBitsToUint(vec4(power, 0.0));
    uvec4 c = floatBitsToUint(vec4(direction, 0.0));
    photonWords[w] = a.x; photonWords[w + 1u] = a.y; photonWords[w + 2u] = a.z; photonWords[w + 3u] = a.w;
    photonWords[w + 4u] = b.x; photonWords[w + 5u] = b.y; photonWords[w + 6u] = b.z; photonWords[w + 7u] = b.w;
    photonWords[w + 8u] = c.x; photonWords[w + 9u] = c.y; photonWords[w + 10u] = c.z; photonWords[w + 11u] = c.w;
}
#endif
