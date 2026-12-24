#pragma once

#include "config_types/Types.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

class CacheSource;

namespace maps {

// Directional clip flags packed per tile. The low bits mirror the RS clip model
// (one bit per wall edge plus whole-tile object/floor/blocked); the high bits are
// project-specific markers a pathfinding consumer can use when assembling
// traversal transitions.
//
// Wall edges are stored on the tile they belong to AND reflected onto the
// adjacent tile (e.g. a west wall on T also sets WALL_E on T's west neighbour),
// matching the prior collision model. Reflections that fall outside this square's
// 64x64 grid are dropped, so a consumer MUST treat a tile edge as blocked when
// EITHER endpoint carries the corresponding wall bit (check both sides per step);
// edge-of-square walls only carry their primary side here.
enum ClipFlag : uint32_t
{
    CLIP_OPEN             = 0x0,
    CLIP_WALL_NW          = 0x1,
    CLIP_WALL_N           = 0x2,
    CLIP_WALL_NE          = 0x4,
    CLIP_WALL_E           = 0x8,
    CLIP_WALL_SE          = 0x10,
    CLIP_WALL_S           = 0x20,
    CLIP_WALL_SW          = 0x40,
    CLIP_WALL_W           = 0x80,
    CLIP_OBJECT           = 0x100,
    CLIP_FLOOR_DECORATION = 0x40000,
    CLIP_FLOOR            = 0x200000,
    CLIP_BLOCKED          = 0x1000000,
    CLIP_WATER            = 0x2000000,
    CLIP_DOOR             = 0x4000000,
    CLIP_AGILITY_SHORTCUT = 0x8000000,
    CLIP_PLANE_CHANGE     = 0x10000000,
    CLIP_CLIMBOVER        = 0x20000000,
};

// Which interaction class a crossing loc belongs to. Mirrors the NXT_CROSSING_*
// macros in the C ABI; keep the numeric values in lock-step.
enum class CrossingKind : uint8_t
{
    Door        = 0,  // shape 0-3/9 wall that doorOptionIndex() accepts ("Open"/"Enter")
    ClimbOver   = 1,  // climb-over / cross / squeeze / jump shortcut (same-plane)
    PlaneChange = 2,  // ladder / stair: a climb-up/down option (vertical)
    Agility     = 3,  // agility-cursor shortcut
};

// One interactable scenery crossing emitted alongside the clip grid. Carries the
// loc id + geometry a consumer needs to bake a clickable traversal transition;
// the bare CLIP_* bits cannot name the loc. Layout is a fixed 16-byte POD so the C
// ABI's nxt_crossing aliases it byte-for-byte (memcpy across the boundary).
struct Crossing
{
    int32_t  objectId;     // loc type id to interact with
    uint16_t worldX;       // absolute world tile (square base + local)
    uint16_t worldY;
    uint8_t  plane;        // effective plane (bridge-adjusted)
    uint8_t  shape;        // RT4 loc shape
    uint8_t  rotation;     // 0..3
    uint8_t  kind;         // CrossingKind
    uint8_t  sizeX;        // footprint after rotation (>= 1)
    uint8_t  sizeY;
    uint8_t  optionIndex;  // 0-based interactive option slot, 0xFF if none
    uint8_t  climbDir;     // PlaneChange only: bit0 up, bit1 down; else 0
};

static_assert(sizeof(Crossing) == 16, "Crossing must stay a 16-byte POD (C-ABI aliased)");

// Climb-direction bits for Crossing::climbDir.
inline constexpr uint8_t kClimbUp   = 0x1;
inline constexpr uint8_t kClimbDown = 0x2;

// Decoded clip grid for one map square (index 5). Layout is plane-major, then x
// (west-east, 0..63), then y (south-north, 0..63), matching the cache's own tile
// addressing. planeMask has bit p set when plane p holds any non-zero tile.
struct MapSquareClip
{
    static constexpr int PLANES = 4;
    static constexpr int SIZE = 64;

    uint32_t flags[PLANES][SIZE][SIZE]{};
    uint8_t planeMask{};
};

// One decoded location (scenery) placement from a map square's location stream
// (index 5, file 0), with its position resolved to absolute world tiles. Unlike
// Crossing this is not filtered to interactable scenery and carries no loc def
// lookup — it is the raw placement, for offline tooling that locates a loc id in
// the world (e.g. dumping the coordinates of a named object).
struct LocSpawn
{
    int objectId;   // loc type id placed here
    int worldX;     // absolute world tile (square base + local)
    int worldY;
    int plane;      // 0..3, as stored in the placement (no bridge adjustment)
    int shape;      // RT4 loc shape
    int rotation;   // 0..3
};

// Memoizes the cache lookups buildMapSquareClip performs so iterating many squares
// does not re-decode location defs and overlays shared between them. Pass the same
// instance across calls; it is bound to one CacheSource for its lifetime.
struct DefCache
{
    std::unordered_map<int, LocationType> locDefs;
    std::unordered_map<int, bool> waterOverlays;
    // Offline var values a multiloc's transform index is read from: the value a
    // player who has never had the var set sees. Keyed by varbit / varp id.
    std::unordered_map<int, int> varbitValues;
    std::unordered_map<int, int> varpValues;
};

// The loc a placement actually presents: for a multiloc (a def with a transform
// table) the transform its varbit, else its varp, selects; otherwise the def
// itself. Resolution follows the client: an index inside the table selects that
// entry, any other index (including -1, no var configured) selects the table's
// last slot, which holds the explicit default id. A selected id of -1 means the
// loc is absent at that var value, and the result is nullptr.
//
// The bake has no player state, so the var value is the one a fresh player sees:
// a varp's client default (VarPlayerType::resolveDefault; 0 when the type has no
// integer default) and, for a varbit, that varp value's bit range. A varbit that
// is not in the player domain reads 0.
const LocationType *resolveActiveLoc(CacheSource &source, DefCache &defs,
                                     const LocationType &base);

// Decodes terrain (file 3) and locations (file 0) for the map square at
// (squareX, squareY), resolves referenced location defs (index 16) and water
// overlays (index 2/archive 4) through defs, and writes the directional clip grid
// into outClip. Returns false (leaving outClip zeroed) when the square is absent
// from the cache; an empty-but-present square returns true with planeMask == 0.
//
// When outCrossings is non-null it is cleared then filled with one Crossing per
// interactable scenery crossing (door / climb-over / ladder-stair / agility) found
// in the square. Collision (walls, footprint, solidity, interactType) comes from
// the placed def; whether a placement is a crossing, and which option it clicks,
// comes from resolveActiveLoc's active variant, because a multiloc's options live
// on its transforms. When the placed def carries no interactType (opcode 19), the
// active variant's name, its options and an interactType of 0 of its own decide
// whether the placement is a door. Crossing::objectId stays the placed (base) id, which is the
// id the server knows the loc by. The clip-only path (outCrossings == nullptr)
// writes the same clip grid as the path that collects crossings.
bool buildMapSquareClip(CacheSource &source, int squareX, int squareY,
                        DefCache &defs, MapSquareClip &outClip,
                        std::vector<Crossing> *outCrossings = nullptr);

// Decodes the location stream (file 0) of the map square at (squareX, squareY)
// and returns every placement as an absolute-world-coordinate LocSpawn. Returns
// an empty vector when the square is absent or has no location file. This is a
// standalone read path: it does NOT resolve loc defs, terrain, collision, or
// bridges — it exists for offline tools that need to find where a loc id is
// placed in the world, independent of the clip path above.
std::vector<LocSpawn> buildMapSquareLocs(CacheSource &source, int squareX, int squareY);

// The same decode, also reporting whether the square exists: returns false
// (outLocs cleared) when the square is absent from the cache, true otherwise. A
// present square with no location file returns true with outLocs empty. This is
// what lets the C ABI tell an absent square (NXT_ERR_NOT_FOUND) from an empty one.
bool buildMapSquareLocs(CacheSource &source, int squareX, int squareY,
                        std::vector<LocSpawn> &outLocs);

}  // namespace maps
