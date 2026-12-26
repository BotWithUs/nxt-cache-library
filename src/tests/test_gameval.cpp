// Gameval tests: the index-67 decoder, the C ABI group getter and the
// gameval.sqlite builder, run against a real local cache.
//
//   nxtcache-gameval-test [cache-dir]
//   nxtcache-gameval-test --offline
//
// cache-dir defaults to $NXTCACHE_TEST_CACHE, then C:\ProgramData\Jagex\RuneScape.
// The cache is only read; the database is baked into the temp directory and
// deleted afterwards. Exit codes: 0 all checks passed, 1 a check failed,
// 77 js5-67.jcache absent (SKIP; ctest reports it as skipped, never as passed).
// A js5-67.jcache that is present but unreadable, truncated or wrong is a FAIL.
//
// --offline needs no cache: it runs the bit-table split on synthetic tables, and
// reads tiny caches written to the temp directory, in the game's own archive layout
// and in the network layout that nxtcache-mirror stores.

#include "c_api/nxtcache_c.h"
#include "config_types/GameVal.h"
#include "config_types/GameValDb.h"
#include "config_types/Types.h"
#include "core/RSCache.h"
#include "network/Js5Archive.h"
#include "network/Js5Cache.h"  // completes RSCache's Js5Socket member

#include <bzlib.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{

constexpr int kExitSkip = 77;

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

int finish()
{
    std::printf("\n%s: %d failure(s), %d skipped check(s)\n",
                failures == 0 ? "PASS" : "FAIL", failures, skippedChecks);
    return failures == 0 ? 0 : 1;
}

// ---- offline: the bit-table split ------------------------------------------

std::map<int, std::string> asMap(const std::vector<nxt::GameValEntry> &entries)
{
    std::map<int, std::string> out;
    for (const auto &e : entries)
    {
        out[e.id] = e.name;
    }
    return out;
}

void testSplitOffline()
{
    std::printf("Bit-table split (synthetic)\n");
    // Vars 0..2 (id 1 unnamed), so N = 3. Raw 5 and 7 are varbits 2 and 4:
    // varbits 0, 1 and 3 belong to other domains and are unnamed holes. The
    // first '_' id (5) is NOT the base.
    const nxt::GameValSplit s = nxt::splitGameValBitTable(
        {{0, "VAR_A"}, {2, "VAR_C"}, {5, "_BIT_TWO"}, {7, "_BIT_FOUR"}});
    check(s.isSplit, "a table with every '_' id above every var id splits");
    check(s.bitBase == 3, "bit base is last var id + 1 (3), not the first '_' id (got " +
                              std::to_string(s.bitBase) + ")");
    check(asMap(s.vars) == std::map<int, std::string>{{0, "VAR_A"}, {2, "VAR_C"}},
          "vars keep their ids");
    check(asMap(s.bits) == std::map<int, std::string>{{2, "BIT_TWO"}, {4, "BIT_FOUR"}},
          "bits are re-based to varbit ids with the '_' stripped");

    // Several plain groups (category, graphic, material, model, sound) carry
    // '_' dev names among ordinary ones: those must stay whole.
    const nxt::GameValSplit mixed =
        nxt::splitGameValBitTable({{0, "A"}, {1, "_TEST_DEV"}, {2, "B"}});
    check(!mixed.isSplit && mixed.vars.size() == 3 && mixed.bits.empty(),
          "a table with '_' names interleaved among plain ones is not split");

    check(nxt::gameValEtype("obj") == "item" && nxt::gameValEtype("var_player") == "varp" &&
              nxt::gameValEtype("loc") == "loc",
          "etype renames: obj -> item, var_player -> varp, others identity");
    check(nxt::gameValGroupName(29) == "mapelement", "archive 29 is mapelement");
}

// ---- offline: synthetic caches ----------------------------------------------

using Bytes = std::vector<uint8_t>;

void put16(Bytes &out, int v)
{
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}

void put32(Bytes &out, int v)
{
    put16(out, v >> 16);
    put16(out, v);
}

void append(Bytes &out, const Bytes &tail)
{
    out.insert(out.end(), tail.begin(), tail.end());
}

// What the server sends: file data chunk by chunk, each chunk's sizes as deltas, then
// the chunk count. Every file is spread evenly over the chunks, the last taking the rest.
Bytes networkLayout(const std::vector<Bytes> &files, int chunks)
{
    Bytes data;
    Bytes footer;
    for (int c = 0; c < chunks; c++)
    {
        int previous = 0;
        for (const Bytes &file : files)
        {
            const size_t part = file.size() / chunks;
            const size_t begin = part * c;
            const size_t end = c == chunks - 1 ? file.size() : begin + part;
            data.insert(data.end(), file.begin() + begin, file.begin() + end);
            const int size = static_cast<int>(end - begin);
            put32(footer, size - previous);
            previous = size;
        }
    }
    append(data, footer);
    data.push_back(static_cast<uint8_t>(chunks));
    return data;
}

// What the game stores: byte 1, an offset per file plus the end offset, then the files.
Bytes localLayout(const std::vector<Bytes> &files)
{
    Bytes out{1};
    int offset = 1 + 4 * (static_cast<int>(files.size()) + 1);
    for (const Bytes &file : files)
    {
        put32(out, offset);
        offset += static_cast<int>(file.size());
    }
    put32(out, offset);
    for (const Bytes &file : files)
    {
        append(out, file);
    }
    return out;
}

Bytes js5Container(const Bytes &payload)
{
    Bytes out{0};  // type 0: stored uncompressed
    put32(out, static_cast<int>(payload.size()));
    append(out, payload);
    return out;
}

Bytes js5Compressed(uint8_t type, size_t unpackedSize, const Bytes &packed)
{
    Bytes out{type};
    put32(out, static_cast<int>(packed.size()));
    put32(out, static_cast<int>(unpackedSize));
    append(out, packed);
    return out;
}

Bytes js5Gzip(const Bytes &payload)
{
    z_stream stream{};
    constexpr int kGzipWindowBits = 15 + 16;
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, kGzipWindowBits, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
    {
        throw std::runtime_error("deflateInit2 failed");
    }
    Bytes packed(deflateBound(&stream, static_cast<uLong>(payload.size())));
    stream.next_in = const_cast<Bytef *>(payload.data());
    stream.avail_in = static_cast<uInt>(payload.size());
    stream.next_out = packed.data();
    stream.avail_out = static_cast<uInt>(packed.size());
    const int rc = deflate(&stream, Z_FINISH);
    packed.resize(stream.total_out);
    deflateEnd(&stream);
    if (rc != Z_STREAM_END)
    {
        throw std::runtime_error("gzip compress failed");
    }
    return js5Compressed(2, payload.size(), packed);
}

Bytes js5Bzip2(const Bytes &payload)
{
    Bytes source = payload;
    Bytes packed(payload.size() + payload.size() / 100 + 600);  // libbz2's documented bound
    unsigned int packedSize = static_cast<unsigned int>(packed.size());
    if (BZ2_bzBuffToBuffCompress(reinterpret_cast<char *>(packed.data()), &packedSize,
                                 reinterpret_cast<char *>(source.data()),
                                 static_cast<unsigned int>(source.size()), 8, 0, 0) != BZ_OK)
    {
        throw std::runtime_error("bzip2 compress failed");
    }
    packed.resize(packedSize);
    packed.erase(packed.begin(), packed.begin() + 4);  // JS5 drops the "BZh8" header
    return js5Compressed(1, payload.size(), packed);
}

Bytes zlbContainer(const Bytes &payload)
{
    uLongf packedSize = compressBound(static_cast<uLong>(payload.size()));
    Bytes packed(packedSize);
    if (compress(packed.data(), &packedSize, payload.data(),
                 static_cast<uLong>(payload.size())) != Z_OK)
    {
        throw std::runtime_error("zlib compress failed");
    }
    packed.resize(packedSize);
    Bytes out{'Z', 'L', 'B', 1};
    put32(out, static_cast<int>(payload.size()));
    append(out, packed);
    return out;
}

struct SynthArchive
{
    int id;
    std::vector<int> fileIds;
    Bytes container;  // empty: listed in the reference table, but no data stored
};

// A format 6 reference table with no optional fields. Archives must be in id order.
Bytes referenceTable(const std::vector<SynthArchive> &archives)
{
    Bytes out{6};
    put32(out, 1);     // index version
    out.push_back(0);  // no names, whirlpools, sizes or hashes
    put16(out, static_cast<int>(archives.size()));
    int previous = 0;
    for (const SynthArchive &a : archives)
    {
        put16(out, a.id - previous);
        previous = a.id;
    }
    for (size_t i = 0; i < archives.size() * 2; i++)
    {
        put32(out, 0);  // every crc, then every version
    }
    for (const SynthArchive &a : archives)
    {
        put16(out, static_cast<int>(a.fileIds.size()));
    }
    for (const SynthArchive &a : archives)
    {
        previous = 0;
        for (int fileId : a.fileIds)
        {
            put16(out, fileId - previous);
            previous = fileId;
        }
    }
    return out;
}

void insertBlob(sqlite3 *db, const std::string &table, int key, const Bytes &blob)
{
    sqlite3_stmt *stmt = nullptr;
    const std::string sql = "INSERT INTO " + table + " (key, data) VALUES (?, ?)";
    bool isOk = sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK;
    if (isOk)
    {
        sqlite3_bind_int(stmt, 1, key);
        sqlite3_bind_blob(stmt, 2, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
        isOk = sqlite3_step(stmt) == SQLITE_DONE;
    }
    sqlite3_finalize(stmt);
    if (!isOk)
    {
        throw std::runtime_error(std::string("synthetic cache: ") + sqlite3_errmsg(db));
    }
}

// A cache directory in the temp directory, deleted with the object. Declare it before
// the RSCache that reads it, so that the files are closed first.
struct SynthCache
{
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                ("nxtcache-synth-" + std::to_string(std::random_device{}()));

    SynthCache() { std::filesystem::create_directories(dir); }
    SynthCache(const SynthCache &) = delete;
    SynthCache &operator=(const SynthCache &) = delete;
    ~SynthCache()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    void writeIndex(int indexId, const std::vector<SynthArchive> &archives) const
    {
        sqlite3 *raw = nullptr;
        const std::string file = (dir / ("js5-" + std::to_string(indexId) + ".jcache")).string();
        const int rc = sqlite3_open(file.c_str(), &raw);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, &sqlite3_close);
        if (rc != SQLITE_OK ||
            sqlite3_exec(raw,
                         "CREATE TABLE cache (key INTEGER PRIMARY KEY, data BLOB);"
                         "CREATE TABLE cache_index (key INTEGER PRIMARY KEY, data BLOB);",
                         nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            throw std::runtime_error("synthetic cache: cannot create " + file);
        }
        insertBlob(raw, "cache_index", indexId, js5Container(referenceTable(archives)));
        for (const SynthArchive &a : archives)
        {
            if (!a.container.empty())
            {
                insertBlob(raw, "cache", a.id, a.container);
            }
        }
    }
};

std::vector<Bytes> readFiles(Archive &archive)
{
    std::vector<Bytes> out;
    for (int fileId : archive.fileIds)
    {
        const RSBuffer file = archive.readFile(fileId);
        if (file.buffer == nullptr)
        {
            out.emplace_back();
            continue;
        }
        // Offsets read from garbage can give a size far beyond the archive.
        const char *end = archive.data.buffer + archive.data.capacity;
        const size_t size = std::min(file.remaining(), static_cast<size_t>(end - file.buffer));
        out.emplace_back(file.buffer, file.buffer + size);
    }
    return out;
}

const std::vector<int> kFileIds = {0, 3, 7, 8};

// Four files, one of them empty, the first starting with `firstByte`.
std::vector<Bytes> sampleFiles(uint8_t firstByte)
{
    Bytes first{firstByte};
    for (int i = 0; i < 40; i++)
    {
        first.push_back(static_cast<uint8_t>(i));
    }
    return {first, {4}, {}, {5, 6, 7, 8, 9}};
}

void testArchiveLayouts()
{
    std::printf("Archive layouts (synthetic caches)\n");
    for (uint8_t firstByte : {uint8_t{1}, uint8_t{9}})
    {
        const std::vector<Bytes> files = sampleFiles(firstByte);
        const SynthCache synth;
        synth.writeIndex(2, {
            {0, kFileIds, js5Container(networkLayout(files, 1))},
            {1, kFileIds, js5Container(networkLayout(files, 3))},
            {2, kFileIds, zlbContainer(localLayout(files))},
            {3, kFileIds, js5Gzip(networkLayout(files, 3))},
            {4, kFileIds, js5Bzip2(networkLayout(files, 3))},
            {5, {0}, js5Container(files[0])},
            {6, {0}, zlbContainer(files[0])},
        });
        RSCache cache(synth.dir.string());
        const std::string suffix = ", first data byte " + std::to_string(firstByte);
        const auto expect = [&](int archiveId, const std::vector<Bytes> &want,
                                const std::string &what)
        {
            Archive &archive = cache.archive(2, archiveId);
            check(archive.loaded && readFiles(archive) == want, what + suffix);
        };
        expect(0, files, "JS5 container, network layout, 1 chunk");
        expect(1, files, "JS5 container, network layout, 3 chunks");
        expect(2, files, "ZLB container, local layout");
        expect(3, files, "JS5 gzip container, network layout");
        expect(4, files, "JS5 bzip2 container, network layout");
        expect(5, {files[0]}, "JS5 container, single file");
        expect(6, {files[0]}, "ZLB container, single file");
    }
}

// `data` (8 bytes starting with byte 1) with a hand-written footer for two files.
Bytes withFooter(const std::vector<int> &deltas, int chunks)
{
    Bytes out{1, 0, 0, 0, 2, 0, 0, 0};
    for (int delta : deltas)
    {
        put32(out, delta);
    }
    out.push_back(static_cast<uint8_t>(chunks));
    return out;
}

void testBadFooters()
{
    std::printf("Bad network footers (synthetic caches)\n");
    const std::vector<std::pair<std::string, Bytes>> cases = {
        {"negative first size", withFooter({-4, 16}, 1)},
        {"negative second size", withFooter({12, -16}, 1)},
        {"negative size balanced by another chunk", withFooter({-4, 8, 4, -4}, 2)},
        {"sizes beyond the data", withFooter({4, 1}, 1)},
        {"sizes short of the data", withFooter({3, 0}, 1)},
        {"huge sizes that wrap around 32 bits", withFooter({0x7FFFFFFF, 0x7FFFFFFF}, 1)},
        {"more chunks than the footer holds", withFooter({4, 0}, 200)},
        {"zero chunks", withFooter({4, 0}, 0)},
        {"chunk count only", Bytes{1}},
        {"chunk count zero and nothing else", Bytes{0}},
        {"empty payload", Bytes{}},
    };
    const SynthCache synth;
    std::vector<SynthArchive> archives;
    for (size_t i = 0; i < cases.size(); i++)
    {
        archives.push_back({static_cast<int>(i), {0, 1}, js5Container(cases[i].second)});
    }
    synth.writeIndex(2, archives);
    RSCache cache(synth.dir.string());
    for (size_t i = 0; i < cases.size(); i++)
    {
        Archive &archive = cache.archive(2, static_cast<int>(i));
        const std::vector<Bytes> none(2);
        check(!archive.loaded && archive.data.capacity == 0 && readFiles(archive) == none,
              "refused through the cache, no file data: " + cases[i].first);

        Archive direct(0);
        direct.makeFile(0);
        direct.makeFile(1);
        direct.file(1).fileOffset = 2;
        char before[] = "abc";
        direct.data.writeFully(before, 3);
        bool isRefused = false;
        try
        {
            js5::unpackNetworkArchive(cases[i].second, {0, 1}, direct);
        }
        catch (const std::runtime_error &)
        {
            isRefused = true;
        }
        check(isRefused && readFiles(direct) == std::vector<Bytes>{{'a', 'b'}, {'c'}},
              "unpackNetworkArchive throws, archive unchanged: " + cases[i].first);
    }
}

// Opcode 1 (domain, var id), then the terminator. The leading 1 is the byte that made
// the network layout pass for the local one.
Bytes varbitConfig(int domain)
{
    return {1, static_cast<uint8_t>(domain), 0, 0, 0};
}

// A dense (format 1) name table.
Bytes nameTable(const std::vector<std::string> &names)
{
    Bytes out;
    put32(out, 1);
    put32(out, static_cast<int>(names.size()));
    Bytes blob;
    for (const std::string &name : names)
    {
        put32(out, static_cast<int>(blob.size()));
        blob.insert(blob.end(), name.begin(), name.end());
        blob.push_back(0);
    }
    append(out, blob);
    return out;
}

// Index 2 archive 69 holding one config per entry of `domains`, but listed with
// `listedCount` files.
SynthArchive varbitArchive(const std::vector<int> &domains, int listedCount)
{
    std::vector<Bytes> configs;
    for (int domain : domains)
    {
        configs.push_back(varbitConfig(domain));
    }
    SynthArchive out{69, {}, js5Container(networkLayout(configs, 1))};
    for (int id = 0; id < listedCount; id++)
    {
        out.fileIds.push_back(id);
    }
    return out;
}

struct SynthNameBuild
{
    std::string verdict;           // the bit check's verdict, or the error
    bool isOldOutputKept = false;  // the database that was there before is untouched
};

// Builds the names of a mirror-shaped cache with one clan var and three clan varbits, over
// an existing output file. An empty `configArchives` means a cache without index 2.
SynthNameBuild buildSynthNames(const std::vector<SynthArchive> &configArchives)
{
    const SynthCache synth;
    if (!configArchives.empty())
    {
        synth.writeIndex(2, configArchives);
    }
    synth.writeIndex(67, {{55, {0}, js5Container(nameTable({"VAR_A", "_BIT_0", "_BIT_1",
                                                            "_BIT_2"}))}});
    const std::filesystem::path outFile = synth.dir / "names.sqlite";
    const std::string oldContent = "the previous database";
    std::ofstream(outFile, std::ios::binary) << oldContent;

    SynthNameBuild out;
    RSCache cache(synth.dir.string());
    try
    {
        const nxt::GameValDbResult r = nxt::buildGameValDb(cache, outFile, {});
        out.verdict = std::to_string(r.rows) + " rows, " + r.bitTableCheck;
    }
    catch (const std::exception &e)
    {
        out.verdict = std::string("error: ") + e.what();
    }
    std::ifstream in(outFile, std::ios::binary);
    const std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    out.isOldOutputKept =
        content == oldContent && !std::filesystem::exists(synth.dir / "names.sqlite.partial");
    return out;
}

void testMirrorNameBuild()
{
    std::printf("Name build on a mirror-shaped cache (synthetic)\n");
    constexpr int kClan = 6;
    const auto expectBuilt = [](const std::vector<SynthArchive> &configs,
                                const std::string &verdict, const std::string &what)
    {
        const SynthNameBuild r = buildSynthNames(configs);
        check(r.verdict.starts_with(verdict) && !r.isOldOutputKept,
              what + " (got: " + r.verdict + ")");
    };
    const auto expectRefused = [](const std::vector<SynthArchive> &configs,
                                  const std::string &error, const std::string &what)
    {
        const SynthNameBuild r = buildSynthNames(configs);
        check(r.verdict.starts_with("error: " + error) && r.isOldOutputKept,
              what + ": refused, old output kept (got: " + r.verdict + ")");
    };

    expectBuilt({varbitArchive({kClan, kClan, kClan}, 3)},
                "4 rows, verified: 3 bits are varbits of their table's domain",
                "names build with the bit check verified");
    expectBuilt({{1, {0}, js5Container(Bytes{7})}}, "4 rows, skipped: no varbit configs",
                "index 2 without the varbit archive builds, check skipped");
    expectBuilt({}, "4 rows, skipped: no varbit configs", "no index 2 builds, check skipped");

    expectRefused({varbitArchive({kClan, 0, kClan}, 3)},
                  "varbit_clan: 1 of 3 bits are varbits of another domain",
                  "a varbit of another domain");
    const std::string unreadable =
        "varbit configs (index 2 archive 69) are listed but missing or unreadable";
    expectRefused({varbitArchive({kClan, kClan, kClan, kClan}, 3)}, unreadable,
                  "varbit archive with one more file than listed");
    expectRefused({{69, {0, 1, 2}, {}}}, unreadable, "varbit archive listed but not stored");
    expectRefused({{69, {0, 1, 2}, js5Container(networkLayout(std::vector<Bytes>(3), 1))}},
                  "varbit configs (index 2 archive 69) are listed but all empty",
                  "varbit archive with only empty files");
}

// ---- C ABI on the local cache ----------------------------------------------

void testCApi(const std::string &path)
{
    std::printf("C ABI on the local cache\n");
    nxt_cache *cache = nxt_cache_open_local(path.c_str());
    if (cache == nullptr)
    {
        check(false, std::string("nxt_cache_open_local: ") + nxt_last_error());
        return;
    }
    char *json = nullptr;
    size_t len = 0;
    nxt_result rc = nxt_get_gameval_group_json(cache, "interface", &json, &len);
    check(rc == NXT_OK, "nxt_get_gameval_group_json(interface) on a local cache (no beta)");
    if (rc == NXT_OK)
    {
        const auto doc = nlohmann::json::parse(json, nullptr, false);
        const bool isBank = !doc.is_discarded() && doc.contains("entries") &&
                            doc["entries"].value("517", "") == "BANK";
        check(isBank, "C ABI interface 517 == BANK");
    }
    nxt_free(json);
    json = nullptr;
    rc = nxt_get_gameval_group_json(cache, "mapelement", &json, &len);
    check(rc == NXT_OK, "nxt_get_gameval_group_json(mapelement) resolves (archive 29)");
    nxt_free(json);
    nxt_cache_close(cache);
}

// ---- the baked database ----------------------------------------------------

struct Db
{
    sqlite3 *handle = nullptr;
    ~Db() { sqlite3_close(handle); }
};

// First column of the first row as text, or nullopt for no row / an error.
std::optional<std::string> scalar(sqlite3 *db, const std::string &sql,
                                  const std::vector<std::string> &args = {})
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        std::printf("    sqlite: %s\n", sqlite3_errmsg(db));
        return std::nullopt;
    }
    for (size_t i = 0; i < args.size(); i++)
    {
        sqlite3_bind_text(stmt, static_cast<int>(i) + 1, args[i].c_str(), -1, SQLITE_TRANSIENT);
    }
    std::optional<std::string> out;
    if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_text(stmt, 0) != nullptr)
    {
        out = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    }
    sqlite3_finalize(stmt);
    return out;
}

std::vector<std::string> column(sqlite3 *db, const std::string &sql, int col)
{
    std::vector<std::string> out;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        return out;
    }
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const unsigned char *t = sqlite3_column_text(stmt, col);
        out.emplace_back(t != nullptr ? reinterpret_cast<const char *>(t) : "");
    }
    sqlite3_finalize(stmt);
    return out;
}

// The host's own name -> id statement (SqliteGamevalIndex.SQL_ID).
std::optional<long long> idOf(sqlite3 *db, const std::string &etype, const std::string &name)
{
    auto v = scalar(db, "SELECT eid FROM gameval WHERE etype = ? AND name = ? LIMIT 1",
                    {etype, name});
    return v ? std::optional<long long>(std::stoll(*v)) : std::nullopt;
}

void expectId(sqlite3 *db, const std::string &etype, const std::string &name, long long want)
{
    const auto got = idOf(db, etype, name);
    check(got && *got == want, etype + " " + name + " == " + std::to_string(want) + " (got " +
                                   (got ? std::to_string(*got) : std::string("none")) + ")");
}

void testSchema(sqlite3 *db)
{
    std::printf("Schema v1 (SqliteGamevalIndex contract)\n");
    check(scalar(db, "SELECT value FROM meta WHERE key = 'schema_version'") == "1",
          "meta.schema_version == 1");
    check(column(db, "PRAGMA table_info(gameval)", 1) ==
              std::vector<std::string>{"etype", "eid", "name"},
          "gameval(etype, eid, name)");
    check(column(db, "PRAGMA index_info(idx_gameval_lookup)", 2) ==
              std::vector<std::string>{"etype", "name"},
          "idx_gameval_lookup on (etype, name)");
    check(scalar(db, "SELECT value FROM meta WHERE key = 'rows'") ==
              scalar(db, "SELECT count(*) FROM gameval"),
          "meta.rows == count(*)");
    check(scalar(db, "SELECT value FROM meta WHERE key = 'groups'") ==
              scalar(db, "SELECT count(DISTINCT etype) FROM gameval"),
          "meta.groups == distinct etypes");
    check(scalar(db, "SELECT count(*) FROM gameval WHERE name <> upper(name)") == "0",
          "every name is UPPERCASE");
}

void testEtypes(sqlite3 *db)
{
    std::printf("Etypes\n");
    const std::vector<std::string> got =
        column(db, "SELECT DISTINCT etype FROM gameval ORDER BY etype", 0);
    const std::set<std::string> have(got.begin(), got.end());
    std::set<std::string> want;
    for (const auto &[aid, group] : nxt::gameValGroups())
    {
        want.insert(nxt::gameValEtype(group));
    }
    for (const auto &t : nxt::gameValBitTables())
    {
        want.insert(t.bitEtype);
    }
    check(have == want, "all " + std::to_string(want.size()) + " etypes present, no others (got " +
                            std::to_string(have.size()) + ")");
    check(!have.contains("obj") && !have.contains("var_player"),
          "no 'obj' / 'var_player' etype (renamed item / varp)");
}

void testKnownIds(sqlite3 *db)
{
    std::printf("Known ids (live 951-1; also in the beta-built DB)\n");
    expectId(db, "interface", "BANK", 517);
    const auto bankComps = column(db, "SELECT eid FROM gameval WHERE etype = 'component' AND "
                                      "name >= 'BANK__' AND name < 'BANK_`'", 0);
    bool isAllBank = !bankComps.empty();
    for (const auto &eid : bankComps)
    {
        isAllBank = isAllBank && (std::stoll(eid) >> 16) == 517;
    }
    check(isAllBank, std::to_string(bankComps.size()) + " BANK__ components, every eid >> 16 == 517");
    expectId(db, "component", "BANK__ALL", 517LL << 16);

    expectId(db, "interface", "ESCAPE_MENU", 1433);
    // Interface-relative component 69 of whatever ESCAPE_MENU resolves to (1433
    // when it does not, so the check still runs and fails on its own).
    const long long esc = idOf(db, "interface", "ESCAPE_MENU").value_or(1433);
    expectId(db, "component", "ESCAPE_MENU__LOGOUT_LOBBY", (esc << 16) | 69);
    expectId(db, "item", "COINS", 995);
    expectId(db, "item", "ABYSSAL_WHIP", 4151);
    expectId(db, "varp", "COOKQUEST", 2492);
    expectId(db, "varp", "OPTION_RUN", 463);
    expectId(db, "mapelement", "DRAYNORMANOR", 100);
    check(scalar(db, "SELECT name FROM gameval WHERE etype = 'loc' AND eid = 0").has_value(),
          "id -> name lookup works (loc 0 is named)");
}

// Ground truth for the bit-table base: every row of a bit etype must be a
// varbit config (index 2 archive 69) of that table's domain.
void testBitTables(sqlite3 *db, RSCache &cache)
{
    std::printf("Bit tables vs varbit configs\n");
    Archive &archive = cache.archive(2, 69);
    if (archive.id == -1)
    {
        skipCheck("bit tables: no varbit configs (js5-2.jcache) beside js5-67.jcache");
        return;
    }
    std::map<int, int> domains;
    for (int fid : archive.fileIds)
    {
        RSBuffer buffer = archive.readFile(fid);
        if (buffer.buffer != nullptr && buffer.remaining() != 0)
        {
            VarbitType v;
            v.decode(buffer);
            domains[fid] = v.domainType;
        }
    }
    for (const auto &t : nxt::gameValBitTables())
    {
        const auto eids =
            column(db, std::string("SELECT eid FROM gameval WHERE etype = '") + t.bitEtype + "'", 0);
        size_t matches = 0;
        for (const auto &eid : eids)
        {
            auto it = domains.find(std::stoi(eid));
            matches += (it != domains.end() && it->second == t.varbitDomain) ? 1 : 0;
        }
        check(!eids.empty() && matches == eids.size(),
              std::string(t.bitEtype) + ": " + std::to_string(matches) + "/" +
                  std::to_string(eids.size()) + " are varbits of domain " +
                  std::to_string(t.varbitDomain));
    }
}

void testDatabase(const std::string &path)
{
    std::printf("gameval.sqlite builder\n");
    const std::string unique = std::to_string(std::random_device{}());
    const std::filesystem::path out =
        std::filesystem::temp_directory_path() / ("nxtcache-gameval-test-" + unique + ".sqlite");
    RSCache cache(path);
    try
    {
        const nxt::GameValDbResult r = nxt::buildGameValDb(cache, out, {{"source", "test"}});
        check(true, "buildGameValDb: " + std::to_string(r.rows) + " rows, bit tables " +
                        r.bitTableCheck);
    }
    catch (const std::exception &e)
    {
        check(false, std::string("buildGameValDb threw: ") + e.what());
        return;
    }
    {
        Db db;
        const std::u8string u8 = out.u8string();
        if (sqlite3_open_v2(reinterpret_cast<const char *>(u8.c_str()), &db.handle,
                            SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
        {
            check(false, "open the baked database read-only");
        }
        else
        {
            testSchema(db.handle);
            testEtypes(db.handle);
            testKnownIds(db.handle);
            testBitTables(db.handle, cache);
        }
    }
    std::error_code ec;
    std::filesystem::remove(out, ec);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc > 1 && std::string(argv[1]) == "--offline")
    {
        // Unbuffered: a reader that crashes on bad input must not take the results with it.
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        testSplitOffline();
        testArchiveLayouts();
        testMirrorNameBuild();
        testBadFooters();
        return finish();
    }
    const std::string path = cachePathFrom(argc, argv);
    if (!std::filesystem::exists(std::filesystem::path(path) / "js5-67.jcache"))
    {
        std::printf("SKIP: no js5-67.jcache in %s. Pass a cache dir or set NXTCACHE_TEST_CACHE. "
                    "Nothing was tested.\n", path.c_str());
        return kExitSkip;
    }
    std::printf("cache: %s\n", path.c_str());
    testCApi(path);
    testDatabase(path);
    return finish();
}
