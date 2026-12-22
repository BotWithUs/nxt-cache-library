// NPC static fields (NpcType) through the production entry points only: NpcType::decode,
// nxtdump::toJson and nxt_get_npc_json.
//
//   nxtcache-npc-fields-test --offline      hand-built records, no cache
//   nxtcache-npc-fields-test [cache-dir]    a real cache
//
// cache-dir defaults to $NXTCACHE_TEST_CACHE, then C:\ProgramData\Jagex\RuneScape.
// Game updates change NPC records, so the value pins run only on the pinned index-18
// version and print SKIPPED CHECK otherwise.
// Exit codes: 0 all checks passed, 1 a check failed, 77 cache absent (SKIP).

#include "c_api/nxtcache_c.h"
#include "config_types/Types.h"
#include "core/Archive.h"
#include "core/RSBuffer.h"
#include "core/RSCache.h"
#include "core/TypeMappings.h"
#include "dumper/Json.h"
// RSCache's destructor needs the JS5 types it owns by unique_ptr complete.
#include "network/Js5Config.h"
#include "network/Js5Socket.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace
{

using nlohmann::json;
using Bytes = std::vector<unsigned char>;

constexpr int kExitSkip = 77;
constexpr int kNpcIndex = 18;
// Reference-table version of the cache the pins were taken from.
constexpr int kPinnedNpcVersion = 1796899972;

int failures = 0;
int skippedChecks = 0;

void check(bool isOk, const std::string &what)
{
    std::printf("  %s  %s\n", isOk ? "ok  " : "FAIL", what.c_str());
    if (!isOk)
    {
        failures++;
    }
}

void skipCheck(const std::string &what)
{
    std::printf("  SKIPPED CHECK  %s\n", what.c_str());
    skippedChecks++;
}

// Deprecated key -> the key it must always equal.
const std::map<std::string, std::string> &deprecatedKeys()
{
    static const std::map<std::string, std::string> keys = {
        {"drawMapDot", "isOnMiniMap"},
        {"rotation", "turnSpeed"},
        {"isVisible", "isActive"},
        {"isClickable", "walkSmoothing"},
        {"walkAnimationId", "backgroundSoundReady"},
        {"rotate180Animation", "backgroundSoundCrawl"},
        {"rotate90RightAnimation", "backgroundSoundWalk"},
        {"rotate90LeftAnimation", "backgroundSoundRun"},
    };
    return keys;
}

// The static fields of a record that carries none of their opcodes, with `overrides`
// applied and the deprecated keys filled in from the result.
json expectedFields(const json &overrides)
{
    json fields = {
        {"isOnMiniMap", true},
        {"isActive", true},
        {"walkSmoothing", true},
        {"isAlwaysOnTop", false},
        {"isAlwaysOnBottom", false},
        {"isFamiliar", false},
        {"attackOpHasPriority", true},
        {"castsShadows", true},
        {"gridSize", 1},
        {"wanderRange", 5},
        {"maxRange", 7},
        {"turnSpeed", 32},
        {"resizeX", 128},
        {"resizeY", 128},
        {"resizeZ", 128},
        {"overlayHeight", -1},
        {"basId", -1},
        {"mapElementId", -1},
        {"roughBounding", -1},
        {"priorityOffset", 0},
        {"cursors", {-1, -1, -1, -1, -1, -1}},
        {"backgroundSoundReady", -1},
        {"backgroundSoundCrawl", -1},
        {"backgroundSoundWalk", -1},
        {"backgroundSoundRun", -1},
        {"backgroundSoundRange", 0},
        {"backgroundSoundDropoffRange", 0},
        {"backgroundSoundVolume", 255},
        {"customBounding", nullptr},
    };
    fields.update(overrides);
    for (const auto &[oldKey, key] : deprecatedKeys())
    {
        fields[oldKey] = fields.at(key);
    }
    return fields;
}

// The whole document: the static fields plus every other npc key.
json expectedDocument(const json &overrides)
{
    json doc = {
        {"id", -1},
        {"name", ""},
        {"options", {"", "", "", "", ""}},
        {"quests", json::array()},
        {"transforms", json::array()},
        {"params", json::object()},
        {"combatLevel", 0},
        {"varbitId", -1},
        {"varpId", -1},
        {"animateIdle", true},
    };
    doc.update(expectedFields(overrides));
    return doc;
}

// Prints each key on which the documents disagree. json treats true and 1 as different.
bool isSameDocument(const json &got, const json &want)
{
    if (got == want)
    {
        return true;
    }
    for (const auto &[key, value] : want.items())
    {
        const std::string actual = got.contains(key) ? got.at(key).dump() : "<missing>";
        if (actual != value.dump())
        {
            std::printf("    %s = %s, expected %s\n", key.c_str(), actual.c_str(), value.dump().c_str());
        }
    }
    for (const auto &[key, value] : got.items())
    {
        if (!want.contains(key))
        {
            std::printf("    unexpected key %s = %s\n", key.c_str(), value.dump().c_str());
        }
    }
    return false;
}

struct Decoded
{
    json doc;
    size_t bytesLeft{};
    bool hasOverrun{};
};

Decoded decodeRecord(Bytes bytes)
{
    RSBuffer buffer(reinterpret_cast<char *>(bytes.data()), bytes.size());
    NpcType npc;
    npc.decode(buffer);
    return {nxtdump::toJson(npc), buffer.remaining(), buffer.hasOverrun};
}

struct FieldCase
{
    const char *what;
    Bytes bytes;
    json overrides;
};

// Decodes the case's opcodes followed by combat level 258 and the terminator. The whole
// document must match, so a wrong width, a neighbouring field written by mistake or a lost
// key all fail.
void checkCase(const FieldCase &fieldCase)
{
    Bytes record = fieldCase.bytes;
    record.insert(record.end(), {95, 0x01, 0x02, 0});
    json want = expectedDocument(fieldCase.overrides);
    want["combatLevel"] = 258;
    const Decoded got = decodeRecord(record);
    check(isSameDocument(got.doc, want) && got.bytesLeft == 0 && !got.hasOverrun, fieldCase.what);
}

void checkCases(const char *title, const std::vector<FieldCase> &cases)
{
    std::printf("%s\n", title);
    for (const FieldCase &fieldCase : cases)
    {
        checkCase(fieldCase);
    }
}

void testDefaults()
{
    std::printf("defaults\n");
    check(isSameDocument(nxtdump::toJson(NpcType{}), expectedDocument(json::object())),
          "a type that was never decoded holds the defaults");
    const Decoded empty = decodeRecord({0});
    check(isSameDocument(empty.doc, expectedDocument(json::object())) && empty.bytesLeft == 0,
          "a record with only the terminator holds the defaults");
}

void testFlags()
{
    checkCases("flags", {
        {"93 clears isOnMiniMap", {93}, {{"isOnMiniMap", false}}},
        {"99 sets isAlwaysOnTop", {99}, {{"isAlwaysOnTop", true}}},
        {"107 clears isActive", {107}, {{"isActive", false}}},
        {"109 clears walkSmoothing", {109}, {{"walkSmoothing", false}}},
        {"111 clears animateIdle and nothing else", {111}, {{"animateIdle", false}}},
        {"141 sets isFamiliar", {141}, {{"isFamiliar", true}}},
        {"143 sets isAlwaysOnBottom", {143}, {{"isAlwaysOnBottom", true}}},
        {"158 leaves attackOpHasPriority true", {158}, json::object()},
        {"159 clears attackOpHasPriority", {159}, {{"attackOpHasPriority", false}}},
        {"159 then 158: the last one wins", {159, 158}, json::object()},
        {"178 clears castsShadows", {178}, {{"castsShadows", false}}},
    });
}

void testNumbers()
{
    checkCases("numbers", {
        {"12 gridSize is one unsigned byte", {12, 0xFE}, {{"gridSize", 254}}},
        {"97 sets resizeX and resizeZ", {97, 0x01, 0x04}, {{"resizeX", 260}, {"resizeZ", 260}}},
        {"98 sets resizeY", {98, 0x01, 0x04}, {{"resizeY", 260}}},
        {"103 turnSpeed", {103, 0x04, 0x01}, {{"turnSpeed", 1025}}},
        {"103 turnSpeed 0 is a value, not absent", {103, 0, 0}, {{"turnSpeed", 0}}},
        {"123 overlayHeight", {123, 0x04, 0x4C}, {{"overlayHeight", 1100}}},
        {"127 basId", {127, 0x05, 0x92}, {{"basId", 1426}}},
        {"127 basId 0xFFFF is not a sentinel", {127, 0xFF, 0xFF}, {{"basId", 65535}}},
        {"140 backgroundSoundVolume", {140, 40}, {{"backgroundSoundVolume", 40}}},
        {"142 mapElementId", {142, 0x10, 0x33}, {{"mapElementId", 4147}}},
        {"142 mapElementId 0xFFFF is not a sentinel", {142, 0xFF, 0xFF}, {{"mapElementId", 65535}}},
        {"163 roughBounding 0 differs from absent", {163, 0}, {{"roughBounding", 0}}},
        {"163 roughBounding is an integer", {163, 0xFF}, {{"roughBounding", 255}}},
        {"168 backgroundSoundDropoffRange", {168, 200}, {{"backgroundSoundDropoffRange", 200}}},
        {"253 priorityOffset 10", {253, 0x0A}, {{"priorityOffset", 10}}},
        {"253 priorityOffset 0xFF is -1", {253, 0xFF}, {{"priorityOffset", -1}}},
        {"253 priorityOffset 0x80 is -128", {253, 0x80}, {{"priorityOffset", -128}}},
        {"a repeated opcode: the last one wins",
         {97, 0, 85, 98, 0, 86, 12, 2, 97, 0, 180, 98, 0, 181, 12, 3},
         {{"resizeX", 180}, {"resizeY", 181}, {"resizeZ", 180}, {"gridSize", 3}}},
    });
}

void testRanges()
{
    checkCases("ranges", {
        {"26 alone: maxRange is wanderRange + 2", {26, 0, 20}, {{"wanderRange", 20}, {"maxRange", 22}}},
        {"27 alone, above the default wanderRange", {27, 0, 40}, {{"maxRange", 40}}},
        {"27 below the default wanderRange is raised to it", {27, 0, 1}, {{"maxRange", 5}}},
        {"27 above 26 is kept", {26, 0, 30, 27, 0, 50}, {{"wanderRange", 30}, {"maxRange", 50}}},
        {"27 below 26 is raised, whichever comes first",
         {27, 0, 3, 26, 0, 9},
         {{"wanderRange", 9}, {"maxRange", 9}}},
        {"27 one above wanderRange is not treated as absent", {27, 0, 6}, {{"maxRange", 6}}},
        {"a repeated 27: the last one wins", {27, 0, 60, 27, 0, 50}, {{"maxRange", 50}}},
        {"a repeated 26: the last one wins, for maxRange too",
         {26, 0, 12, 26, 0, 3},
         {{"wanderRange", 3}, {"maxRange", 5}}},
        {"both 0", {26, 0, 0, 27, 0, 0}, {{"wanderRange", 0}, {"maxRange", 0}}},
    });
}

void testCursors()
{
    checkCases("cursors", {
        {"170-175 fill the six slots in order",
         {170, 0, 1, 171, 0, 2, 172, 0, 3, 173, 0, 4, 174, 0, 5, 175, 0x01, 0x06},
         {{"cursors", {1, 2, 3, 4, 5, 262}}}},
        {"171 alone", {171, 0, 42}, {{"cursors", {-1, 42, -1, -1, -1, -1}}}},
        {"175 alone", {175, 0, 42}, {{"cursors", {-1, -1, -1, -1, -1, 42}}}},
        {"137 writes the second slot", {137, 0x01, 0x2A}, {{"cursors", {-1, 298, -1, -1, -1, -1}}}},
        {"137 then 171: the last one wins", {137, 0, 7, 171, 0, 8}, {{"cursors", {-1, 8, -1, -1, -1, -1}}}},
        {"171 then 137: the last one wins", {171, 0, 8, 137, 0, 7}, {{"cursors", {-1, 7, -1, -1, -1, -1}}}},
    });
}

void testSoundsAndBounds()
{
    checkCases("background sounds and custom bounding", {
        {"134 is four ids and a range",
         {134, 0x0B, 0x55, 0x10, 0xEE, 0x10, 0xEF, 0x99, 0x3A, 5},
         {{"backgroundSoundReady", 2901},
          {"backgroundSoundCrawl", 4334},
          {"backgroundSoundWalk", 4335},
          {"backgroundSoundRun", 39226},
          {"backgroundSoundRange", 5}}},
        {"134 ids of 0xFFFF are -1, 0 is a value",
         {134, 0xFF, 0xFF, 0, 0, 0xFF, 0xFF, 0xFF, 0xFE, 0xFF},
         {{"backgroundSoundCrawl", 0}, {"backgroundSoundRun", 65534}, {"backgroundSoundRange", 255}}},
        {"a repeated 134 with 0xFFFF clears the earlier ids",
         {134, 0, 1, 0, 2, 0, 3, 0, 4, 9, 134, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0},
         json::object()},
        // -10, -1200, 30, 40, -50, 60: the second value is two bytes wide.
        {"179 negates and swaps Y",
         {179, 0x36, 0xBB, 0x50, 0x5E, 0x68, 0x0E, 0x7C},
         {{"customBounding", {{"min", {-10, 50, 30}}, {"max", {40, 1200, 60}}}}}},
        // -64, -16384, 63, 16383, 0 (two bytes), 0 (one byte).
        {"179 limits of both signed smart widths",
         {179, 0x00, 0x80, 0x00, 0x7F, 0xFF, 0xFF, 0xC0, 0x00, 0x40},
         {{"customBounding", {{"min", {-64, 0, 63}}, {"max", {16383, 16384, 0}}}}}},
    });
}

void testTransforms()
{
    checkCases("transforms with 16-bit var ids", {
        {"106 has no default id",
         {106, 0x01, 0x2C, 0xFF, 0xFF, 1, 0, 5, 0xFF, 0xFF},
         {{"varbitId", 300}, {"transforms", {5, -1, -1}}}},
        {"118 appends its default id",
         {118, 0xFF, 0xFF, 0, 7, 0, 9, 0, 0, 4},
         {{"varpId", 7}, {"transforms", {4, 9}}}},
    });
}

// 3, 135 and 136 were once skipped with a guessed width; they are not npc opcodes.
void testUnknownOpcodes()
{
    std::printf("unknown opcodes\n");
    for (int opcode : {3, 135, 136, 200})
    {
        const auto byte = static_cast<unsigned char>(opcode);
        json want = expectedDocument({{"wanderRange", 20}, {"maxRange", 22}});
        want["unknownOpcode"] = opcode;
        const Decoded got = decodeRecord({26, 0, 20, byte, 12, 5, 12, 6, 12, 7, 0});
        check(isSameDocument(got.doc, want) && got.bytesLeft == 7,
              "opcode " + std::to_string(opcode) + " stops the decode, with maxRange still derived");
    }
    json want = expectedDocument({{"maxRange", 5}});
    want["unknownOpcode"] = 200;
    check(isSameDocument(decodeRecord({27, 0, 1, 200, 0}).doc, want), "maxRange is raised before an early stop");
    check(isSameDocument(decodeRecord({26, 0, 20}).doc, expectedDocument({{"wanderRange", 20}, {"maxRange", 22}})),
          "maxRange is derived when the terminator is missing");
}

// A box value that is cut off reads as 0, as every other short read does.
void testTruncatedBounds()
{
    std::printf("truncated custom bounding\n");
    struct TruncatedCase
    {
        const char *what;
        Bytes bytes;
        json box;
    };
    const std::vector<TruncatedCase> cases = {
        {"179 with no value bytes", {179}, {{"min", {0, 0, 0}}, {"max", {0, 0, 0}}}},
        {"179 missing its last one-byte value",
         {179, 0x36, 0x37, 0x5E, 0x68, 0x0E},
         {{"min", {-10, 50, 30}}, {"max", {40, 9, 0}}}},
        {"179 cut inside its first two-byte value", {179, 0x90}, {{"min", {0, 0, 0}}, {"max", {0, 0, 0}}}},
        {"179 cut inside a later two-byte value", {179, 0x36, 0x90}, {{"min", {-10, 0, 0}}, {"max", {0, 0, 0}}}},
    };
    for (const TruncatedCase &truncated : cases)
    {
        const Decoded got = decodeRecord(truncated.bytes);
        check(isSameDocument(got.doc, expectedDocument({{"customBounding", truncated.box}})) && got.hasOverrun &&
                  got.bytesLeft == 0,
              truncated.what);
    }
}

int runOffline()
{
    testDefaults();
    testFlags();
    testNumbers();
    testRanges();
    testCursors();
    testSoundsAndBounds();
    testTruncatedBounds();
    testTransforms();
    testUnknownOpcodes();
    std::printf("%s (%d failed)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}

// --- Real cache ------------------------------------------------------------

struct NpcPin
{
    int id;
    json overrides;
};

// Expected values worked out from the raw record bytes, apart from this library. A pin
// covers every static field: whatever it does not list must hold its default.
std::vector<NpcPin> npcPins()
{
    return {
        {0,
         {{"basId", 1426}, {"cursors", {44, -1, -1, -1, -1, -1}}, {"maxRange", 40}}},
        {1,
         {{"basId", 4}, {"cursors", {44, 42, -1, -1, -1, -1}}}},
        {7,
         {{"wanderRange", 14}, {"basId", 4}, {"cursors", {-1, 42, -1, -1, -1, -1}}, {"maxRange", 14}}},
        {8,
         {{"wanderRange", 8}, {"basId", 4}, {"cursors", {-1, 42, -1, -1, -1, -1}}, {"maxRange", 10}}},
        {10,
         {{"wanderRange", 10}, {"basId", 509}, {"cursors", {44, -1, -1, -1, -1, -1}}, {"maxRange", 12}}},
        {19,
         {{"isAlwaysOnTop", true}, {"gridSize", 2}, {"wanderRange", 0}, {"turnSpeed", 0}, {"basId", 3333},
          {"maxRange", 0}}},
        {22,
         {{"isOnMiniMap", false}, {"gridSize", 2}, {"wanderRange", 30000}, {"basId", 1916},
          {"maxRange", 30000}}},
        {29,
         {{"wanderRange", 0}, {"basId", 1541}, {"cursors", {-1, -1, 44, -1, -1, -1}}, {"maxRange", 0}}},
        {33,
         {{"wanderRange", 30}, {"resizeX", 127}, {"resizeY", 124}, {"resizeZ", 127}, {"basId", 4},
          {"cursors", {44, -1, -1, -1, -1, -1}}, {"maxRange", 30}}},
        {41,
         {{"resizeX", 80}, {"resizeY", 80}, {"resizeZ", 80}, {"basId", 3206},
          {"cursors", {-1, 42, -1, -1, -1, -1}}}},
        {42,
         {{"isAlwaysOnTop", true}, {"basId", 4523}, {"mapElementId", 627},
          {"cursors", {44, -1, -1, -1, -1, -1}}}},
        {44,
         {{"resizeX", 130}, {"resizeY", 124}, {"resizeZ", 130}, {"basId", 3180},
          {"cursors", {5, -1, 44, 5, 51, -1}}, {"maxRange", 5}}},
        {47,
         {{"isOnMiniMap", false}, {"wanderRange", 15}, {"resizeX", 133}, {"resizeY", 134},
          {"resizeZ", 133}, {"basId", 101}, {"cursors", {-1, 42, -1, -1, -1, -1}},
          {"customBounding", {{"min", {-156, 0, -156}}, {"max", {156, 156, 156}}}}, {"maxRange", 17}}},
        {48,
         {{"resizeX", 180}, {"resizeY", 180}, {"resizeZ", 180}, {"basId", 62},
          {"cursors", {-1, 42, -1, -1, -1, -1}}}},
        {50,
         {{"attackOpHasPriority", false}, {"gridSize", 5}, {"wanderRange", 30}, {"basId", 442},
          {"cursors", {-1, 42, -1, -1, -1, -1}}, {"maxRange", 50}}},
        {57,
         {{"basId", 1801}, {"cursors", {44, -1, -1, -1, -1, -1}}, {"backgroundSoundReady", 7517},
          {"backgroundSoundCrawl", 7517}, {"backgroundSoundWalk", 7517}, {"backgroundSoundRun", 7517},
          {"backgroundSoundRange", 10}, {"backgroundSoundVolume", 40}}},
        {63,
         {{"wanderRange", 10}, {"overlayHeight", 400}, {"basId", 17},
          {"cursors", {-1, 42, -1, -1, -1, -1}}, {"maxRange", 12}}},
        {78,
         {{"gridSize", 2}, {"wanderRange", 8}, {"resizeX", 256}, {"resizeY", 256}, {"resizeZ", 256},
          {"overlayHeight", 1100}, {"basId", 2559}, {"cursors", {-1, 42, -1, -1, -1, -1}},
          {"customBounding", {{"min", {-408, 0, -408}}, {"max", {408, 1200, 408}}}}, {"maxRange", 10}}},
        {86,
         {{"gridSize", 2}, {"wanderRange", 6}, {"basId", 4519}, {"roughBounding", 1},
          {"cursors", {-1, 42, -1, -1, -1, -1}}, {"maxRange", 8}}},
        {107,
         {{"gridSize", 2}, {"wanderRange", 12}, {"basId", 4521}, {"roughBounding", 1},
          {"cursors", {-1, 42, -1, -1, -1, -1}}, {"backgroundSoundReady", 2901},
          {"backgroundSoundCrawl", 4334}, {"backgroundSoundWalk", 4334}, {"backgroundSoundRun", 4334},
          {"backgroundSoundRange", 5}, {"backgroundSoundVolume", 50}, {"maxRange", 14}}},
        {137,
         {{"wanderRange", 3}, {"basId", 503}, {"maxRange", 5}}},
        {151,
         {{"isOnMiniMap", false}, {"wanderRange", 0}, {"maxRange", 2}}},
        {192,
         {{"isAlwaysOnTop", true}, {"basId", 4269}, {"mapElementId", 627},
          {"cursors", {44, -1, -1, -1, -1, -1}}, {"maxRange", 5}}},
        {233,
         {{"isOnMiniMap", false}, {"isFamiliar", true}, {"wanderRange", 30000}, {"resizeX", 90},
          {"resizeY", 90}, {"resizeZ", 90}, {"basId", 4584}, {"maxRange", 30000}}},
        {415,
         {{"isActive", false}}},
        {476,
         {{"attackOpHasPriority", false}, {"wanderRange", 14}, {"turnSpeed", 0}, {"basId", 1919},
          {"mapElementId", 4147}, {"cursors", {-1, 42, -1, -1, -1, -1}}, {"maxRange", 120}}},
        {761,
         {{"isOnMiniMap", false}, {"isFamiliar", true}, {"wanderRange", 30000}, {"resizeX", 64},
          {"resizeY", 64}, {"resizeZ", 64}, {"basId", 127}, {"cursors", {44, -1, -1, 45, -1, -1}},
          {"maxRange", 30000}}},
        {1028,
         {{"walkSmoothing", false}, {"isAlwaysOnTop", true}, {"wanderRange", 100}, {"basId", 172},
          {"backgroundSoundReady", 7517}, {"backgroundSoundCrawl", 7517}, {"backgroundSoundWalk", 7517},
          {"backgroundSoundRun", 7517}, {"backgroundSoundRange", 5}, {"backgroundSoundVolume", 20},
          {"maxRange", 100}}},
        {1063,
         {{"wanderRange", 0}, {"turnSpeed", 1024}, {"basId", 4}, {"cursors", {44, -1, -1, -1, -1, -1}},
          {"maxRange", 0}}},
        {1099,
         {{"gridSize", 2}, {"wanderRange", 0}, {"turnSpeed", 20}, {"resizeX", 145}, {"resizeY", 145},
          {"resizeZ", 145}, {"basId", 1787}, {"maxRange", 2}}},
        {1192,
         {{"isAlwaysOnBottom", true}, {"basId", 4285}, {"cursors", {-1, 42, -1, -1, -1, -1}}}},
        {1532,
         {{"isOnMiniMap", false}, {"wanderRange", 0}, {"turnSpeed", 0}, {"basId", 128},
          {"cursors", {-1, -1, 65, -1, -1, -1}}, {"maxRange", 1}}},
        {3824,
         {{"wanderRange", 8}, {"basId", 3180}, {"cursors", {5, -1, -1, 44, 5, -1}}, {"maxRange", 10}}},
        {8727,
         {{"isAlwaysOnTop", true}, {"castsShadows", false}, {"wanderRange", 15}, {"basId", 2936},
          {"backgroundSoundReady", 39226}, {"backgroundSoundCrawl", 39226}, {"backgroundSoundWalk", 39226},
          {"backgroundSoundRun", 39226}, {"backgroundSoundRange", 5}, {"backgroundSoundVolume", 30},
          {"maxRange", 15}}},
        {12197,
         {{"isAlwaysOnTop", true}, {"wanderRange", 0}, {"roughBounding", 0}, {"maxRange", 50}}},
        {18879,
         {{"isAlwaysOnTop", true}, {"attackOpHasPriority", false}, {"gridSize", 3}, {"basId", 4807},
          {"roughBounding", 1}, {"priorityOffset", 10}, {"cursors", {-1, 42, -1, -1, -1, -1}}}},
        {25511,
         {{"gridSize", 5}, {"wanderRange", 0}, {"turnSpeed", 0}, {"basId", 4235},
          {"cursors", {44, -1, -1, -1, -1, -1}}, {"maxRange", 2}}},
        {30265,
         {{"isOnMiniMap", false}, {"isActive", false}, {"wanderRange", 30000}, {"basId", 4703},
          {"priorityOffset", -1}, {"maxRange", 30000}}},
    };
}

json npcFromCApi(nxt_cache *cache, int id)
{
    char *text = nullptr;
    size_t length = 0;
    if (nxt_get_npc_json(cache, id, &text, &length) != NXT_OK)
    {
        std::printf("    npc %d: %s\n", id, nxt_last_error());
        return json::object();
    }
    json doc = json::parse(text, text + length);
    nxt_free(text);
    return doc;
}

void checkPinnedNpcs(nxt_cache *cache)
{
    std::printf("pinned npcs through nxt_get_npc_json\n");
    for (const NpcPin &pin : npcPins())
    {
        const json doc = npcFromCApi(cache, pin.id);
        const json want = expectedFields(pin.overrides);
        json got = json::object();
        for (const auto &[key, value] : want.items())
        {
            if (doc.contains(key))
            {
                got[key] = doc.at(key);
            }
        }
        check(isSameDocument(got, want), "npc " + std::to_string(pin.id) + " " + pin.overrides.dump());
    }
}

struct SweepResult
{
    int total{};
    int aliasMismatches{};
    int rangeViolations{};
    std::map<std::string, int> changedByKey; // key -> records where it is not the default
};

SweepResult sweepNpcs(RSCache &cache)
{
    const int shift = nxt::typeDefaults().at("npc").shift;
    const json defaults = expectedFields(json::object());
    SweepResult result;
    for (int archiveId : cache.archiveIds(kNpcIndex))
    {
        Archive &archive = cache.archive(kNpcIndex, archiveId);
        for (const auto &[fileId, unused] : archive.files)
        {
            RSBuffer buffer = archive.readFile(fileId);
            if (buffer.buffer == nullptr || buffer.remaining() == 0)
            {
                continue;
            }
            NpcType npc;
            npc.id = (archiveId << shift) | fileId;
            npc.decode(buffer);
            const json doc = nxtdump::toJson(npc);
            result.total++;
            result.rangeViolations += npc.maxRange < npc.wanderRange ? 1 : 0;
            for (const auto &[oldKey, key] : deprecatedKeys())
            {
                result.aliasMismatches += doc.at(oldKey) != doc.at(key) ? 1 : 0;
            }
            for (const auto &[key, value] : defaults.items())
            {
                result.changedByKey[key] += doc.at(key) != value ? 1 : 0;
            }
        }
    }
    return result;
}

// How many records hold something other than the default, per field, counted from the raw
// bytes apart from this library.
void checkPinnedCounts(const SweepResult &sweep)
{
    const std::map<std::string, int> expected = {
        {"attackOpHasPriority", 4437},
        {"backgroundSoundCrawl", 1559},
        {"backgroundSoundDropoffRange", 0},
        {"backgroundSoundRange", 1559},
        {"backgroundSoundReady", 1559},
        {"backgroundSoundRun", 1559},
        {"backgroundSoundVolume", 1226},
        {"backgroundSoundWalk", 1559},
        {"basId", 28333},
        {"castsShadows", 170},
        {"cursors", 17396},
        {"customBounding", 541},
        {"gridSize", 5598},
        {"isActive", 578},
        {"isAlwaysOnBottom", 152},
        {"isAlwaysOnTop", 8732},
        {"isFamiliar", 1218},
        {"isOnMiniMap", 4865},
        {"mapElementId", 1284},
        {"maxRange", 21233},
        {"overlayHeight", 298},
        {"priorityOffset", 113},
        {"resizeX", 2628},
        {"resizeY", 2543},
        {"resizeZ", 2628},
        {"roughBounding", 206},
        {"turnSpeed", 3415},
        {"walkSmoothing", 129},
        {"wanderRange", 19231},
    };
    check(sweep.total == 33128, "33128 npcs");
    for (const auto &[key, count] : expected)
    {
        const int got = sweep.changedByKey.at(key);
        check(got == count, key + " is not the default on " + std::to_string(count) + " npcs (got " +
                                std::to_string(got) + ")");
    }
}

std::string cachePathFrom(int argc, char **argv)
{
    if (argc > 1)
    {
        return argv[1];
    }
    if (const char *env = std::getenv("NXTCACHE_TEST_CACHE"))
    {
        return env;
    }
    return R"(C:\ProgramData\Jagex\RuneScape)";
}

int runCache(const std::string &cachePath)
{
    if (!std::filesystem::exists(std::filesystem::path(cachePath) / "js5-18.jcache"))
    {
        std::printf("SKIP: no js5-18.jcache in %s\n", cachePath.c_str());
        return kExitSkip;
    }
    RSCache cache(cachePath);
    const int version = cache.indexVersion(kNpcIndex);
    std::printf("npc cache %s (index 18 v%d, pins taken at v%d)\n", cachePath.c_str(), version, kPinnedNpcVersion);

    const SweepResult sweep = sweepNpcs(cache);
    check(sweep.total > 0, "at least one npc decoded");
    check(sweep.aliasMismatches == 0, "every deprecated key equals its replacement on every npc");
    check(sweep.rangeViolations == 0, "maxRange is never below wanderRange");

    if (version == kPinnedNpcVersion)
    {
        checkPinnedCounts(sweep);
        nxt_cache *handle = nxt_cache_open_local(cachePath.c_str());
        check(handle != nullptr, "nxt_cache_open_local");
        if (handle != nullptr)
        {
            checkPinnedNpcs(handle);
            nxt_cache_close(handle);
        }
    }
    else
    {
        skipCheck("npc value and count pins (index 18 is v" + std::to_string(version) + ")");
    }
    std::printf("%s (%d failed, %d skipped)\n", failures == 0 ? "PASS" : "FAIL", failures, skippedChecks);
    return failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc > 1 && std::string(argv[1]) == "--offline")
    {
        return runOffline();
    }
    return runCache(cachePathFrom(argc, argv));
}
