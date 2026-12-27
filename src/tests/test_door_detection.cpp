// Which wall placements maps::buildMapSquareClip reports as doors, on hand-built
// records (no cache, no network). One square is built with one wall per case; the
// records go through the production decoders and entry point only.
//
//   nxtcache-door-detection-test
//
// Exit codes: 0 all checks passed, 1 a check failed.

#include "config_types/Types.h"
#include "core/Archive.h"
#include "core/CacheSource.h"
#include "maps/MapSquare.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace
{

using Bytes = std::vector<unsigned char>;

constexpr int kMapIndex = 5;
constexpr int kLocIndex = 16;
constexpr int kSquareX = 50;
constexpr int kSquareY = 50;
constexpr int kWallShape = 0;
constexpr int kCornerShape = 2;
constexpr int kDiagonalShape = 9;
constexpr int kNoDoor = -1;

int failures = 0;

void check(bool isOk, const std::string &what)
{
    std::printf("  %s  %s\n", isOk ? "ok  " : "FAIL", what.c_str());
    if (!isOk)
    {
        failures++;
    }
}

// A loc record, opcode by opcode.
class LocRecord
{
public:
    LocRecord &name(const std::string &value)
    {
        return text(2, value);
    }

    LocRecord &option(int slot, const std::string &value)
    {
        return text(30 + slot, value);
    }

    LocRecord &membersOption(int slot, const std::string &value)
    {
        return text(150 + slot, value);
    }

    LocRecord &interactType(int value)
    {
        bytes.push_back(19);
        bytes.push_back(static_cast<unsigned char>(value));
        return *this;
    }

    LocRecord &notSolid()
    {
        bytes.push_back(17);
        return *this;
    }

    // Opcode 92 with no var configured selects its explicit default id.
    LocRecord &multiloc(int activeId)
    {
        const Bytes record = {92, 0xFF, 0xFF, 0xFF, 0xFF,
                              static_cast<unsigned char>(activeId >> 8),
                              static_cast<unsigned char>(activeId), 0, 0x7F, 0xFF};
        bytes.insert(bytes.end(), record.begin(), record.end());
        return *this;
    }

    Bytes finish() const
    {
        Bytes result = bytes;
        result.push_back(0);
        return result;
    }

private:
    LocRecord &text(int opcode, const std::string &value)
    {
        bytes.push_back(static_cast<unsigned char>(opcode));
        bytes.insert(bytes.end(), value.begin(), value.end());
        bytes.push_back(0);
        return *this;
    }

    Bytes bytes{};
};

// Archives held in memory, laid out the way the index decoder leaves them.
class MemoryCache : public CacheSource
{
public:
    void put(int indexId, int archiveId, const std::map<int, Bytes> &files)
    {
        Bytes joined;
        Archive archive(archiveId);
        for (const auto &[fileId, content] : files)
        {
            archive.makeFile(fileId);
            archive.files[fileId].fileOffset = static_cast<int>(joined.size());
            joined.insert(joined.end(), content.begin(), content.end());
        }
        RSBuffer data(joined.size());
        std::memcpy(data.buffer, joined.data(), joined.size());
        data.writePosition = static_cast<unsigned int>(joined.size());
        archive.data = data;
        archive.loaded = true;
        archives.insert_or_assign({indexId, archiveId}, archive);
    }

    std::vector<int> archiveIds(int indexId) override
    {
        std::vector<int> ids;
        for (const auto &[key, archive] : archives)
        {
            if (key.first == indexId)
            {
                ids.push_back(key.second);
            }
        }
        return ids;
    }

    Archive &archive(int indexId, int archiveId) override
    {
        auto it = archives.find({indexId, archiveId});
        return it == archives.end() ? absent : it->second;
    }

    int indexVersion(int) override
    {
        return 0;
    }

private:
    std::map<std::pair<int, int>, Archive> archives{};
    Archive absent{};
};

// One loc placed on its own row, and the door slot it must report.
struct DoorCase
{
    const char *label;
    LocRecord record;
    int shape;
    int expectedSlot;  // kNoDoor when no door may be reported
};

const std::vector<DoorCase> &doorCases()
{
    static const std::vector<DoorCase> cases = {
        {"opcode absent, \"Open\"",
         LocRecord{}.name("Church door").option(0, "Open"), kWallShape, 0},
        {"opcode absent, members-only \"Open\"",
         LocRecord{}.name("Large door").membersOption(0, "Open"), kWallShape, 0},
        {"opcode absent, \"Pass-through\" on a barrier",
         LocRecord{}.name("Magical barrier").option(0, "Pass-through"), kWallShape, 0},
        {"opcode absent, \"Go-through\" on a gate",
         LocRecord{}.name("City gate").option(0, "Go-through"), kWallShape, 0},
        {"opcode absent, \"Enter\" on a doorway",
         LocRecord{}.name("Doorway").option(0, "Enter"), kWallShape, 0},
        {"opcode absent, \"Open Doors\" on a corner wall",
         LocRecord{}.name("Large door").option(0, "Open Doors"), kCornerShape, 0},
        {"opcode absent, \"Pass\"",
         LocRecord{}.name("Barrier").option(0, "Pass"), kWallShape, 0},
        {"opcode absent, \"Quick open\" before \"Open\": only whole options match",
         LocRecord{}.name("Gate").option(0, "Quick open").option(1, "Open"), kWallShape, 1},
        {"opcode absent, \"Knock-at\" before \"Open\": the slot that opens",
         LocRecord{}.name("Large door").option(0, "Knock-at").option(1, "Open"), kWallShape, 1},
        {"opcode absent, diagonal door",
         LocRecord{}.name("Cell door").option(0, "Open"), kDiagonalShape, 0},
        {"opcode absent, no option",
         LocRecord{}.name("Door"), kWallShape, kNoDoor},
        {"opcode absent, only \"Knock-at\"",
         LocRecord{}.name("Door").option(0, "Knock-at"), kWallShape, kNoDoor},
        {"opcode absent, only \"Close\"",
         LocRecord{}.name("Gate").option(0, "Close"), kWallShape, kNoDoor},
        {"opcode absent, only \"Pick-lock\"",
         LocRecord{}.name("Jail Door").option(0, "Pick-lock"), kWallShape, kNoDoor},
        {"opcode absent, \"Enter\" on a portal",
         LocRecord{}.name("Portal").option(0, "Enter"), kWallShape, kNoDoor},
        {"opcode absent, \"Open\" on a plain wall",
         LocRecord{}.name("Wall").option(0, "Open"), kWallShape, kNoDoor},
        {"opcode absent, \"Open\", not solid",
         LocRecord{}.name("Door").option(0, "Open").notSolid(), kWallShape, kNoDoor},
        {"opcode says 0, \"Open\"",
         LocRecord{}.name("Door").interactType(0).option(0, "Open"), kWallShape, kNoDoor},
        {"opcode says 1, \"Open\"",
         LocRecord{}.name("Door").interactType(1).option(0, "Open"), kWallShape, 0},
        // Doors that say 1 keep the old rule: any option counts, first slot wins.
        {"opcode says 1, only \"Knock-at\"",
         LocRecord{}.name("Door").interactType(1).option(1, "Knock-at"), kWallShape, 1},
        {"opcode says 1, \"Shout-through\" before \"Open\": the first slot",
         LocRecord{}.name("Door").interactType(1).option(0, "Shout-through").option(1, "Open"),
         kWallShape, 0},
        {"opcode says 2, \"Open\"",
         LocRecord{}.name("Door").interactType(2).option(0, "Open"), kWallShape, 0},
        {"opcode says 1, no option",
         LocRecord{}.name("Door").interactType(1), kWallShape, kNoDoor},
    };
    return cases;
}

// Variants a multiloc case selects; they are never placed themselves.
constexpr int kActiveAbsent = 200;
constexpr int kActiveZero = 201;
constexpr int kActiveNoOption = 202;

const std::vector<DoorCase> &multilocCases()
{
    static const std::vector<DoorCase> cases = {
        {"multiloc, opcode absent on both, active \"Open\"",
         LocRecord{}.multiloc(kActiveAbsent), kWallShape, 0},
        {"multiloc, opcode absent, active says 0",
         LocRecord{}.multiloc(kActiveZero), kWallShape, kNoDoor},
        {"multiloc, opcode absent, active has no option",
         LocRecord{}.name("Door").option(0, "Open").multiloc(kActiveNoOption), kWallShape, kNoDoor},
        {"multiloc says 1, active opcode absent",
         LocRecord{}.interactType(1).multiloc(kActiveAbsent), kWallShape, 0},
        {"multiloc says 1, active says 0",
         LocRecord{}.interactType(1).multiloc(kActiveZero), kWallShape, 0},
        {"multiloc says 0, active opcode absent",
         LocRecord{}.interactType(0).multiloc(kActiveAbsent), kWallShape, kNoDoor},
    };
    return cases;
}

std::vector<DoorCase> allCases()
{
    std::vector<DoorCase> cases = doorCases();
    cases.insert(cases.end(), multilocCases().begin(), multilocCases().end());
    return cases;
}

// Case i is loc id i + 1 on local tile (10, 2 + 2i); rows apart so walls do not mix.
int caseTileY(std::size_t index)
{
    return 2 + 2 * static_cast<int>(index);
}

constexpr int kCaseTileX = 10;

Bytes placements(const std::vector<DoorCase> &cases)
{
    Bytes stream;
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        const int location = (kCaseTileX << 6) | caseTileY(i);
        const int step = (location + 1) | 0x8000;
        stream.push_back(i == 0 ? 2 : 1);  // id delta; the stream counts from -1
        stream.push_back(static_cast<unsigned char>(step >> 8));
        stream.push_back(static_cast<unsigned char>(step));
        stream.push_back(static_cast<unsigned char>(cases[i].shape << 2));  // rotation 0: west
        stream.push_back(0);
    }
    stream.push_back(0);
    stream.push_back(0);
    return stream;
}

MemoryCache makeCache(const std::vector<DoorCase> &cases)
{
    std::map<int, Bytes> locs;
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        locs[static_cast<int>(i) + 1] = cases[i].record.finish();
    }
    locs[kActiveAbsent] = LocRecord{}.name("Stone door").option(0, "Open").finish();
    locs[kActiveZero] = LocRecord{}.name("Stone door").interactType(0).option(0, "Open").finish();
    locs[kActiveNoOption] = LocRecord{}.name("Stone door").finish();

    MemoryCache cache;
    cache.put(kLocIndex, 0, locs);
    cache.put(kMapIndex, (kSquareY << 7) | kSquareX, {{0, placements(cases)}});
    return cache;
}

void testCase(const DoorCase &doorCase, std::size_t index, const maps::MapSquareClip &clip,
              const std::vector<maps::Crossing> &crossings)
{
    int slot = kNoDoor;
    int doors = 0;
    for (const maps::Crossing &crossing : crossings)
    {
        if (crossing.objectId == static_cast<int>(index) + 1
            && crossing.kind == static_cast<uint8_t>(maps::CrossingKind::Door))
        {
            slot = crossing.optionIndex;
            doors++;
        }
    }
    const uint32_t flags = clip.flags[0][kCaseTileX][caseTileY(index)];
    const bool isFlagged = (flags & maps::CLIP_DOOR) != 0;
    const bool isExpected = doorCase.expectedSlot != kNoDoor;
    check(slot == doorCase.expectedSlot && doors == (isExpected ? 1 : 0) && isFlagged == isExpected,
          std::string(doorCase.label) + ": expected slot " + std::to_string(doorCase.expectedSlot)
              + ", got " + std::to_string(slot) + ", CLIP_DOOR " + (isFlagged ? "set" : "clear"));
}

// What a solid placement of this shape at rotation 0 puts on its own tile.
uint32_t expectedCollision(int shape)
{
    if (shape == kDiagonalShape)
    {
        return maps::CLIP_OBJECT;
    }
    return shape == kCornerShape ? maps::CLIP_WALL_W | maps::CLIP_WALL_N : maps::CLIP_WALL_W;
}

// The wall itself never depends on whether the placement is a door.
void testCollision(const std::vector<DoorCase> &cases, const maps::MapSquareClip &clip)
{
    bool isIntact = true;
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        const bool isSolid = std::string(cases[i].label).find("not solid") == std::string::npos;
        const uint32_t flags = clip.flags[0][kCaseTileX][caseTileY(i)] & ~maps::CLIP_DOOR;
        isIntact = isIntact && flags == (isSolid ? expectedCollision(cases[i].shape) : 0u);
    }
    check(isIntact, "every solid placement keeps exactly its own collision");
}

}  // namespace

int main()
{
    const std::vector<DoorCase> cases = allCases();
    MemoryCache cache = makeCache(cases);
    maps::DefCache defs;
    maps::MapSquareClip clip{};
    std::vector<maps::Crossing> crossings;
    check(maps::buildMapSquareClip(cache, kSquareX, kSquareY, defs, clip, &crossings),
          "the hand-built square decodes");
    for (std::size_t i = 0; i < cases.size(); ++i)
    {
        testCase(cases[i], i, clip, crossings);
    }
    testCollision(cases, clip);

    maps::MapSquareClip clipOnly{};
    maps::buildMapSquareClip(cache, kSquareX, kSquareY, defs, clipOnly);
    check(std::memcmp(clip.flags, clipOnly.flags, sizeof(clip.flags)) == 0,
          "the clip-only path writes the same grid");
    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
