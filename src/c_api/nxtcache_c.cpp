#define NXTCACHE_BUILDING

#include "c_api/nxtcache_c.h"
#include "c_api/Js5ServerConfig.h"

#include "config_types/ClientScript.h"
#include "config_types/GameVal.h"
#include "config_types/GameValDb.h"
#include "config_types/InterfaceTypes.h"
#include "config_types/ModelType.h"
#include "config_types/SpriteType.h"
#include "config_types/StatType.h"
#include "config_types/Types.h"
#include "config_types/VarPlayerType.h"
#include "core/Archive.h"
#include "core/CacheSource.h"
#include "core/DbRowProvider.h"
#include "core/RSCache.h"
#include "core/TypeMappings.h"
#include "dumper/Json.h"
#include "maps/MapSquare.h"
#include "maps/WorldMapElements.h"
#include "network/Js5Cache.h"
#include "network/Js5Compression.h"
#include "network/Js5Config.h"
#include "network/Js5Index.h"
#include "network/Js5Socket.h"
#include "render/IconRenderer.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace {

using json = nlohmann::json;

struct Cache
{
    std::unique_ptr<CacheSource> source;
    RSCache *local{nullptr};         // non-owning, only set if `source` is RSCache
    js5::Js5Cache *live{nullptr};    // non-owning, only set if `source` is Js5Cache
    std::string localPath;           // UTF-8 cache directory of a local cache
    bool isBeta{false};              // live: the beta endpoint; local: the beta fallback
    bool hasFallback{false};         // local: a live fallback is enabled
    std::unique_ptr<DbRowProvider> dbProvider;
    std::unique_ptr<maps::DefCache> mapDefs;   // memoizes loc/overlay defs across clip calls
};

thread_local std::string g_lastError;

// noexcept so a failed message allocation can never escape the C ABI: the
// message is dropped (left empty) instead.
void setError(const char *msg) noexcept
{
    try
    {
        g_lastError = msg ? msg : "";
    }
    catch (...)
    {
        g_lastError.clear();
    }
}

void setError(const std::string &msg) noexcept
{
    try
    {
        g_lastError = msg;
    }
    catch (...)
    {
        g_lastError.clear();
    }
}

char *dupString(const std::string &s)
{
    auto *buf = static_cast<char *>(std::malloc(s.size() + 1));
    if (!buf) return nullptr;
    std::memcpy(buf, s.data(), s.size());
    buf[s.size()] = '\0';
    return buf;
}

// Defaults index 28, group 9, file 0 (see config_types/StatType.h).
nxt_result loadStatDefaults(Cache &c, StatDefaults &out)
{
    constexpr int kDefaultsIndex = 28;
    constexpr int kStatsGroup = 9;
    auto &archive = c.source->archive(kDefaultsIndex, kStatsGroup);
    if (archive.id == -1)
    {
        setError("stat defaults (index 28, group 9) not in the cache");
        return NXT_ERR_IO;
    }
    auto buffer = archive.readFile(0);
    if (buffer.buffer == nullptr || buffer.remaining() == 0)
    {
        setError("stat defaults file is empty or unreadable");
        return NXT_ERR_IO;
    }
    try
    {
        out.decode(buffer);
    }
    catch (const std::runtime_error &e)
    {
        setError(std::string("stat defaults decode failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
    return NXT_OK;
}

// Loads the group and finds one stat; outStat points into outDefs.
nxt_result findStat(nxt_cache *handle, int statId, StatDefaults &outDefs, const StatType *&outStat)
{
    nxt_result rc = loadStatDefaults(*reinterpret_cast<Cache *>(handle), outDefs);
    if (rc != NXT_OK)
    {
        return rc;
    }
    outStat = outDefs.find(statId);
    if (outStat == nullptr)
    {
        setError("stat " + std::to_string(statId) + " not found");
        return NXT_ERR_NOT_FOUND;
    }
    return NXT_OK;
}

nxt_stat_info toStatInfo(const StatDefaults &defs, const StatType &s)
{
    nxt_stat_info info{};
    info.struct_size = sizeof(nxt_stat_info);
    info.version = NXT_STAT_INFO_VERSION;
    info.id = s.id;
    info.max_level = s.maxLevel;
    info.base_level = s.baseLevel;
    info.flags = s.flags;
    info.cap_level_raw = s.capLevelRaw;
    info.cap_level = s.capLevel;
    info.cap_xp_tenths = s.capXpTenths;
    info.xp_table_index = s.xpTableIndex;
    info.xp_table_length = static_cast<int32_t>(defs.xpTableFor(s).size());
    info.trailing_flag = s.trailingFlag ? 1 : 0;
    info.xp_table_index_invalid = s.hasInvalidXpTableIndex ? 1 : 0;
    return info;
}

// Look up the file matching `id` for the given mapping; return null if missing.
// Uses CacheSource virtuals so it works for both local and live caches.
template <typename T>
std::optional<T> decodeOne(CacheSource &cs, const nxt::TypeMapping &m, int id)
{
    int aid = m.archiveId;
    int file = id;
    if (aid == -1)
    {
        aid = id >> m.shift;
        file = id & ((1 << m.shift) - 1);
    }
    auto &archive = cs.archive(m.indexId, aid);
    if (archive.id == -1) return std::nullopt;
    auto buffer = archive.readFile(file);
    if (buffer.buffer == nullptr || buffer.remaining() == 0) return std::nullopt;
    T type{};
    type.id = id;
    type.decode(buffer);
    return type;
}

// Decode a single entry by its registered type name (resolves the TypeMapping).
template <typename T>
std::optional<T> decodeByName(CacheSource &cs, const char *name, int id)
{
    const auto &defs = nxt::typeDefaults();
    auto it = defs.find(name);
    if (it == defs.end()) return std::nullopt;
    return decodeOne<T>(cs, it->second, id);
}

// A config that stopped on an unknown opcode is missing every field after it, and a
// caller would take each gap for "absent" (a quest's progress var for "not tracked").
// True, with nxt_last_error naming the opcode, when the single-record call must fail.
template <typename T>
bool failOnUnknownOpcode(const T &entry, const std::string &typeName, int id)
{
    if constexpr (requires { entry.unknownOpcode; })
    {
        if (entry.unknownOpcode != -1)
        {
            setError(typeName + " " + std::to_string(id) + ": unknown opcode " +
                     std::to_string(entry.unknownOpcode));
            return true;
        }
    }
    return false;
}

template <typename T>
nxt_result getJsonGeneric(nxt_cache *handle, const std::string &typeName, int id,
                          char **out_json, size_t *out_len)
{
    if (!handle || !out_json || !out_len)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    const auto &defs = nxt::typeDefaults();
    auto it = defs.find(typeName);
    if (it == defs.end())
    {
        setError("unknown type: " + typeName);
        return NXT_ERR_INVALID;
    }
    try
    {
        auto entry = decodeOne<T>(*c->source, it->second, id);
        if (!entry)
        {
            setError(typeName + " " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        if (failOnUnknownOpcode(*entry, typeName, id))
        {
            return NXT_ERR_DECODE;
        }
        json doc = nxtdump::toJson(*entry);
        std::string s = doc.dump();
        char *buf = dupString(s);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = s.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("decode failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

// The handle keeps the rows only once they are loaded: a provider whose load() threw is
// empty, and would answer "not found" for every row from then on.
DbRowProvider &loadedDbRows(Cache &c)
{
    if (!c.dbProvider)
    {
        auto provider = std::make_unique<DbRowProvider>(c.source.get());
        provider->load();
        c.dbProvider = std::move(provider);
    }
    return *c.dbProvider;
}

// dbrow goes through DbRowProvider rather than the generic shard loader.
nxt_result getDbRowJson(nxt_cache *handle, int id, char **out_json, size_t *out_len)
{
    if (!handle || !out_json || !out_len)
    {
        setError("invalid argument");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        DbRowType *row = loadedDbRows(*c).get(id);
        if (!row || row->id == -1)
        {
            setError("dbrow " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        if (failOnUnknownOpcode(*row, "dbrow", id))
        {
            return NXT_ERR_DECODE;
        }
        json doc = nxtdump::toJson(*row);
        std::string s = doc.dump();
        char *buf = dupString(s);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = s.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("dbrow decode failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

// Iterate every archive/file for the given type, accumulate JSON entries.
template <typename T>
json dumpAll(CacheSource &cs, const nxt::TypeMapping &m, int limit)
{
    json out = json::array();
    auto wantMore = [&]() { return limit < 0 || static_cast<int>(out.size()) < limit; };

    if (m.archiveId == -1)
    {
        std::vector<int> aids = cs.archiveIds(m.indexId);
        for (int aid : aids)
        {
            if (!wantMore()) break;
            auto &archive = cs.archive(m.indexId, aid);
            if (archive.id == -1) continue;
            for (auto &[fid, fh] : archive.files)
            {
                if (!wantMore()) break;
                int actualId = (aid << m.shift) | fid;
                auto buffer = archive.readFile(fid);
                if (buffer.buffer == nullptr || buffer.remaining() == 0) continue;
                T type{};
                type.id = actualId;
                type.decode(buffer);
                out.push_back(nxtdump::toJson(type));
            }
        }
    }
    else
    {
        auto &archive = cs.archive(m.indexId, m.archiveId);
        if (archive.id != -1)
        {
            for (auto &[fid, fh] : archive.files)
            {
                if (!wantMore()) break;
                auto buffer = archive.readFile(fid);
                if (buffer.buffer == nullptr || buffer.remaining() == 0) continue;
                T type{};
                type.id = fid;
                type.decode(buffer);
                out.push_back(nxtdump::toJson(type));
            }
        }
    }
    return out;
}

// Enumerate every entry id of a config type from the reference tables alone
// (no archive blob decode). Sharded layouts combine (archiveId, fileId) into the
// entry id; single-archive layouts use the file ids directly; interfaces key one
// archive per id. Result is ascending.
std::vector<int> enumerateTypeIds(CacheSource &cs, const std::string &typeName,
                                  const nxt::TypeMapping &m)
{
    std::vector<int> ids;
    if (typeName == "if")
    {
        // One archive == one interface id; files are components, not entries.
        ids = cs.archiveIds(m.indexId);
    }
    else if (m.archiveId == -1)
    {
        for (int aid : cs.archiveIds(m.indexId))
        {
            for (int fid : cs.fileIds(m.indexId, aid))
            {
                ids.push_back((aid << m.shift) | fid);
            }
        }
    }
    else
    {
        ids = cs.fileIds(m.indexId, m.archiveId);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

// The version in an index's reference table. nullopt when no table could be read or it has
// no version, which CacheSource::indexVersion's 0 cannot tell from a stored 0.
std::optional<int> tableVersion(const Cache &c, int indexId)
{
    const auto versionOf = [](const auto &index)
    {
        return index.hasVersion ? std::optional<int>(index.version) : std::nullopt;
    };
    return c.local != nullptr ? versionOf(c.local->index(indexId)) : versionOf(c.live->index(indexId));
}

// Build the {archive,count,entries} JSON object for one gameval group (index-67
// archive). Returns null json if the group's archive or single file is absent.
// Shared by the single-group and dump-all C-ABI getters.
json buildGameValGroup(CacheSource &cs, int archiveId)
{
    auto &archive = cs.archive(nxt::kGameValIndex, archiveId);
    if (archive.id == -1)
    {
        return nullptr;
    }
    auto buffer = archive.readFile(0);
    if (buffer.buffer == nullptr || buffer.remaining() == 0)
    {
        return nullptr;
    }
    auto entries = nxt::decodeGameVals(buffer);
    json e = json::object();
    for (const auto &en : entries)
    {
        e[std::to_string(en.id)] = en.name;
    }
    return json{
        {"archive", archiveId},
        {"count", static_cast<int>(entries.size())},
        {"entries", std::move(e)},
    };
}

enum class VarpLookup
{
    Found,
    NotFound,
    IoError,
    DecodeError,
};

// Resolve one varp against config group 60. Distinguishes "group unreadable"
// (IoError: nothing is known about the id) from "id not in the group's file
// table" (NotFound) and "present but malformed" (DecodeError). Membership is
// checked on fileIds BEFORE readFile, because Archive::readFile inserts a
// default FileHeader for an unknown id. outType may be null (presence only).
VarpLookup lookupVarp(CacheSource &cs, int id, VarPlayerType *outType, std::string &outError)
{
    const nxt::TypeMapping &m = nxt::typeDefaults().at("varp");
    Archive &archive = cs.archive(m.indexId, m.archiveId);
    if (archive.id == -1 || !archive.loaded)
    {
        outError = "varp group (index " + std::to_string(m.indexId) + ", group " +
                   std::to_string(m.archiveId) + ") could not be read";
        return VarpLookup::IoError;
    }
    if (id < 0 || archive.fileIds.find(id) == archive.fileIds.end())
    {
        outError = "varp " + std::to_string(id) + " does not exist";
        return VarpLookup::NotFound;
    }
    if (outType == nullptr)
    {
        return VarpLookup::Found;
    }
    RSBuffer buffer = archive.readFile(id);
    VarPlayerType type{};
    type.id = id;
    const auto *bytes = reinterpret_cast<const uint8_t *>(buffer.buffer);
    if (bytes == nullptr || !type.decodeStrict(bytes + buffer.readPosition, buffer.remaining()))
    {
        outError = "varp " + std::to_string(id) + " exists but failed to decode";
        return VarpLookup::DecodeError;
    }
    *outType = type;
    return VarpLookup::Found;
}

nxt_result varpLookupResult(VarpLookup lookup)
{
    switch (lookup)
    {
        case VarpLookup::Found:
            return NXT_OK;
        case VarpLookup::NotFound:
            return NXT_ERR_NOT_FOUND;
        case VarpLookup::IoError:
            return NXT_ERR_IO;
        case VarpLookup::DecodeError:
            return NXT_ERR_DECODE;
    }
    return NXT_ERR_INTERNAL;
}

int32_t varpBaseType(const VarpDefault &def)
{
    if (!def.hasBaseType)
    {
        return NXT_VAR_BASE_UNKNOWN;
    }
    switch (def.baseType)
    {
        case BaseVarType::INTEGER:
            return NXT_VAR_BASE_INTEGER;
        case BaseVarType::LONG:
            return NXT_VAR_BASE_LONG;
        case BaseVarType::STRING:
            return NXT_VAR_BASE_STRING;
        case BaseVarType::COORDFINE:
            return NXT_VAR_BASE_COORDFINE;
    }
    return NXT_VAR_BASE_UNKNOWN;
}

int32_t varpDefaultRule(VarpDefaultRule rule)
{
    switch (rule)
    {
        case VarpDefaultRule::None:
            return NXT_VARP_DEFAULT_NONE;
        case VarpDefaultRule::Type:
            return NXT_VARP_DEFAULT_TYPE;
        case VarpDefaultRule::Domain:
            return NXT_VARP_DEFAULT_DOMAIN;
    }
    return NXT_VARP_DEFAULT_NONE;
}

nxt_varp_info toVarpInfo(const VarPlayerType &type)
{
    const VarpDefault def = type.resolveDefault();
    nxt_varp_info info{};
    info.struct_size = static_cast<uint32_t>(sizeof(nxt_varp_info));
    info.version = NXT_VARP_INFO_VERSION;
    info.id = type.id;
    info.type_id = type.typeId;
    info.base_type = varpBaseType(def);
    info.default_rule = varpDefaultRule(def.rule);
    info.default_value = def.value;
    info.op7_absent = type.flagOp7 ? 1 : 0;
    info.op8_present = type.flagOp8 ? 1 : 0;
    info.has_op4 = type.hasOp4 ? 1 : 0;
    info.op4 = type.op4;
    info.has_op5 = type.hasOp5 ? 1 : 0;
    info.op5 = type.op5;
    info.op110 = type.op110;
    return info;
}

// nxt_varp_info layout pins live in nxtcache_c.h (NXT_VARP_LAYOUT_ASSERT).

// Fetches the master reference table (file 255,255) over a fresh socket built
// from `config` and publishes its per-major CRCs. `fn` prefixes every error
// message. The outputs must be non-null and already cleared by the caller.
//
// The master index (file 255,255) doesn't share the format of a regular
// reference table, so Js5Index isn't used: the file is fetched raw,
// decompressed, and walked in the NXT master format (from OpenNXT's
// ChecksumTable.decode):
//   byte count
//   for each i in 0..count-1:
//     u32 BE crc
//     u32 BE version
//     u32 BE files
//     u32 BE size
//     byte[64] whirlpool
// -> 1 + count * 80 bytes (any trailing bytes are RSA-signed hash + slop)
nxt_result fetchMasterCrcsFrom(const char *fn, const js5::ServerConfig &config,
                               uint32_t **out_crcs, size_t *out_count)
{
    try
    {
        js5::Js5Socket socket(config);
        auto raw = socket.getFile(255, 255);
        auto bytes = js5::decompress(raw.data(), raw.size());
        if (bytes.empty())
        {
            setError(std::string(fn) + ": empty master index");
            return NXT_ERR_DECODE;
        }
        constexpr std::size_t entrySize = 4 + 4 + 4 + 4 + 64;
        const std::size_t count = static_cast<std::size_t>(bytes[0]);
        if (1 + count * entrySize > bytes.size())
        {
            setError(std::string(fn) + ": master count=" +
                     std::to_string(count) + " but only " +
                     std::to_string(bytes.size()) + " bytes available");
            return NXT_ERR_DECODE;
        }
        auto *buf = static_cast<uint32_t *>(std::malloc(count * sizeof(uint32_t)));
        if (!buf)
        {
            setError(std::string(fn) + ": out of memory");
            return NXT_ERR_INTERNAL;
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            const std::uint8_t *p = bytes.data() + 1 + i * entrySize;
            buf[i] = (std::uint32_t(p[0]) << 24) |
                     (std::uint32_t(p[1]) << 16) |
                     (std::uint32_t(p[2]) <<  8) |
                      std::uint32_t(p[3]);
        }
        *out_crcs  = buf;
        *out_count = count;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string(fn) + ": " + e.what());
        return NXT_ERR_IO;
    }
}

// Rejects null outputs, clears non-null ones. Returns false on a null output.
bool clearCrcOutputs(const char *fn, uint32_t **out_crcs, size_t *out_count)
{
    if (!out_crcs || !out_count)
    {
        setError(std::string(fn) + ": null output");
        return false;
    }
    *out_crcs  = nullptr;
    *out_count = 0;
    return true;
}

// Converts a caller config. NXT_OK with outConfig engaged; NXT_ERR_INVALID for
// a bad config, reported as "<fn>: <reason>"; NXT_ERR_INTERNAL if building the
// config or the message threw (bad_alloc), which must not escape the C ABI.
nxt_result resolveCallerConfig(const char *fn, const nxt_js5_server_config *config,
                               std::optional<js5::ServerConfig> &outConfig) noexcept
{
    try
    {
        js5::ServerConfig converted;
        std::string why;
        if (!nxt::capi::toServerConfig(config, converted, why))
        {
            setError(std::string(fn) + ": " + why);
            return NXT_ERR_INVALID;
        }
        outConfig.emplace(std::move(converted));
        return NXT_OK;
    }
    catch (...)
    {
        setError("out of memory converting the server config");
        return NXT_ERR_INTERNAL;
    }
}

// Wraps a live CacheSource made by `makeSource` in a handle. `what` prefixes
// the error message; returns NULL on failure.
template <typename MakeSource>
nxt_cache *openLiveImpl(const char *what, bool isBeta, MakeSource &&makeSource)
{
    try
    {
        auto wrap = std::make_unique<Cache>();
        std::unique_ptr<js5::Js5Cache> live = makeSource();
        wrap->live = live.get();
        wrap->isBeta = isBeta;
        wrap->source = std::move(live);
        return reinterpret_cast<nxt_cache *>(wrap.release());
    }
    catch (const std::exception &e)
    {
        setError(std::string(what) + " failed: " + e.what());
        return nullptr;
    }
}

// Runs `enable(RSCache &)` on a local cache; a live cache is a no-op. The first
// fallback enabled is the one in force (RSCache ignores later ones), so only it
// sets the handle's isBeta.
template <typename Enable>
nxt_result enableLiveFallbackImpl(nxt_cache *handle, bool isBeta, Enable &&enable)
{
    if (!handle)
    {
        setError("null handle");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    if (!c->local)
    {
        // Already a live cache — fallback is a no-op.
        return NXT_OK;
    }
    try
    {
        enable(*c->local);
        if (!c->hasFallback)
        {
            c->hasFallback = true;
            c->isBeta = isBeta;
        }
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("enable_live_fallback failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

// extra_meta_json -> meta pairs. NULL is no extra meta. Returns NXT_ERR_INVALID
// (with the reason set) for anything but an object of string values whose keys
// the library does not write itself.
nxt_result parseExtraMeta(const char *extraMetaJson,
                          std::vector<std::pair<std::string, std::string>> &outMeta)
{
    constexpr const char *fn = "nxt_build_gameval_db";
    if (extraMetaJson == nullptr)
    {
        return NXT_OK;
    }
    const json doc = json::parse(extraMetaJson, nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object())
    {
        setError(std::string(fn) + ": extra_meta_json is not a JSON object");
        return NXT_ERR_INVALID;
    }
    for (const auto &[key, value] : doc.items())
    {
        if (!value.is_string())
        {
            setError(std::string(fn) + ": extra_meta_json value for '" + key + "' is not a string");
            return NXT_ERR_INVALID;
        }
        if (nxt::isGameValMetaKeyReserved(key))
        {
            setError(std::string(fn) + ": extra_meta_json key '" + key + "' is written by the library");
            return NXT_ERR_INVALID;
        }
        outMeta.emplace_back(key, value.get<std::string>());
    }
    return NXT_OK;
}

nxt::GameValSourceInfo gameValSourceInfo(const Cache &c)
{
    nxt::GameValSourceInfo info;
    info.generator = "nxt_build_gameval_db";
    info.liveConfig = c.live != nullptr ? &c.live->serverConfig() : nullptr;
    info.isBeta = c.isBeta;
    info.hasFallback = c.hasFallback;
    info.cacheDir = std::filesystem::path(reinterpret_cast<const char8_t *>(c.localPath.c_str()));
    return info;
}

// The build itself, with every expected failure mapped to its result code.
nxt_result buildGameValDbImpl(Cache &c, const char *outPath, const char *extraMetaJson)
{
    constexpr const char *fn = "nxt_build_gameval_db";
    std::vector<std::pair<std::string, std::string>> extra;
    const nxt_result rc = parseExtraMeta(extraMetaJson, extra);
    if (rc != NXT_OK)
    {
        return rc;
    }
    if (!nxt::gameValIndexVersion(*c.source))
    {
        setError(std::string(fn) + ": cache has no gameval archives (index 67 absent or empty)");
        return NXT_ERR_NOT_FOUND;
    }
    std::vector<std::pair<std::string, std::string>> meta = nxt::gameValSourceMeta(*c.source, gameValSourceInfo(c));
    meta.insert(meta.end(), extra.begin(), extra.end());
    const std::filesystem::path out(reinterpret_cast<const char8_t *>(outPath));
    nxt::buildGameValDb(*c.source, out, meta);
    return NXT_OK;
}

}  // namespace

extern "C" {

const char *nxt_last_error(void)
{
    return g_lastError.c_str();
}

void nxt_free(void *ptr)
{
    std::free(ptr);
}

nxt_result nxt_fetch_master_crcs(uint32_t **out_crcs, size_t *out_count)
{
    constexpr const char *fn = "nxt_fetch_master_crcs";
    if (!clearCrcOutputs(fn, out_crcs, out_count))
    {
        return NXT_ERR_INVALID;
    }
    js5::ServerConfig config;
    try
    {
        config = js5::fetchServerConfig();
    }
    catch (const std::exception &e)
    {
        setError(std::string(fn) + ": " + e.what());
        return NXT_ERR_IO;
    }
    return fetchMasterCrcsFrom(fn, config, out_crcs, out_count);
}

nxt_result nxt_fetch_master_crcs_with_config(const nxt_js5_server_config *config,
                                             uint32_t **out_crcs, size_t *out_count)
{
    constexpr const char *fn = "nxt_fetch_master_crcs_with_config";
    if (!clearCrcOutputs(fn, out_crcs, out_count))
    {
        return NXT_ERR_INVALID;
    }
    std::optional<js5::ServerConfig> resolved;
    const nxt_result rc = resolveCallerConfig(fn, config, resolved);
    if (rc != NXT_OK)
    {
        return rc;
    }
    return fetchMasterCrcsFrom(fn, *resolved, out_crcs, out_count);
}

nxt_cache *nxt_cache_open_local(const char *cache_path)
{
    if (!cache_path)
    {
        setError("nxt_cache_open_local: null path");
        return nullptr;
    }
    try
    {
        auto wrap = std::make_unique<Cache>();
        auto local = std::make_unique<RSCache>(std::string(cache_path));
        wrap->local = local.get();
        wrap->localPath = cache_path;
        wrap->source = std::move(local);
        return reinterpret_cast<nxt_cache *>(wrap.release());
    }
    catch (const std::exception &e)
    {
        setError(std::string("open_local failed: ") + e.what());
        return nullptr;
    }
}

nxt_cache *nxt_cache_open_live(void)
{
    return openLiveImpl("open_live", /*isBeta=*/false, []() { return std::make_unique<js5::Js5Cache>(/*beta=*/false); });
}

nxt_cache *nxt_cache_open_live_beta(void)
{
    return openLiveImpl("open_live_beta", /*isBeta=*/true, []() { return std::make_unique<js5::Js5Cache>(/*beta=*/true); });
}

nxt_cache *nxt_cache_open_live_with_config(const nxt_js5_server_config *config)
{
    std::optional<js5::ServerConfig> resolved;
    if (resolveCallerConfig("nxt_cache_open_live_with_config", config, resolved) != NXT_OK)
    {
        return nullptr;
    }
    return openLiveImpl("open_live_with_config", /*isBeta=*/false,
                        [&resolved]() { return std::make_unique<js5::Js5Cache>(std::move(*resolved)); });
}

nxt_result nxt_cache_enable_live_fallback(nxt_cache *handle)
{
    return enableLiveFallbackImpl(handle, /*isBeta=*/false,
                                  [](RSCache &local) { local.enableLiveFallback(/*beta=*/false); });
}

nxt_result nxt_cache_enable_live_fallback_beta(nxt_cache *handle)
{
    return enableLiveFallbackImpl(handle, /*isBeta=*/true,
                                  [](RSCache &local) { local.enableLiveFallback(/*beta=*/true); });
}

nxt_result nxt_cache_enable_live_fallback_with_config(nxt_cache *handle,
                                                      const nxt_js5_server_config *config)
{
    std::optional<js5::ServerConfig> resolved;
    const nxt_result rc = resolveCallerConfig("nxt_cache_enable_live_fallback_with_config", config, resolved);
    if (rc != NXT_OK)
    {
        return rc;
    }
    return enableLiveFallbackImpl(handle, /*isBeta=*/false,
                                  [&resolved](RSCache &local) { local.enableLiveFallback(*resolved); });
}

void nxt_cache_close(nxt_cache *handle)
{
    if (!handle) return;
    auto *c = reinterpret_cast<Cache *>(handle);
    delete c;
}

nxt_result nxt_read_file_raw(nxt_cache *handle,
                             int index_id, int archive_id, int file_id,
                             uint8_t **out_data, size_t *out_size)
{
    if (!handle || !out_data || !out_size)
    {
        setError("invalid argument");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto &archive = c->source->archive(index_id, archive_id);
        if (archive.id == -1)
        {
            setError("archive not found");
            return NXT_ERR_NOT_FOUND;
        }
        auto buffer = archive.readFile(file_id);
        if (buffer.buffer == nullptr || buffer.remaining() == 0)
        {
            setError("file not found");
            return NXT_ERR_NOT_FOUND;
        }
        size_t n = buffer.remaining();
        auto *buf = static_cast<uint8_t *>(std::malloc(n));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        std::memcpy(buf, buffer.buffer + buffer.readPosition, n);
        *out_data = buf;
        *out_size = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("read_file_raw failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_list_archive_ids(nxt_cache *handle, int index_id,
                                int **out_ids, size_t *out_count)
{
    if (!handle || !out_ids || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        std::vector<int> ids = c->source->archiveIds(index_id);
        size_t n = ids.size();
        // malloc(0) may return NULL; allocate at least one slot so the caller
        // always receives a freeable, non-NULL pointer.
        auto *buf = static_cast<int *>(std::malloc((n != 0 ? n : 1) * sizeof(int)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        if (n != 0)
        {
            std::memcpy(buf, ids.data(), n * sizeof(int));
        }
        *out_ids = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("list_archive_ids failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_index_version(nxt_cache *handle, int index_id, int32_t *out_version)
{
    constexpr const char *fn = "nxt_index_version";
    constexpr int kMaxIndexId = 254;  // 255 is the master table
    if (out_version != nullptr)
    {
        *out_version = 0;
    }
    if (!handle || !out_version)
    {
        setError(std::string(fn) + ": null handle or out_version");
        return NXT_ERR_INVALID;
    }
    if (index_id < 0 || index_id > kMaxIndexId)
    {
        setError(std::string(fn) + ": index_id " + std::to_string(index_id) + " is outside 0..254");
        return NXT_ERR_INVALID;
    }
    try
    {
        const std::optional<int> version = tableVersion(*reinterpret_cast<Cache *>(handle), index_id);
        if (!version)
        {
            setError(std::string(fn) + ": index " + std::to_string(index_id) +
                     " has no readable reference table, or one without a version");
            return NXT_ERR_NOT_FOUND;
        }
        *out_version = *version;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string(fn) + ": " + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_get_gameval_group_json(nxt_cache *handle, const char *group_name,
                                      char **out_json, size_t *out_len)
{
    if (!handle || !group_name || !out_json || !out_len)
    {
        setError("invalid argument");
        return NXT_ERR_INVALID;
    }
    int aid = nxt::gameValGroupArchive(group_name);
    if (aid < 0)
    {
        setError(std::string("unknown gameval group: ") + group_name);
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        json group = buildGameValGroup(*c->source, aid);
        if (group.is_null())
        {
            setError(std::string("gameval group not found: ") + group_name);
            return NXT_ERR_NOT_FOUND;
        }
        group["type"] = group_name;
        std::string s = group.dump();
        char *buf = dupString(s);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = s.size();
        return NXT_OK;
    }
    catch (const std::exception &ex)
    {
        setError(std::string("gameval decode failed: ") + ex.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_dump_gamevals_json(nxt_cache *handle, char **out_json, size_t *out_len)
{
    if (!handle || !out_json || !out_len)
    {
        setError("invalid argument");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        json groups = json::object();
        long long total = 0;
        for (const auto &[aid, name] : nxt::gameValGroups())
        {
            json group = buildGameValGroup(*c->source, aid);
            if (group.is_null())
            {
                continue;
            }
            total += group.value("count", 0);
            groups[name] = std::move(group);
        }
        json doc = {
            {"index", nxt::kGameValIndex},
            {"total", total},
            {"groups", std::move(groups)},
        };
        std::string s = doc.dump();
        char *buf = dupString(s);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = s.size();
        return NXT_OK;
    }
    catch (const std::exception &ex)
    {
        setError(std::string("gameval dump failed: ") + ex.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_gameval_index_version(nxt_cache *handle, int32_t *out_version)
{
    constexpr const char *fn = "nxt_gameval_index_version";
    if (out_version != nullptr)
    {
        *out_version = 0;
    }
    if (!handle || !out_version)
    {
        setError(std::string(fn) + ": null handle or out_version");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        const std::optional<int> version = nxt::gameValIndexVersion(*c->source);
        if (!version)
        {
            setError(std::string(fn) + ": cache has no gameval archives (index 67 absent or empty)");
            return NXT_ERR_NOT_FOUND;
        }
        *out_version = *version;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string(fn) + ": " + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_build_gameval_db(nxt_cache *handle, const char *out_path, const char *extra_meta_json)
{
    constexpr const char *fn = "nxt_build_gameval_db";
    if (!handle || !out_path || out_path[0] == '\0')
    {
        setError(std::string(fn) + ": null handle, or null or empty out_path");
        return NXT_ERR_INVALID;
    }
    try
    {
        return buildGameValDbImpl(*reinterpret_cast<Cache *>(handle), out_path, extra_meta_json);
    }
    catch (const nxt::GameValDbIoError &e)
    {
        setError(std::string(fn) + ": " + e.what());
        return NXT_ERR_IO;
    }
    catch (const std::bad_alloc &)
    {
        setError(std::string(fn) + ": out of memory");
        return NXT_ERR_INTERNAL;
    }
    catch (const std::filesystem::filesystem_error &e)
    {
        setError(std::string(fn) + ": " + e.what());
        return NXT_ERR_IO;
    }
    catch (const std::runtime_error &e)
    {
        // The cache: an archive missing, undecodable, or a wrong bit table.
        setError(std::string(fn) + ": " + e.what());
        return NXT_ERR_DECODE;
    }
    catch (const std::exception &e)
    {
        setError(std::string(fn) + ": unexpected: " + e.what());
        return NXT_ERR_INTERNAL;
    }
}

nxt_result nxt_get_mapsquare_clip(nxt_cache *handle, int square_x, int square_y,
                                  uint32_t **out_clip, size_t *out_count,
                                  uint8_t *out_plane_mask)
{
    if (!handle || !out_clip || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        if (!c->mapDefs)
        {
            c->mapDefs = std::make_unique<maps::DefCache>();
        }
        maps::MapSquareClip clip;
        if (!maps::buildMapSquareClip(*c->source, square_x, square_y, *c->mapDefs, clip))
        {
            setError("map square " + std::to_string(square_x) + "," + std::to_string(square_y)
                     + " not present");
            return NXT_ERR_NOT_FOUND;
        }
        const size_t words = static_cast<size_t>(maps::MapSquareClip::PLANES)
                             * maps::MapSquareClip::SIZE * maps::MapSquareClip::SIZE;
        auto *buf = static_cast<uint32_t *>(std::malloc(words * sizeof(uint32_t)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        std::memcpy(buf, clip.flags, words * sizeof(uint32_t));
        *out_clip = buf;
        *out_count = words;
        if (out_plane_mask)
        {
            *out_plane_mask = clip.planeMask;
        }
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_mapsquare_clip failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

static_assert(sizeof(nxt_crossing) == sizeof(maps::Crossing),
              "nxt_crossing must alias maps::Crossing byte-for-byte");

nxt_result nxt_get_mapsquare_crossings(nxt_cache *handle, int square_x, int square_y,
                                       nxt_crossing **out_crossings, size_t *out_count)
{
    if (!handle || !out_crossings || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_crossings = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        if (!c->mapDefs)
        {
            c->mapDefs = std::make_unique<maps::DefCache>();
        }
        maps::MapSquareClip clip;
        std::vector<maps::Crossing> crossings;
        if (!maps::buildMapSquareClip(*c->source, square_x, square_y, *c->mapDefs, clip, &crossings))
        {
            setError("map square " + std::to_string(square_x) + "," + std::to_string(square_y)
                     + " not present");
            return NXT_ERR_NOT_FOUND;
        }
        if (crossings.empty())
        {
            return NXT_OK;
        }
        auto *buf = static_cast<nxt_crossing *>(std::malloc(crossings.size() * sizeof(nxt_crossing)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        std::memcpy(buf, crossings.data(), crossings.size() * sizeof(nxt_crossing));
        *out_crossings = buf;
        *out_count = crossings.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_mapsquare_crossings failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_mapsquare_clip_and_crossings(nxt_cache *handle, int square_x, int square_y,
                                                uint32_t **out_clip, size_t *out_clip_count,
                                                uint8_t *out_plane_mask,
                                                nxt_crossing **out_crossings,
                                                size_t *out_crossing_count)
{
    if (!handle || !out_clip || !out_clip_count || !out_crossings || !out_crossing_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_crossings = nullptr;
    *out_crossing_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        if (!c->mapDefs)
        {
            c->mapDefs = std::make_unique<maps::DefCache>();
        }
        maps::MapSquareClip clip;
        std::vector<maps::Crossing> crossings;
        // One decode, both products: buildMapSquareClip already fills the
        // crossing sink alongside the clip grid when one is supplied.
        if (!maps::buildMapSquareClip(*c->source, square_x, square_y, *c->mapDefs, clip, &crossings))
        {
            setError("map square " + std::to_string(square_x) + "," + std::to_string(square_y)
                     + " not present");
            return NXT_ERR_NOT_FOUND;
        }
        const size_t words = static_cast<size_t>(maps::MapSquareClip::PLANES)
                             * maps::MapSquareClip::SIZE * maps::MapSquareClip::SIZE;
        auto *clipBuf = static_cast<uint32_t *>(std::malloc(words * sizeof(uint32_t)));
        if (!clipBuf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        nxt_crossing *crossingBuf = nullptr;
        if (!crossings.empty())
        {
            crossingBuf =
                static_cast<nxt_crossing *>(std::malloc(crossings.size() * sizeof(nxt_crossing)));
            if (!crossingBuf)
            {
                // Publish neither buffer: the caller frees only what a
                // successful call handed it, so a half-published pair would
                // leak the clip grid on every failure path.
                std::free(clipBuf);
                setError("malloc failed");
                return NXT_ERR_INTERNAL;
            }
            std::memcpy(crossingBuf, crossings.data(), crossings.size() * sizeof(nxt_crossing));
        }
        std::memcpy(clipBuf, clip.flags, words * sizeof(uint32_t));
        *out_clip = clipBuf;
        *out_clip_count = words;
        if (out_plane_mask)
        {
            *out_plane_mask = clip.planeMask;
        }
        *out_crossings = crossingBuf;
        *out_crossing_count = crossings.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_mapsquare_clip_and_crossings failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_mapsquare_locs(nxt_cache *handle, int square_x, int square_y,
                                  nxt_loc_spawn **out_locs, size_t *out_count)
{
    if (!handle || !out_locs || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_locs = nullptr;
    *out_count = 0;
    // The archive id keeps only 7 bits of x, and world tiles must fit the
    // record's uint16 fields; anything outside would alias or truncate.
    if (square_x < 0 || square_x >= 128 || square_y < 0 || square_y >= 1024)
    {
        setError("invalid argument: map square " + std::to_string(square_x) + ","
                 + std::to_string(square_y) + " out of range");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        std::vector<maps::LocSpawn> locs;
        if (!maps::buildMapSquareLocs(*c->source, square_x, square_y, locs))
        {
            setError("map square " + std::to_string(square_x) + "," + std::to_string(square_y)
                     + " not present");
            return NXT_ERR_NOT_FOUND;
        }
        if (locs.empty())
        {
            return NXT_OK;
        }
        auto *buf = static_cast<nxt_loc_spawn *>(std::malloc(locs.size() * sizeof(nxt_loc_spawn)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        // maps::LocSpawn is int-wide, so this is a field-wise narrowing copy, not
        // a memcpy. The range check above keeps world_x/world_y in uint16; the
        // decoder bounds plane (0..3), shape (5 bits) and rotation (2 bits).
        for (size_t i = 0; i < locs.size(); i++)
        {
            const maps::LocSpawn &loc = locs[i];
            buf[i].object_id = static_cast<int32_t>(loc.objectId);
            buf[i].world_x = static_cast<uint16_t>(loc.worldX);
            buf[i].world_y = static_cast<uint16_t>(loc.worldY);
            buf[i].plane = static_cast<uint8_t>(loc.plane);
            buf[i].shape = static_cast<uint8_t>(loc.shape);
            buf[i].rotation = static_cast<uint8_t>(loc.rotation);
            buf[i]._pad = 0;
        }
        *out_locs = buf;
        *out_count = locs.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_mapsquare_locs failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

namespace
{

// Copies decoded placements into a malloc'd C array (nullptr for an empty list).
// The decoder bounds x/y to 14 bits, plane to 2 and flags to 8, so every
// narrowing below is lossless. Returns false only when malloc fails.
bool exportWmePlacements(const std::vector<maps::WorldMapElementPlacement> &placements,
                         nxt_wme_placement **outPlacements, size_t *outCount)
{
    if (placements.empty())
    {
        return true;
    }
    auto *buf = static_cast<nxt_wme_placement *>(
        std::malloc(placements.size() * sizeof(nxt_wme_placement)));
    if (!buf)
    {
        return false;
    }
    for (size_t i = 0; i < placements.size(); i++)
    {
        const maps::WorldMapElementPlacement &p = placements[i];
        buf[i].area_id = static_cast<int32_t>(p.areaId);
        buf[i].element_id = static_cast<int32_t>(p.elementId);
        buf[i].world_x = static_cast<uint16_t>(p.worldX);
        buf[i].world_y = static_cast<uint16_t>(p.worldY);
        buf[i].plane = static_cast<uint8_t>(p.plane);
        buf[i].flags = static_cast<uint8_t>(p.flags);
        buf[i]._pad = 0;
    }
    *outPlacements = buf;
    *outCount = placements.size();
    return true;
}

// Decodes one area and drops its archive afterwards: the element list is a few
// hundred bytes, but the archive also carries the area's geography (megabytes
// for the main map), which nothing else here needs kept.
maps::WorldMapAreaResult readWmeArea(CacheSource &source, int areaId,
                                     std::vector<maps::WorldMapElementPlacement> &outPlacements)
{
    maps::WorldMapAreaResult result = maps::buildWorldMapAreaElements(source, areaId, outPlacements);
    source.evictArchive(maps::kWorldMapElementIndex, areaId);
    return result;
}

}  // namespace

nxt_result nxt_get_worldmap_area_elements(nxt_cache *handle, int area_id,
                                          nxt_wme_placement **out_placements, size_t *out_count)
{
    if (!handle || !out_placements || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_placements = nullptr;
    *out_count = 0;
    if (area_id < 0)
    {
        setError("invalid argument: world map area " + std::to_string(area_id) + " is negative");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        std::vector<maps::WorldMapElementPlacement> placements;
        switch (readWmeArea(*c->source, area_id, placements))
        {
        case maps::WorldMapAreaResult::Absent:
            setError("world map area " + std::to_string(area_id) + " not present");
            return NXT_ERR_NOT_FOUND;
        case maps::WorldMapAreaResult::Malformed:
            setError("world map area " + std::to_string(area_id) + ": malformed element file");
            return NXT_ERR_DECODE;
        case maps::WorldMapAreaResult::Ok:
            break;
        }
        if (!exportWmePlacements(placements, out_placements, out_count))
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_worldmap_area_elements failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_worldmap_elements(nxt_cache *handle, nxt_wme_placement **out_placements,
                                     size_t *out_count)
{
    if (!handle || !out_placements || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_placements = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        std::vector<int> areaIds = c->source->archiveIds(maps::kWorldMapElementIndex);
        std::sort(areaIds.begin(), areaIds.end());
        std::vector<maps::WorldMapElementPlacement> all;
        std::vector<maps::WorldMapElementPlacement> area;
        for (int areaId : areaIds)
        {
            maps::WorldMapAreaResult result = readWmeArea(*c->source, areaId, area);
            if (result == maps::WorldMapAreaResult::Malformed)
            {
                setError("world map area " + std::to_string(areaId) + ": malformed element file");
                return NXT_ERR_DECODE;
            }
            // The reference table declares an element file for this area but the
            // cache holds no data for it (a local cache without a live fallback).
            // Fail rather than return a list that silently lacks the area.
            if (result == maps::WorldMapAreaResult::Absent)
            {
                setError("world map area " + std::to_string(areaId)
                         + " declares elements but is not present in the cache");
                return NXT_ERR_NOT_FOUND;
            }
            all.insert(all.end(), area.begin(), area.end());
        }
        if (!exportWmePlacements(all, out_placements, out_count))
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_worldmap_elements failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

#define NXT_GETTER(suffix, T) \
    nxt_result nxt_get_##suffix##_json(nxt_cache *h, int id, char **out, size_t *len) \
    { return getJsonGeneric<T>(h, #suffix, id, out, len); }

NXT_GETTER(npc,      NpcType)
NXT_GETTER(item,     ItemType)
NXT_GETTER(loc,      LocationType)
NXT_GETTER(seq,      SequenceType)
NXT_GETTER(varbit,   VarbitType)
NXT_GETTER(enum,     EnumType)
NXT_GETTER(struct,   StructType)
NXT_GETTER(inv,      InventoryType)
NXT_GETTER(param,    ParamType)
NXT_GETTER(quest,    QuestType)
NXT_GETTER(underlay, UnderlayType)
NXT_GETTER(overlay,  OverlayType)
NXT_GETTER(worldmap, WorldMapElementType)
NXT_GETTER(sprite,   SpriteType)
NXT_GETTER(model,    ModelType)

#undef NXT_GETTER

nxt_result nxt_get_dbrow_json(nxt_cache *h, int id, char **out, size_t *len)
{
    return getDbRowJson(h, id, out, len);
}

// Interfaces are addressed differently from every other config type: one
// archive in JS5 index 3 is one interface, and each file in that archive is
// a component. We sweep the archive ourselves rather than going through
// decodeOne<T>() (which assumes one file = one config entry).
nxt_result nxt_get_if_json(nxt_cache *handle, int id, char **out_json, size_t *out_len)
{
    if (!handle || !out_json || !out_len)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto &archive = c->source->archive(3, id);
        if (archive.id == -1)
        {
            setError("interface " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        InterfaceDef def;
        def.id = id;
        for (auto &[fid, fh] : archive.files)
        {
            auto buffer = archive.readFile(fid);
            if (buffer.buffer == nullptr || buffer.remaining() == 0) continue;
            InterfaceComponentDef comp;
            comp.id = fid;
            comp.decode(buffer);
            def.components.emplace(fid, std::move(comp));
        }
        if (def.components.empty())
        {
            setError("interface " + std::to_string(id) + " has no components");
            return NXT_ERR_NOT_FOUND;
        }
        json doc = nxtdump::toJson(def);
        std::string s = doc.dump();
        char *buf = dupString(s);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = s.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("decode failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

/* ---- Sprite raw getters ------------------------------------------------- */

nxt_result nxt_get_sprite_info(nxt_cache *handle, int id,
                               int32_t *out_frame_count, int32_t *out_canvas_w,
                               int32_t *out_canvas_h, int32_t *out_palette_count)
{
    if (!handle)
    {
        setError("invalid argument: null handle");
        return NXT_ERR_INVALID;
    }
    if (out_frame_count)   *out_frame_count = 0;
    if (out_canvas_w)      *out_canvas_w = 0;
    if (out_canvas_h)      *out_canvas_h = 0;
    if (out_palette_count) *out_palette_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto sprite = decodeByName<SpriteType>(*c->source, "sprite", id);
        if (!sprite)
        {
            setError("sprite " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        if (out_frame_count)   *out_frame_count = static_cast<int32_t>(sprite->frames.size());
        if (out_canvas_w)      *out_canvas_w = sprite->canvasWidth;
        if (out_canvas_h)      *out_canvas_h = sprite->canvasHeight;
        if (out_palette_count) *out_palette_count = sprite->paletteCount;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_sprite_info failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_sprite_frame_rgba(nxt_cache *handle, int id, int frame_index,
                                     uint8_t **out_rgba, size_t *out_count,
                                     int32_t *out_width, int32_t *out_height,
                                     int32_t *out_offset_x, int32_t *out_offset_y)
{
    if (!handle || !out_rgba || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_rgba = nullptr;
    *out_count = 0;
    if (out_width)    *out_width = 0;
    if (out_height)   *out_height = 0;
    if (out_offset_x) *out_offset_x = 0;
    if (out_offset_y) *out_offset_y = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto sprite = decodeByName<SpriteType>(*c->source, "sprite", id);
        if (!sprite)
        {
            setError("sprite " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        if (frame_index < 0 || frame_index >= static_cast<int>(sprite->frames.size()))
        {
            setError("sprite frame index out of range");
            return NXT_ERR_INVALID;
        }
        const SpriteFrame &f = sprite->frames[static_cast<size_t>(frame_index)];
        const size_t n = f.rgba.size();
        // malloc(0) may return NULL; hand back a freeable pointer regardless.
        auto *buf = static_cast<uint8_t *>(std::malloc(n != 0 ? n : 1));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        if (n != 0) std::memcpy(buf, f.rgba.data(), n);
        *out_rgba = buf;
        *out_count = n;
        if (out_width)    *out_width = f.width;
        if (out_height)   *out_height = f.height;
        if (out_offset_x) *out_offset_x = f.offsetX;
        if (out_offset_y) *out_offset_y = f.offsetY;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_sprite_frame_rgba failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

/* ---- Model raw getters -------------------------------------------------- */

nxt_result nxt_get_model_info(nxt_cache *handle, int id, nxt_model_info *out_info)
{
    if (!handle || !out_info)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto model = decodeByName<ModelType>(*c->source, "model", id);
        if (!model)
        {
            setError("model " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        out_info->format       = model->format;
        out_info->version      = model->version;
        out_info->mesh_count   = static_cast<int32_t>(model->renders.size());
        out_info->vertex_count = model->vertexCount;
        out_info->face_count   = model->totalFaces;
        out_info->min_x = model->minX; out_info->max_x = model->maxX;
        out_info->min_y = model->minY; out_info->max_y = model->maxY;
        out_info->min_z = model->minZ; out_info->max_z = model->maxZ;
        out_info->has_skins  = model->hasSkin ? 1 : 0;
        out_info->has_colors = model->vertexColors.empty() ? 0 : 1;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_model_info failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_model_vertices(nxt_cache *handle, int id,
                                  int32_t **out_xyz, size_t *out_count)
{
    if (!handle || !out_xyz || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_xyz = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto model = decodeByName<ModelType>(*c->source, "model", id);
        if (!model)
        {
            setError("model " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        const size_t n = static_cast<size_t>(model->vertexCount) * 3;
        auto *buf = static_cast<int32_t *>(std::malloc((n != 0 ? n : 1) * sizeof(int32_t)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        for (int i = 0; i < model->vertexCount; ++i)
        {
            buf[i * 3 + 0] = model->vx[static_cast<size_t>(i)];
            buf[i * 3 + 1] = model->vy[static_cast<size_t>(i)];
            buf[i * 3 + 2] = model->vz[static_cast<size_t>(i)];
        }
        *out_xyz = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_model_vertices failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_model_normals(nxt_cache *handle, int id,
                                 int8_t **out_xyz, size_t *out_count)
{
    if (!handle || !out_xyz || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_xyz = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto model = decodeByName<ModelType>(*c->source, "model", id);
        if (!model)
        {
            setError("model " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        const size_t n = static_cast<size_t>(model->vertexCount) * 3;
        auto *buf = static_cast<int8_t *>(std::malloc(n != 0 ? n : 1));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        const bool haveNormals = !model->nx.empty();
        for (int i = 0; i < model->vertexCount; ++i)
        {
            buf[i * 3 + 0] = haveNormals ? static_cast<int8_t>(model->nx[static_cast<size_t>(i)]) : 0;
            buf[i * 3 + 1] = haveNormals ? static_cast<int8_t>(model->ny[static_cast<size_t>(i)]) : 0;
            buf[i * 3 + 2] = haveNormals ? static_cast<int8_t>(model->nz[static_cast<size_t>(i)]) : 0;
        }
        *out_xyz = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_model_normals failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_model_uvs(nxt_cache *handle, int id,
                             float **out_uv, size_t *out_count)
{
    if (!handle || !out_uv || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_uv = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto model = decodeByName<ModelType>(*c->source, "model", id);
        if (!model)
        {
            setError("model " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        const size_t n = static_cast<size_t>(model->vertexCount) * 2;
        auto *buf = static_cast<float *>(std::malloc((n != 0 ? n : 1) * sizeof(float)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        const bool haveUv = !model->u.empty();
        for (int i = 0; i < model->vertexCount; ++i)
        {
            buf[i * 2 + 0] = haveUv ? model->u[static_cast<size_t>(i)] : 0.0f;
            buf[i * 2 + 1] = haveUv ? model->v[static_cast<size_t>(i)] : 0.0f;
        }
        *out_uv = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_model_uvs failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_model_colors(nxt_cache *handle, int id,
                                uint32_t **out_colors, size_t *out_count)
{
    if (!handle || !out_colors || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_colors = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto model = decodeByName<ModelType>(*c->source, "model", id);
        if (!model)
        {
            setError("model " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        if (model->vertexColors.empty())
        {
            return NXT_OK;   // no per-vertex colours
        }
        const size_t n = model->vertexColors.size();
        auto *buf = static_cast<uint32_t *>(std::malloc(n * sizeof(uint32_t)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        for (size_t i = 0; i < n; ++i)
        {
            uint32_t col = static_cast<uint32_t>(model->vertexColors[i] & 0xFFFF);
            uint32_t a = (i < model->vertexAlphas.size())
                             ? static_cast<uint32_t>(model->vertexAlphas[i] & 0xFF) : 0xFF;
            buf[i] = (col << 8) | a;
        }
        *out_colors = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_model_colors failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_model_faces(nxt_cache *handle, int id,
                               nxt_model_face **out_faces, size_t *out_count)
{
    if (!handle || !out_faces || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_faces = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto model = decodeByName<ModelType>(*c->source, "model", id);
        if (!model)
        {
            setError("model " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        std::vector<nxt_model_face> faces;
        faces.reserve(static_cast<size_t>(model->totalFaces));
        for (const auto &render : model->renders)
        {
            const size_t tris = render.indices.size() / 3;
            for (size_t t = 0; t < tris; ++t)
            {
                nxt_model_face f;
                f.a = render.indices[t * 3 + 0];
                f.b = render.indices[t * 3 + 1];
                f.c = render.indices[t * 3 + 2];
                f.material = render.materialArgument;
                faces.push_back(f);
            }
        }
        const size_t n = faces.size();
        auto *buf = static_cast<nxt_model_face *>(
            std::malloc((n != 0 ? n : 1) * sizeof(nxt_model_face)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        if (n != 0) std::memcpy(buf, faces.data(), n * sizeof(nxt_model_face));
        *out_faces = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_model_faces failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

/* ---- Inventory icon rendering ------------------------------------------- */

nxt_result nxt_render_item_icon(nxt_cache *handle, int id,
                                int width, int height, int supersample,
                                uint8_t **out_rgba, size_t *out_count)
{
    if (!handle || !out_rgba || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_rgba = nullptr;
    *out_count = 0;
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
    {
        setError("invalid icon dimensions (expected 1..4096)");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        auto item = decodeByName<ItemType>(*c->source, "item", id);
        if (!item)
        {
            setError("item " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        if (item->modelID <= 0)
        {
            setError("item " + std::to_string(id) + " has no inventory model");
            return NXT_ERR_NOT_FOUND;
        }
        auto model = decodeByName<ModelType>(*c->source, "model", item->modelID);
        if (!model)
        {
            setError("inventory model " + std::to_string(item->modelID) + " not found");
            return NXT_ERR_NOT_FOUND;
        }

        nxtrender::IconParams p;
        p.zoom2d    = item->modelZoom;
        p.xan2d     = item->modelRotationX;
        p.yan2d     = item->modelRotationY;
        p.zan2d     = item->modelAngleZ;
        p.offsetX2d = item->modelOffsetX;
        p.offsetY2d = item->modelOffsetY;
        p.resizeX   = item->resizeX;
        p.resizeY   = item->resizeY;
        p.resizeZ   = item->resizeZ;
        p.ambient   = item->ambient;
        p.contrast  = item->contrast;
        p.origColors = item->originalColors;
        p.replColors = item->replacementColors;
        p.supersample = supersample <= 0 ? 4 : supersample;

        auto icon = nxtrender::renderModelIcon(*model, p, width, height);
        const size_t n = icon.rgba.size();
        auto *buf = static_cast<uint8_t *>(std::malloc(n != 0 ? n : 1));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        if (n != 0) std::memcpy(buf, icon.rgba.data(), n);
        *out_rgba = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("render_item_icon failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_get_json(nxt_cache *handle, const char *type_name, int id,
                        char **out_json, size_t *out_len)
{
    if (!type_name)
    {
        setError("null type_name");
        return NXT_ERR_INVALID;
    }
    std::string t(type_name);
    if (t == "npc")      return nxt_get_npc_json(handle, id, out_json, out_len);
    if (t == "item")     return nxt_get_item_json(handle, id, out_json, out_len);
    if (t == "loc")      return nxt_get_loc_json(handle, id, out_json, out_len);
    if (t == "seq")      return nxt_get_seq_json(handle, id, out_json, out_len);
    if (t == "varbit")   return nxt_get_varbit_json(handle, id, out_json, out_len);
    if (t == "varp")     return nxt_get_varp_json(handle, id, out_json, out_len);
    if (t == "enum")     return nxt_get_enum_json(handle, id, out_json, out_len);
    if (t == "struct")   return nxt_get_struct_json(handle, id, out_json, out_len);
    if (t == "inv")      return nxt_get_inv_json(handle, id, out_json, out_len);
    if (t == "param")    return nxt_get_param_json(handle, id, out_json, out_len);
    if (t == "quest")    return nxt_get_quest_json(handle, id, out_json, out_len);
    if (t == "underlay") return nxt_get_underlay_json(handle, id, out_json, out_len);
    if (t == "overlay")  return nxt_get_overlay_json(handle, id, out_json, out_len);
    if (t == "worldmap") return nxt_get_worldmap_json(handle, id, out_json, out_len);
    if (t == "dbrow")    return nxt_get_dbrow_json(handle, id, out_json, out_len);
    if (t == "if")       return nxt_get_if_json(handle, id, out_json, out_len);
    if (t == "sprite")   return nxt_get_sprite_json(handle, id, out_json, out_len);
    if (t == "model")    return nxt_get_model_json(handle, id, out_json, out_len);
    setError("unknown type: " + t);
    return NXT_ERR_INVALID;
}

nxt_result nxt_dump_all_json(nxt_cache *handle, const char *type_name, int limit_or_neg1,
                             char **out_json, size_t *out_len)
{
    if (!handle || !type_name || !out_json || !out_len)
    {
        setError("invalid argument");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    std::string t(type_name);
    const auto &defs = nxt::typeDefaults();
    auto it = defs.find(t);
    if (it == defs.end())
    {
        setError("unknown type: " + t);
        return NXT_ERR_INVALID;
    }

    try
    {
        json arr;
        if      (t == "npc")      arr = dumpAll<NpcType>(*c->source, it->second, limit_or_neg1);
        else if (t == "item")     arr = dumpAll<ItemType>(*c->source, it->second, limit_or_neg1);
        else if (t == "loc")      arr = dumpAll<LocationType>(*c->source, it->second, limit_or_neg1);
        else if (t == "seq")      arr = dumpAll<SequenceType>(*c->source, it->second, limit_or_neg1);
        else if (t == "varbit")   arr = dumpAll<VarbitType>(*c->source, it->second, limit_or_neg1);
        else if (t == "varp")     arr = dumpAll<VarPlayerType>(*c->source, it->second, limit_or_neg1);
        else if (t == "enum")     arr = dumpAll<EnumType>(*c->source, it->second, limit_or_neg1);
        else if (t == "struct")   arr = dumpAll<StructType>(*c->source, it->second, limit_or_neg1);
        else if (t == "inv")      arr = dumpAll<InventoryType>(*c->source, it->second, limit_or_neg1);
        else if (t == "param")    arr = dumpAll<ParamType>(*c->source, it->second, limit_or_neg1);
        else if (t == "quest")    arr = dumpAll<QuestType>(*c->source, it->second, limit_or_neg1);
        else if (t == "underlay") arr = dumpAll<UnderlayType>(*c->source, it->second, limit_or_neg1);
        else if (t == "overlay")  arr = dumpAll<OverlayType>(*c->source, it->second, limit_or_neg1);
        else if (t == "worldmap") arr = dumpAll<WorldMapElementType>(*c->source, it->second, limit_or_neg1);
        else if (t == "sprite")   arr = dumpAll<SpriteType>(*c->source, it->second, limit_or_neg1);
        else if (t == "model")    arr = dumpAll<ModelType>(*c->source, it->second, limit_or_neg1);
        else if (t == "if")
        {
            // Interfaces are archive-keyed, not file-keyed; sweep each archive
            // in index 3, build an InterfaceDef per archive.
            arr = json::array();
            std::vector<int> aids = c->source->archiveIds(it->second.indexId);
            for (int aid : aids)
            {
                if (limit_or_neg1 >= 0 && static_cast<int>(arr.size()) >= limit_or_neg1) break;
                auto &archive = c->source->archive(it->second.indexId, aid);
                if (archive.id == -1) continue;
                InterfaceDef def;
                def.id = aid;
                for (auto &[fid, fh] : archive.files)
                {
                    auto buffer = archive.readFile(fid);
                    if (buffer.buffer == nullptr || buffer.remaining() == 0) continue;
                    InterfaceComponentDef comp;
                    comp.id = fid;
                    comp.decode(buffer);
                    def.components.emplace(fid, std::move(comp));
                }
                if (!def.components.empty()) arr.push_back(nxtdump::toJson(def));
            }
        }
        else if (t == "dbrow")
        {
            // dbrow uses DbRowProvider for its tableId/col0Key index; surface raw rows.
            DbRowProvider &rows = loadedDbRows(*c);
            arr = json::array();
            auto &archive = c->source->archive(it->second.indexId, it->second.archiveId);
            if (archive.id != -1)
            {
                for (auto &[fid, fh] : archive.files)
                {
                    if (limit_or_neg1 >= 0 && static_cast<int>(arr.size()) >= limit_or_neg1) break;
                    DbRowType *row = rows.get(fid);
                    if (row && row->id != -1) arr.push_back(nxtdump::toJson(*row));
                }
            }
        }

        std::string s = arr.dump();
        char *buf = dupString(s);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = s.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("dump_all failed: ") + e.what());
        return NXT_ERR_DECODE;
    }
}

nxt_result nxt_list_type_ids(nxt_cache *handle, const char *type_name,
                             int **out_ids, size_t *out_count)
{
    if (!handle || !type_name || !out_ids || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    *out_ids = nullptr;
    *out_count = 0;
    auto *c = reinterpret_cast<Cache *>(handle);
    std::string t(type_name);
    const auto &defs = nxt::typeDefaults();
    auto it = defs.find(t);
    if (it == defs.end())
    {
        setError("unknown type: " + t);
        return NXT_ERR_INVALID;
    }
    try
    {
        std::vector<int> ids = enumerateTypeIds(*c->source, t, it->second);
        size_t n = ids.size();
        // malloc(0) may return NULL; allocate at least one slot so the caller
        // always receives a freeable, non-NULL pointer.
        auto *buf = static_cast<int *>(std::malloc((n != 0 ? n : 1) * sizeof(int)));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        if (n != 0) std::memcpy(buf, ids.data(), n * sizeof(int));
        *out_ids = buf;
        *out_count = n;
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("list_type_ids failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_varp_exists(nxt_cache *handle, int id, int32_t *out_exists)
{
    if (!handle || !out_exists)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        std::string error;
        const VarpLookup lookup = lookupVarp(*c->source, id, nullptr, error);
        if (lookup == VarpLookup::Found || lookup == VarpLookup::NotFound)
        {
            *out_exists = lookup == VarpLookup::Found ? 1 : 0;
            return NXT_OK;
        }
        setError(error);
        return varpLookupResult(lookup);
    }
    catch (const std::exception &e)
    {
        setError(std::string("varp_exists failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_get_varp_info(nxt_cache *handle, int id, nxt_varp_info *io_info)
{
    if (!handle || !io_info)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    if (io_info->struct_size < sizeof(nxt_varp_info))
    {
        setError("nxt_varp_info.struct_size " + std::to_string(io_info->struct_size) +
                 " is smaller than " + std::to_string(sizeof(nxt_varp_info)));
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        std::string error;
        VarPlayerType type{};
        const VarpLookup lookup = lookupVarp(*c->source, id, &type, error);
        if (lookup != VarpLookup::Found)
        {
            setError(error);
            return varpLookupResult(lookup);
        }
        *io_info = toVarpInfo(type);
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_varp_info failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_get_varp_json(nxt_cache *handle, int id, char **out_json, size_t *out_len)
{
    if (!handle || !out_json || !out_len)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        std::string error;
        VarPlayerType type{};
        const VarpLookup lookup = lookupVarp(*c->source, id, &type, error);
        if (lookup != VarpLookup::Found)
        {
            setError(error);
            return varpLookupResult(lookup);
        }
        const std::string text = nxtdump::toJson(type).dump();
        char *buf = dupString(text);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = text.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_varp_json failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_get_stat_info(nxt_cache *handle, int stat_id, nxt_stat_info *io_info)
{
    if (!handle || !io_info)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    if (io_info->struct_size < sizeof(nxt_stat_info))
    {
        setError("nxt_stat_info.struct_size " + std::to_string(io_info->struct_size) +
                 " is smaller than " + std::to_string(sizeof(nxt_stat_info)));
        return NXT_ERR_INVALID;
    }
    try
    {
        StatDefaults defs;
        const StatType *stat = nullptr;
        nxt_result rc = findStat(handle, stat_id, defs, stat);
        if (rc == NXT_OK)
        {
            *io_info = toStatInfo(defs, *stat);
        }
        return rc;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_stat_info failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_get_stat_xp_table(nxt_cache *handle, int stat_id, uint32_t **out_xp, size_t *out_count)
{
    if (!handle || !out_xp || !out_count)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    try
    {
        StatDefaults defs;
        const StatType *stat = nullptr;
        nxt_result rc = findStat(handle, stat_id, defs, stat);
        if (rc != NXT_OK)
        {
            return rc;
        }
        const auto &table = defs.xpTableFor(*stat);
        size_t bytes = (table.empty() ? 1 : table.size()) * sizeof(uint32_t);
        auto *buf = static_cast<uint32_t *>(std::malloc(bytes));
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        if (!table.empty())
        {
            std::memcpy(buf, table.data(), table.size() * sizeof(uint32_t));
        }
        *out_xp = buf;
        *out_count = table.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_stat_xp_table failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_stat_level_for_xp(nxt_cache *handle, int stat_id, uint32_t xp, int32_t *out_level)
{
    if (!handle || !out_level)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    try
    {
        StatDefaults defs;
        const StatType *stat = nullptr;
        nxt_result rc = findStat(handle, stat_id, defs, stat);
        if (rc == NXT_OK)
        {
            *out_level = defs.levelForXp(*stat, xp);
        }
        return rc;
    }
    catch (const std::exception &e)
    {
        setError(std::string("stat_level_for_xp failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_get_stats_json(nxt_cache *handle, char **out_json, size_t *out_len)
{
    if (!handle || !out_json || !out_len)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    try
    {
        StatDefaults defs;
        nxt_result rc = loadStatDefaults(*reinterpret_cast<Cache *>(handle), defs);
        if (rc != NXT_OK)
        {
            return rc;
        }
        const std::string text = nxtdump::toJson(defs).dump();
        char *buf = dupString(text);
        if (!buf)
        {
            setError("malloc failed");
            return NXT_ERR_INTERNAL;
        }
        *out_json = buf;
        *out_len = text.size();
        return NXT_OK;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_stats_json failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

}  // extern "C"

// The opaque C handle behind nxt_cs2_table: a parsed opcode table, immutable
// after nxt_cs2_table_open.
struct nxt_cs2_table
{
    cs2::OpcodeTable table;
};

namespace {

// Shared tail of the two clientscript entry points: decode, JSON.
nxt_result clientScriptToJson(const uint8_t *data, size_t size, int id, const nxt_cs2_table *table,
                              char **outJson, size_t *outLen)
{
    const cs2::OpcodeTable *tablePtr = table ? &table->table : nullptr;
    cs2::ClientScript script = cs2::decodeClientScript(id, data, size, tablePtr);
    const std::string text = nxtdump::toJson(script, tablePtr)
                                 .dump(-1, ' ', false, json::error_handler_t::replace);
    char *buf = dupString(text);
    if (!buf)
    {
        setError("malloc failed");
        return NXT_ERR_INTERNAL;
    }
    *outJson = buf;
    *outLen = text.size();
    return NXT_OK;
}

}  // namespace

extern "C" {

nxt_cs2_table *nxt_cs2_table_open(const char *opcodes_json)
{
    if (!opcodes_json)
    {
        setError("invalid argument: null opcodes_json");
        return nullptr;
    }
    try
    {
        std::string error;
        std::optional<cs2::OpcodeTable> parsed = cs2::parseOpcodeTable(opcodes_json, &error);
        if (!parsed)
        {
            setError("bad opcodes_json: " + error);
            return nullptr;
        }
        return new nxt_cs2_table{std::move(*parsed)};
    }
    catch (const std::exception &e)
    {
        setError(std::string("cs2_table_open failed: ") + e.what());
        return nullptr;
    }
}

void nxt_cs2_table_free(nxt_cs2_table *table)
{
    delete table;
}

nxt_result nxt_get_clientscript_json(nxt_cache *handle, int id, const nxt_cs2_table *table,
                                     char **out_json, size_t *out_len)
{
    if (!handle || !out_json || !out_len)
    {
        setError("invalid argument: null handle or out parameter");
        return NXT_ERR_INVALID;
    }
    auto *c = reinterpret_cast<Cache *>(handle);
    try
    {
        Archive &archive = c->source->archive(cs2::kClientScriptIndex, id);
        if (archive.id == -1)
        {
            setError("clientscript " + std::to_string(id) + " not found");
            return NXT_ERR_NOT_FOUND;
        }
        RSBuffer buffer = archive.readFile(0);
        if (buffer.buffer == nullptr || buffer.remaining() == 0)
        {
            setError("clientscript " + std::to_string(id) + " has no file 0");
            return NXT_ERR_NOT_FOUND;
        }
        const auto *data = reinterpret_cast<const uint8_t *>(buffer.buffer + buffer.readPosition);
        return clientScriptToJson(data, buffer.remaining(), id, table, out_json, out_len);
    }
    catch (const std::bad_alloc &)
    {
        setError("out of memory");
        return NXT_ERR_INTERNAL;
    }
    catch (const std::exception &e)
    {
        setError(std::string("get_clientscript_json failed: ") + e.what());
        return NXT_ERR_IO;
    }
}

nxt_result nxt_decode_clientscript_json(const uint8_t *data, size_t size, int id,
                                        const nxt_cs2_table *table,
                                        char **out_json, size_t *out_len)
{
    if ((!data && size != 0) || !out_json || !out_len)
    {
        setError("invalid argument: null data or out parameter");
        return NXT_ERR_INVALID;
    }
    try
    {
        return clientScriptToJson(data, size, id, table, out_json, out_len);
    }
    catch (const std::exception &e)
    {
        setError(std::string("decode_clientscript_json failed: ") + e.what());
        return NXT_ERR_INTERNAL;
    }
}

}  // extern "C"
