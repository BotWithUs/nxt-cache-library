// Damaged cache data must end in a clear error: js5::decompress, Index, RSCache and
// the C API, on synthetic containers and small cache files in a temp folder. No game
// cache, no network.
//
//   nxtcache-damaged-archives-test                run every case
//   nxtcache-damaged-archives-test --case <name>  run one case in this process
//
// Each case runs in a child process with a time limit, so that a crash or an endless
// loop is reported against the case that caused it and the other cases still run.
// Exit codes: 0 all cases passed, 1 a case failed.

#include "c_api/nxtcache_c.h"
#include "config_types/Types.h"
#include "core/ConfigProvider.h"
#include "core/Index.h"
#include "core/RSCache.h"
#include "gzip/compress.hpp"
#include "network/Js5Compression.h"
// RSCache's destructor needs the JS5 types it owns by unique_ptr complete.
#include "network/Js5Config.h"
#include "network/Js5Socket.h"

#include <bzlib.h>
#include <lzma.h>
#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
// After windows.h
#include <psapi.h>
#endif

namespace
{

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

constexpr auto kCaseTimeLimit = std::chrono::seconds(60);
constexpr int kExitTimedOut = 3;
constexpr uint8_t kRaw = 0;
constexpr uint8_t kBzip2 = 1;
constexpr uint8_t kGzip = 2;
constexpr uint8_t kLzma = 3;

int failures = 0;

void check(bool isOk, const std::string &what)
{
    std::printf("  %s  %s\n", isOk ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!isOk)
    {
        failures++;
    }
}

// Printed before a step that may crash, so that the log names it.
void announce(const std::string &what)
{
    std::printf("  ...   %s\n", what.c_str());
    std::fflush(stdout);
}

std::string hex(uint32_t value)
{
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08X", value);
    return text;
}

// --- containers -------------------------------------------------------------

void putU32(Bytes &out, uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        out.push_back(static_cast<uint8_t>(value >> shift));
    }
}

void append(Bytes &out, const Bytes &more)
{
    out.insert(out.end(), more.begin(), more.end());
}

// Part repetitive, part noise, so that every compressor has something to do.
Bytes sampleData(size_t size)
{
    Bytes out(size);
    uint32_t state = 12345;
    for (size_t i = 0; i < size; i++)
    {
        state = state * 1103515245u + 12345u;
        out[i] = (i / 64) % 2 == 0 ? static_cast<uint8_t>(i / 64) : static_cast<uint8_t>(state >> 16);
    }
    return out;
}

Bytes gzipPayload(const Bytes &data)
{
    const std::string packed = gzip::compress(reinterpret_cast<const char *>(data.data()), data.size());
    return Bytes(packed.begin(), packed.end());
}

// JS5 stores the stream without its 4-byte "BZh8" header.
Bytes bzip2Payload(const Bytes &data)
{
    Bytes packed(data.size() + data.size() / 50 + 1000);
    unsigned int packedSize = static_cast<unsigned int>(packed.size());
    Bytes copy = data;
    const int rc = BZ2_bzBuffToBuffCompress(reinterpret_cast<char *>(packed.data()), &packedSize,
                                            reinterpret_cast<char *>(copy.data()),
                                            static_cast<unsigned int>(copy.size()), 8, 0, 0);
    if (rc != BZ_OK)
    {
        throw std::runtime_error("test setup: bzip2 compress failed");
    }
    return Bytes(packed.begin() + 4, packed.begin() + packedSize);
}

// 5 property bytes, then a raw stream without an end marker, as the game stores it.
Bytes lzmaPayload(const Bytes &data)
{
    lzma_options_lzma options{};
    if (lzma_lzma_preset(&options, 6))
    {
        throw std::runtime_error("test setup: lzma preset failed");
    }
    options.ext_flags = 0;
    lzma_set_ext_size(options, data.size());
    const lzma_filter filters[2] = {{LZMA_FILTER_LZMA1EXT, &options}, {LZMA_VLI_UNKNOWN, nullptr}};
    Bytes out(5 + data.size() * 2 + 1000);
    size_t outPos = 5;
    if (lzma_properties_encode(&filters[0], out.data()) != LZMA_OK ||
        lzma_raw_buffer_encode(filters, nullptr, data.data(), data.size(), out.data(), &outPos, out.size()) !=
            LZMA_OK)
    {
        throw std::runtime_error("test setup: lzma encode failed");
    }
    out.resize(outPos);
    return out;
}

Bytes js5Payload(uint8_t type, const Bytes &data)
{
    switch (type)
    {
    case kBzip2:
        return bzip2Payload(data);
    case kGzip:
        return gzipPayload(data);
    case kLzma:
        return lzmaPayload(data);
    default:
        return data;
    }
}

Bytes js5Header(uint8_t type, uint32_t compressedSize, uint32_t uncompressedSize)
{
    Bytes out{type};
    putU32(out, compressedSize);
    if (type != kRaw)
    {
        putU32(out, uncompressedSize);
    }
    return out;
}

Bytes js5Container(uint8_t type, const Bytes &data)
{
    const Bytes payload = js5Payload(type, data);
    Bytes out = js5Header(type, static_cast<uint32_t>(payload.size()), static_cast<uint32_t>(data.size()));
    append(out, payload);
    return out;
}

Bytes zlbContainer(const Bytes &data)
{
    Bytes out{'Z', 'L', 'B', 1};
    putU32(out, static_cast<uint32_t>(data.size()));
    append(out, gzipPayload(data));
    return out;
}

Bytes withTrailing(Bytes container)
{
    append(container, {0xAA, 0xBB, 0xCC});
    return container;
}

Bytes cutTo(const Bytes &container, size_t size)
{
    return Bytes(container.begin(), container.begin() + static_cast<std::ptrdiff_t>(size));
}

Bytes withFlippedByte(Bytes container, size_t at)
{
    container[at] ^= 0xFF;
    return container;
}

// --- js5::decompress --------------------------------------------------------

// A copy that ends where readable memory ends, so that reading one byte too many crashes
// the case. A plain copy where that is not implemented.
class GuardedCopy
{
#ifdef _WIN32
    uint8_t *pages;
    uint8_t *start;

public:
    explicit GuardedCopy(const Bytes &bytes)
    {
        constexpr size_t kPage = 4096;
        const size_t readable = (bytes.size() / kPage + 1) * kPage;
        pages = static_cast<uint8_t *>(VirtualAlloc(nullptr, readable + kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        DWORD previous = 0;
        if (pages == nullptr || !VirtualProtect(pages + readable, kPage, PAGE_NOACCESS, &previous))
        {
            throw std::runtime_error("test setup: no guard page");
        }
        start = pages + readable - bytes.size();
        std::copy(bytes.begin(), bytes.end(), start);
    }
    ~GuardedCopy() { VirtualFree(pages, 0, MEM_RELEASE); }
    const uint8_t *data() const { return start; }
#else
    Bytes copy;

public:
    explicit GuardedCopy(const Bytes &bytes) : copy(bytes) {}
    const uint8_t *data() const { return copy.data(); }
#endif
    GuardedCopy(const GuardedCopy &) = delete;
    GuardedCopy &operator=(const GuardedCopy &) = delete;
};

struct Outcome
{
    bool isRefused = false;       // threw std::runtime_error
    bool isOtherException = false;
    std::string message;
    Bytes data;
};

Outcome decompressJs5(const uint8_t *data, size_t size)
{
    Outcome out;
    try
    {
        out.data = js5::decompress(data, size);
    }
    catch (const std::runtime_error &e)
    {
        out.isRefused = true;
        out.message = e.what();
    }
    catch (const std::exception &e)
    {
        out.isOtherException = true;
        out.message = e.what();
    }
    return out;
}

void expectRefused(const Outcome &outcome, const std::string &what)
{
    const std::string detail = outcome.isRefused          ? outcome.message
                               : outcome.isOtherException ? "WRONG EXCEPTION TYPE: " + outcome.message
                                                          : "ACCEPTED, " + std::to_string(outcome.data.size()) + " bytes";
    check(outcome.isRefused && !outcome.message.empty(), what + " -> " + detail);
}

void expectRefused(const Bytes &container, const std::string &what)
{
    announce(what);
    const GuardedCopy copy(container);
    expectRefused(decompressJs5(copy.data(), container.size()), what);
}

void js5Valid(uint8_t type)
{
    for (size_t size : {size_t{1}, size_t{5}, size_t{300}, size_t{300000}})
    {
        const Bytes data = sampleData(size);
        const Bytes container = js5Container(type, data);
        const std::string label = std::to_string(size) + " bytes, ";
        const Outcome exact = decompressJs5(container.data(), container.size());
        check(!exact.isRefused && exact.data == data, label + "exact length");
        const Bytes longer = withTrailing(container);
        const Outcome trailing = decompressJs5(longer.data(), longer.size());
        check(!trailing.isRefused && trailing.data == data, label + "bytes after the payload are ignored");
        expectRefused(cutTo(container, container.size() - 1), label + "one byte short");
    }
}

void js5EmptyValid()
{
    for (uint8_t type : {kRaw, kGzip})
    {
        const Bytes container = js5Container(type, {});
        const Outcome outcome = decompressJs5(container.data(), container.size());
        check(!outcome.isRefused && outcome.data.empty(), "type " + std::to_string(type) + ": no data at all is valid");
    }
}

// The payload itself is intact and in the buffer; only its declared length is damaged.
void js5HugeLength(uint8_t type, uint32_t compressedSize)
{
    const Bytes data = sampleData(300);
    Bytes container = js5Header(type, compressedSize, static_cast<uint32_t>(data.size()));
    append(container, js5Payload(type, data));
    expectRefused(container, "declared length " + hex(compressedSize));
}

void js5HeaderOnlyHugeLength(uint8_t type)
{
    expectRefused(js5Header(type, 0xFFFFFFFFu, 300), "header only, declared length 0xFFFFFFFF");
}

void js5ShortHeaders()
{
    for (uint8_t type : {kRaw, kBzip2, kGzip, kLzma})
    {
        const Bytes header = js5Header(type, 1, 1);
        for (size_t size = 0; size <= header.size(); size++)
        {
            expectRefused(cutTo(header, size),
                          "type " + std::to_string(type) + " cut to " + std::to_string(size) + " bytes");
        }
    }
    expectRefused(js5Header(4, 0, 0), "unknown type 4");
}

void js5EmptyPayload(uint8_t type)
{
    expectRefused(js5Header(type, 0, 0), "empty payload, 0 bytes declared");
    expectRefused(js5Header(type, 0, 300), "empty payload, 300 bytes declared");
    expectRefused(withTrailing(js5Header(type, 0, 300)), "empty payload, bytes after it");
}

void js5DamagedPayload(uint8_t type)
{
    const Bytes container = js5Container(type, sampleData(3000));
    expectRefused(withFlippedByte(container, 7), "larger uncompressed size declared");
    if (type == kLzma)
    {
        // LZMA data carries no checksum, so only impossible properties are sure to be noticed.
        Bytes badProperties = container;
        badProperties[9] = 0xFF;
        expectRefused(badProperties, "impossible properties byte");
        return;
    }
    expectRefused(withFlippedByte(container, 8), "smaller uncompressed size declared");
    expectRefused(withFlippedByte(container, 9), "first payload byte changed");
    expectRefused(withFlippedByte(container, container.size() / 2), "byte in the middle changed");
}

// A buffer that really holds the declared 4 GB. calloc hands out untouched pages, so
// this costs address space rather than memory as long as the payload is not copied.
void js5Bzip2FourGigabytes()
{
    constexpr uint32_t kLength = 0xFFFFFFFFu;
    const size_t size = size_t{9} + kLength;
    auto *buffer = static_cast<uint8_t *>(std::calloc(size, 1));
    if (buffer == nullptr)
    {
        std::printf("  SKIPPED CHECK  no 4 GB buffer available\n");
        return;
    }
    const Bytes header = js5Header(kBzip2, kLength, 300);
    std::memcpy(buffer, header.data(), header.size());
    announce("bzip2 payload of 0xFFFFFFFF bytes, all present");
    expectRefused(decompressJs5(buffer, size), "bzip2 payload of 0xFFFFFFFF bytes, all present");
    std::free(buffer);
}

// --- synthetic caches -------------------------------------------------------

constexpr int kEnumIndex = 17;  // enums: archive = id >> 8, file = id & 255
constexpr int kGoodArchive = 0;
constexpr int kDamagedArchive = 1;
constexpr int kMultiArchive = 2;
constexpr int kDamagedEnum = kDamagedArchive << 8;
constexpr int kEnumDefault = 0x01020304;

// An enum record: opcode 4 (int default), then the end.
Bytes enumRecord()
{
    Bytes out{4};
    putU32(out, kEnumDefault);
    out.push_back(0);
    return out;
}

void putU16(Bytes &out, int value)
{
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

// Format 6. Archives 0, 1, 2, ... holding fileCounts[i] files each: 0, 1, 2, ... The
// steps are the differences from one archive id, or file id, to the next.
Bytes referenceTable(const std::vector<int> &fileCounts, int archiveStep = 1, int fileStep = 1)
{
    Bytes out{6};
    putU32(out, 7);     // version
    out.push_back(0);  // no names, digests, sizes or hashes
    putU16(out, static_cast<int>(fileCounts.size()));
    for (size_t i = 0; i < fileCounts.size(); i++)
    {
        putU16(out, i == 0 ? 0 : archiveStep);
    }
    for (size_t i = 0; i < fileCounts.size() * 2; i++)
    {
        putU32(out, 0);  // crcs, then versions
    }
    for (int count : fileCounts)
    {
        putU16(out, count);
    }
    for (int count : fileCounts)
    {
        for (int file = 0; file < count; file++)
        {
            putU16(out, file == 0 ? 0 : fileStep);
        }
    }
    return out;
}

// The local multi-file layout: byte 1, the offset of each file and of the end, the files.
Bytes localArchive(const std::vector<Bytes> &files)
{
    Bytes out{1};
    size_t offset = 1 + 4 * (files.size() + 1);
    putU32(out, static_cast<uint32_t>(offset));
    for (const Bytes &file : files)
    {
        offset += file.size();
        putU32(out, static_cast<uint32_t>(offset));
    }
    for (const Bytes &file : files)
    {
        append(out, file);
    }
    return out;
}

class TempCache
{
    fs::path dir;

    void run(int index, const std::string &sql, const Bytes *blob = nullptr)
    {
        sqlite3 *db = nullptr;
        sqlite3_stmt *stmt = nullptr;
        bool isOk = sqlite3_open(file(index).string().c_str(), &db) == SQLITE_OK &&
                    sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK;
        if (isOk && blob != nullptr)
        {
            isOk = sqlite3_bind_blob(stmt, 1, blob->data(), static_cast<int>(blob->size()), SQLITE_TRANSIENT) ==
                   SQLITE_OK;
        }
        isOk = isOk && sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        if (!isOk)
        {
            throw std::runtime_error("test setup: sqlite failed: " + sql);
        }
    }

public:
    explicit TempCache(const std::string &name)
        : dir(fs::temp_directory_path() /
              ("nxtcache-damaged-" + name + "-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
    {
        fs::create_directories(dir);
    }

    ~TempCache()
    {
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }

    TempCache(const TempCache &) = delete;
    TempCache &operator=(const TempCache &) = delete;

    std::string path() const { return dir.string(); }
    fs::path file(int index) const { return dir / ("js5-" + std::to_string(index) + ".jcache"); }

    void create(int index)
    {
        run(index, "CREATE TABLE cache(KEY INTEGER PRIMARY KEY, DATA BLOB, VERSION INTEGER, CRC INTEGER)");
        run(index, "CREATE TABLE cache_index(KEY INTEGER PRIMARY KEY, DATA BLOB, VERSION INTEGER, CRC INTEGER)");
    }

    void putReference(int index, const Bytes &container)
    {
        run(index, "INSERT OR REPLACE INTO cache_index(KEY, DATA) VALUES(1, ?)", &container);
    }

    void putArchive(int index, int archive, const Bytes &container)
    {
        run(index, "INSERT OR REPLACE INTO cache(KEY, DATA) VALUES(" + std::to_string(archive) + ", ?)", &container);
    }

    // Archive 0 good, archive 1 as given, archive 2 good with three files.
    void fillEnums(const Bytes &damaged)
    {
        create(kEnumIndex);
        putReference(kEnumIndex, zlbContainer(referenceTable({1, 1, 3})));
        putArchive(kEnumIndex, kGoodArchive, zlbContainer(enumRecord()));
        putArchive(kEnumIndex, kDamagedArchive, damaged);
        putArchive(kEnumIndex, kMultiArchive, zlbContainer(localArchive({enumRecord(), enumRecord(), enumRecord()})));
    }
};

Bytes readAll(Archive &archive, int fileId)
{
    const RSBuffer buffer = archive.readFile(fileId);
    if (buffer.buffer == nullptr)
    {
        return {};
    }
    return Bytes(buffer.buffer + buffer.readPosition, buffer.buffer + buffer.writePosition);
}

using Container = std::pair<std::string, std::function<Bytes(const Bytes &)>>;

const std::string kGameFormat = "game format";

std::vector<Container> validContainers()
{
    std::vector<Container> out{{kGameFormat, zlbContainer}};
    for (uint8_t type : {kRaw, kBzip2, kGzip, kLzma})
    {
        out.emplace_back("js5 type " + std::to_string(type),
                         [type](const Bytes &data) { return js5Container(type, data); });
    }
    return out;
}

struct Damaged
{
    std::string name;
    Bytes container;
};

// One archive whose good content is an enum record, damaged in every way under test.
const std::vector<Damaged> &damagedContainers()
{
    static const std::vector<Damaged> all = [] {
        const Bytes good = zlbContainer(enumRecord());
        Bytes wrongSize = good;
        wrongSize[7]++;
        Bytes negativeSize = good;
        std::fill(negativeSize.begin() + 4, negativeSize.begin() + 8, uint8_t{0xFF});
        const Bytes gzipped = js5Container(kGzip, enumRecord());
        return std::vector<Damaged>{
            {"zlb-first-byte-changed", withFlippedByte(good, 8)},
            {"zlb-checksum-changed", withFlippedByte(good, good.size() - 5)},
            {"zlb-cut-in-half", cutTo(good, 8 + (good.size() - 8) / 2)},
            {"zlb-cut-after-magic", cutTo(good, 4)},
            {"zlb-cut-inside-size", cutTo(good, 6)},
            {"zlb-cut-after-size", cutTo(good, 8)},
            {"zlb-one-payload-byte", cutTo(good, 9)},
            {"zlb-size-too-large", wrongSize},
            {"zlb-size-ffffffff", negativeSize},
            {"js5-gzip-first-byte-changed", withFlippedByte(gzipped, 9)},
            {"js5-gzip-one-byte-short", cutTo(gzipped, gzipped.size() - 1)},
            {"js5-raw-length-ffffffff", js5Header(kRaw, 0xFFFFFFFFu, 0)},
            {"cut-to-three-bytes", cutTo(good, 3)},
        };
    }();
    return all;
}

// --- Index and RSCache ------------------------------------------------------

void indexValid()
{
    const Bytes large = sampleData(300000);
    const std::vector<Bytes> files{sampleData(10), sampleData(5000), sampleData(1)};
    for (const auto &[name, pack] : validContainers())
    {
        for (bool hasTrailing : {false, true})
        {
            const auto finish = [&](const Bytes &data) { return hasTrailing ? withTrailing(pack(data)) : pack(data); };
            TempCache cache("valid");
            cache.create(kEnumIndex);
            cache.putReference(kEnumIndex, finish(referenceTable({1, 3})));
            cache.putArchive(kEnumIndex, 0, finish(large));
            cache.putArchive(kEnumIndex, 1, finish(localArchive(files)));
            Index index(kEnumIndex, cache.file(kEnumIndex).string());
            const std::string label = name + (hasTrailing ? ", bytes after the payload: " : ": ");
            check(index.version == 7 && index.archiveIds == std::vector<int>{0, 1}, label + "reference table");
            check(index.archive(0).loaded && readAll(index.archive(0), 0) == large, label + "single-file archive");
            if (name != kGameFormat)
            {
                continue;  // the offset table belongs to the game's own container
            }
            bool isSame = index.archive(1).loaded;
            for (int file = 0; file < 3; file++)
            {
                isSame = isSame && readAll(index.archive(1), file) == files[static_cast<size_t>(file)];
            }
            check(isSame, label + "three-file archive");
        }
    }
}

// Every possible cut of a game-format archive: refused, or the complete data. The
// container stores no compressed length, so a cut that only takes the end marker and
// the checksum goes unnoticed.
void indexEveryCut()
{
    const Bytes data = sampleData(300);
    const Bytes good = zlbContainer(data);
    TempCache cache("cuts");
    cache.create(kEnumIndex);
    cache.putReference(kEnumIndex, zlbContainer(referenceTable({1})));
    cache.putArchive(kEnumIndex, 0, good);
    Index index(kEnumIndex, cache.file(kEnumIndex).string());
    int refused = 0;
    int complete = 0;
    for (size_t size = 1; size < good.size(); size++)
    {
        cache.putArchive(kEnumIndex, 0, cutTo(good, size));
        Archive &archive = index.archive(0);
        refused += !archive.loaded && readAll(archive, 0).empty();
        complete += archive.loaded && readAll(archive, 0) == data;
        archive.loaded = false;
        archive.data = RSBuffer(nullptr, 0);
    }
    const int cuts = static_cast<int>(good.size()) - 1;
    check(refused + complete == cuts, std::to_string(cuts) + " cuts: " + std::to_string(refused) + " refused, " +
                                          std::to_string(complete) + " complete without the end of the stream");
}

void indexDamagedArchive(const Damaged &damaged)
{
    TempCache cache("archive");
    cache.fillEnums(damaged.container);
    Index index(kEnumIndex, cache.file(kEnumIndex).string());
    for (int attempt = 1; attempt <= 2; attempt++)
    {
        const std::string label = "read " + std::to_string(attempt);
        announce(label);
        try
        {
            Archive &archive = index.archive(kDamagedArchive);
            check(!archive.loaded, label + ": not loaded");
            check(readAll(archive, 0).empty(), label + ": no data");
        }
        catch (const std::exception &e)
        {
            check(false, label + ": Index::archive threw: " + e.what());
        }
    }
    check(readAll(index.archive(kGoodArchive), 0) == enumRecord(), "the archive before it reads");
    check(readAll(index.archive(kMultiArchive), 2) == enumRecord(), "the archive after it reads");
    cache.putArchive(kEnumIndex, kDamagedArchive, zlbContainer(enumRecord()));
    Archive &repaired = index.archive(kDamagedArchive);
    check(repaired.loaded && readAll(repaired, 0) == enumRecord(),
          "after a repair the same handle reads it");
}

template <typename Fn>
void expectThrow(Fn &&fn, const std::string &mustMention, const std::string &what)
{
    announce(what);
    try
    {
        fn();
        check(false, what + " -> no error");
    }
    catch (const std::runtime_error &e)
    {
        check(std::string(e.what()).find(mustMention) != std::string::npos, what + " -> " + e.what());
    }
}

void cacheDamagedArchive(const Damaged &damaged)
{
    TempCache files("cache");
    files.fillEnums(damaged.container);
    RSCache cache(files.path());
    const std::string mention = "index 17 archive 1";
    expectThrow([&] { cache.archive(kEnumIndex, kDamagedArchive); }, mention, "RSCache::archive");
    expectThrow([&] { cache.file(kEnumIndex, kDamagedArchive, 0); }, mention, "RSCache::file");
    ConfigProvider<EnumType> enums(&cache, kEnumIndex, -1, 8);
    expectThrow([&] { enums.provide(kDamagedEnum); }, mention, "ConfigProvider::provide");
    expectThrow([&] { enums.preload(); }, mention, "ConfigProvider::preload");
    check(enums.provide(0).intDefault == kEnumDefault, "a good config beside it decodes");
    files.putArchive(kEnumIndex, kDamagedArchive, zlbContainer(enumRecord()));
    check(enums.provide(kDamagedEnum).intDefault == kEnumDefault, "after a repair the same cache reads it");
}

// The last archive decides the capacity, so its damage has to come out there too.
void providerLastArchive()
{
    TempCache files("last");
    files.create(kEnumIndex);
    files.putReference(kEnumIndex, zlbContainer(referenceTable({1, 1})));
    files.putArchive(kEnumIndex, 0, zlbContainer(enumRecord()));
    files.putArchive(kEnumIndex, 1, withFlippedByte(zlbContainer(enumRecord()), 8));
    RSCache cache(files.path());
    ConfigProvider<EnumType> enums(&cache, kEnumIndex, -1, 8);
    expectThrow([&] { enums.getCapacity(); }, "index 17 archive 1", "ConfigProvider::getCapacity");
}

void cacheAbsentArchive()
{
    TempCache files("absent");
    files.fillEnums(zlbContainer(enumRecord()));
    files.putReference(kEnumIndex, zlbContainer(referenceTable({1, 1, 3, 1})));
    RSCache cache(files.path());
    Archive &listed = cache.archive(kEnumIndex, 3);
    check(listed.id == 3 && !listed.loaded && readAll(listed, 0).empty(),
          "listed but not stored: no error, no data");
    check(cache.archive(kEnumIndex, 9).id == -1, "not listed: id -1");
    check(cache.archiveIds(kEnumIndex + 1).empty(), "an index without a file has no archives");
    check(!fs::exists(files.file(kEnumIndex + 1)), "and no file is created for it");
}

// The most memory this process has asked for so far; 0 where that is not implemented.
size_t peakMegabytes()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
    return counters.PeakPagefileUsage / (1024 * 1024);
#else
    return 0;
#endif
}

void damagedReference(const Bytes &container)
{
    TempCache files("reference");
    files.fillEnums(zlbContainer(enumRecord()));
    files.putReference(kEnumIndex, container);
    RSCache cache(files.path());
    for (int attempt = 1; attempt <= 2; attempt++)
    {
        expectThrow([&] { cache.archiveIds(kEnumIndex); }, "index 17",
                    "archiveIds, attempt " + std::to_string(attempt));
    }
    check(peakMegabytes() < 500, "peak memory " + std::to_string(peakMegabytes()) + " MB");
    // Windows refuses to rename a file that a leaked database handle still holds.
    std::error_code ec;
    const fs::path moved = files.file(kEnumIndex).string() + ".moved";
    fs::rename(files.file(kEnumIndex), moved, ec);
    check(!ec, "the cache file is not left open");
    if (!ec)
    {
        fs::rename(moved, files.file(kEnumIndex));
    }
    files.putReference(kEnumIndex, zlbContainer(referenceTable({1, 1, 3})));
    check(cache.archiveIds(kEnumIndex) == std::vector<int>{0, 1, 2}, "after a repair the same cache reads it");
    check(readAll(cache.archive(kEnumIndex, kDamagedArchive), 0) == enumRecord(), "and its archives");
}

// Format 7 stores a count or id of 32768 or more in 4 bytes with the top bit set.
Bytes tableWithHugeArchiveCount()
{
    Bytes out{7};
    putU32(out, 7);
    out.push_back(0);
    putU32(out, 0xFFFFFFFFu);
    return out;
}

Bytes tableWithHugeFileCount()
{
    Bytes out{7};
    putU32(out, 7);
    out.push_back(0);
    putU16(out, 1);  // one archive, id 0
    putU16(out, 0);
    putU32(out, 0);
    putU32(out, 0);
    putU32(out, 0xFFFFFFFFu);
    return out;
}

// Two steps that together pass the largest id.
Bytes tableWithHugeArchiveIds()
{
    Bytes out{7};
    putU32(out, 7);
    out.push_back(0);
    putU16(out, 2);
    putU32(out, 0xFFFFFFFFu);
    putU32(out, 0xFFFFFFFFu);
    for (int i = 0; i < 4; i++)
    {
        putU32(out, 0);
    }
    putU32(out, 0);  // no files in either
    return out;
}

// The second id takes 4 bytes, so the table is long enough for two small archives, and
// only the last file count is missing.
Bytes tableWithoutLastFileCount()
{
    Bytes out{7};
    putU32(out, 7);
    out.push_back(0);
    putU16(out, 2);
    putU16(out, 0);
    putU32(out, 0x80010000u);
    for (int i = 0; i < 4; i++)
    {
        putU32(out, 0);
    }
    putU16(out, 0);
    return out;
}

constexpr int kFarArchive = 70000;  // needs 4 bytes in format 7

int variantSecondId(int format)
{
    return format == 7 ? kFarArchive : 5;
}

// Archives 3 (files 2 and 4) and variantSecondId (no files), each with fields that tell
// them apart.
Bytes tableVariant(int format, int mask)
{
    const auto put = [format](Bytes &out, int value) {
        if (format == 7 && value > 0x7FFF)
        {
            putU32(out, static_cast<uint32_t>(value) | 0x80000000u);
        }
        else
        {
            putU16(out, value);
        }
    };
    Bytes out{static_cast<uint8_t>(format)};
    if (format >= 6)
    {
        putU32(out, 7);
    }
    out.push_back(static_cast<uint8_t>(mask));
    put(out, 2);
    put(out, 3);
    put(out, variantSecondId(format) - 3);
    const auto putFields = [&out](uint32_t base) {
        putU32(out, base);
        putU32(out, base + 1);
    };
    if ((mask & 1) != 0)
    {
        putFields(100);
    }
    putFields(200);
    if ((mask & 8) != 0)
    {
        putFields(300);
    }
    if ((mask & 2) != 0)
    {
        out.insert(out.end(), 64, 'a');
        out.insert(out.end(), 64, 'b');
    }
    if ((mask & 4) != 0)
    {
        putFields(400);
        putFields(410);
    }
    putFields(500);
    for (int value : {2, 0, 2, 2})  // file counts, then the file ids of the first
    {
        put(out, value);
    }
    if ((mask & 1) != 0)
    {
        putFields(600);
    }
    return out;
}

bool isVariantRead(Index &index, int format, int mask)
{
    const int second = variantSecondId(format);
    if (index.archiveIds != std::vector<int>{3, second} || index.version != (format >= 6 ? 7 : 0))
    {
        return false;
    }
    const Archive &a = index.archives.at(3);
    const Archive &b = index.archives.at(second);
    const auto isField = [&](int Archive::*field, int bit, int first) {
        const bool isStored = bit == 0 || (mask & bit) != 0;
        return a.*field == (isStored ? first : 0) && b.*field == (isStored ? first + 1 : 0);
    };
    const bool hasNames = (mask & 1) != 0;
    const bool hasDigests = (mask & 2) != 0;
    const bool hasSizes = (mask & 4) != 0;
    return isField(&Archive::nameHash, 1, 100) && isField(&Archive::crc, 0, 200) &&
           isField(&Archive::hash, 8, 300) && isField(&Archive::version, 0, 500) &&
           a.whirlpool[63] == (hasDigests ? 'a' : 0) && b.whirlpool[63] == (hasDigests ? 'b' : 0) &&
           a.compressedSize == (hasSizes ? 400 : 0) && a.uncompressedSize == (hasSizes ? 401 : 0) &&
           b.compressedSize == (hasSizes ? 410 : 0) && b.uncompressedSize == (hasSizes ? 411 : 0) &&
           a.fileIds == std::multiset<int>{2, 4} && b.fileIds.empty() &&
           a.files.at(2).name == (hasNames ? 600 : 0) && a.files.at(4).name == (hasNames ? 601 : 0);
}

std::vector<Damaged> damagedReferences()
{
    const Bytes good = zlbContainer(referenceTable({1, 1, 3}));
    Bytes wrongSize = good;
    wrongSize[7]++;
    // Bytes 5 and on of this one look like a reference table: format 6, 2 archives.
    Bytes lookalike = js5Header(kGzip, 0x00000006u, 0);
    lookalike.insert(lookalike.end(), {0, 0, 2, 0, 1, 0, 1, 0, 0});
    return {
        {"zlb-first-byte-changed", withFlippedByte(good, 8)},
        {"zlb-cut-in-half", cutTo(good, good.size() / 2)},
        {"zlb-cut-after-magic", cutTo(good, 4)},
        {"zlb-size-too-large", wrongSize},
        {"js5-gzip-first-byte-changed", withFlippedByte(js5Container(kGzip, referenceTable({1, 1, 3})), 9)},
        {"js5-gzip-lookalike", lookalike},
        {"js5-raw-length-ffffffff", js5Header(kRaw, 0xFFFFFFFFu, 0)},
        {"cut-to-one-byte", cutTo(good, 1)},
        {"cut-to-three-bytes", cutTo(good, 3)},
        {"table-empty", zlbContainer({})},
        {"table-bad-format", zlbContainer({9, 9, 9})},
        {"table-repeated-archive-id", zlbContainer(referenceTable(std::vector<int>(500, 1), 0))},
        {"table-repeated-file-id", zlbContainer(referenceTable({1, 1, 3}, 1, 0))},
        {"table-impossible-archive-count", zlbContainer(tableWithHugeArchiveCount())},
        {"table-impossible-file-count", zlbContainer(tableWithHugeFileCount())},
        {"table-archive-id-out-of-range", zlbContainer(tableWithHugeArchiveIds())},
        {"table-file-counts-cut-off", zlbContainer(tableWithoutLastFileCount())},
        {"table-cut-short", zlbContainer(cutTo(referenceTable({1, 1, 3}), 40))},
    };
}

// The smallest table for its number of archives: none has a file.
void indexTableWithoutFiles()
{
    TempCache cache("no-files");
    cache.create(kEnumIndex);
    cache.putReference(kEnumIndex, zlbContainer(referenceTable(std::vector<int>(100, 0))));
    const Index index(kEnumIndex, cache.file(kEnumIndex).string());
    check(index.archiveIds.size() == 100 && index.archives.size() == 100, "100 archives without files are read");
}

// Every possible cut of a table inside an intact container is refused, for every
// combination of format and optional fields; the whole table, with or without bytes
// after it, is read in full.
void indexTableVariants()
{
    TempCache cache("variants");
    cache.create(kEnumIndex);
    for (int format = 5; format <= 7; format++)
    {
        for (int mask = 0; mask < 16; mask++)
        {
            const Bytes table = tableVariant(format, mask);
            const std::string label = "format " + std::to_string(format) + ", fields " + std::to_string(mask);
            bool isRead = true;
            for (const Bytes &whole : {table, withTrailing(table)})
            {
                cache.putReference(kEnumIndex, js5Container(kRaw, whole));
                Index index(kEnumIndex, cache.file(kEnumIndex).string());
                isRead = isRead && isVariantRead(index, format, mask);
            }
            check(isRead, label + ": read in full");
            // Through the live source, which needs no file per cut.
            int accepted = 0;
            for (size_t size = 1; size < table.size(); size++)
            {
                const Bytes cut = js5Container(kRaw, cutTo(table, size));
                const Index index(kEnumIndex, "no-such-file.jcache",
                                  [&cut](int, int) { return std::optional<Bytes>(cut); });
                accepted += !index.archives.empty();
            }
            check(accepted == 0, label + ": " + std::to_string(accepted) + " cut tables accepted");
        }
    }
}

// A live source is optional, so its damage is logged and the index stays empty.
void indexLiveReference()
{
    const auto open = [](const Bytes &table) {
        return std::make_unique<Index>(kEnumIndex, "no-such-file.jcache",
                                       [table](int, int) { return std::optional<Bytes>(js5Container(kGzip, table)); });
    };
    check(open(referenceTable({1, 1, 3}))->archiveIds == std::vector<int>{0, 1, 2}, "a good live table is used");
    const std::vector<Damaged> tables{
        {"bad format", {9, 9, 9}},
        {"repeated archive id", referenceTable(std::vector<int>(500, 1), 0)},
        {"impossible archive count", tableWithHugeArchiveCount()},
        {"impossible file count", tableWithHugeFileCount()},
        {"cut short", cutTo(referenceTable({1, 1, 3}), 40)},
    };
    for (const Damaged &damaged : tables)
    {
        announce(damaged.name);
        const auto index = open(damaged.container);
        check(index->archiveIds.empty() && index->archives.empty() && index->version == 0,
              damaged.name + ": no error, empty index");
    }
}

#ifdef _WIN32
size_t privateBytes()
{
    PROCESS_MEMORY_COUNTERS_EX counters{};
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                            sizeof(counters));
    return counters.PrivateUsage;
}

void indexNoLeak()
{
    constexpr int kReads = 100;
    constexpr size_t kMegabyte = 1024 * 1024;
    TempCache cache("leak");
    cache.fillEnums(withFlippedByte(zlbContainer(sampleData(4 * kMegabyte)), 8));
    Index index(kEnumIndex, cache.file(kEnumIndex).string());
    size_t before = 0;
    for (int i = 0; i < kReads; i++)
    {
        try
        {
            index.archive(kDamagedArchive);
        }
        catch (const std::exception &)
        {
            // Reported by the damaged-archive cases; this one only measures memory.
        }
        if (i == 4)
        {
            before = privateBytes();  // allocator and sqlite caches are warm
        }
    }
    const size_t after = privateBytes();
    const size_t grown = after > before ? (after - before) / kMegabyte : 0;
    check(grown < 20, std::to_string(kReads) + " failed reads of a 2 MB archive grew memory by " +
                          std::to_string(grown) + " MB");
}
#endif

// --- C API ------------------------------------------------------------------

struct CacheCloser
{
    void operator()(nxt_cache *handle) const { nxt_cache_close(handle); }
};

using CacheHandle = std::unique_ptr<nxt_cache, CacheCloser>;

struct ApiCall
{
    std::string name;
    std::function<nxt_result(nxt_cache *)> run;
};

ApiCall jsonCall(const std::string &name, std::function<nxt_result(nxt_cache *, char **, size_t *)> fn)
{
    return {name, [fn = std::move(fn)](nxt_cache *handle) {
                char *text = nullptr;
                size_t size = 0;
                const nxt_result rc = fn(handle, &text, &size);
                if (rc == NXT_OK)
                {
                    std::printf("        returned %.*s\n", static_cast<int>(std::min<size_t>(size, 60)), text);
                }
                nxt_free(text);
                return rc;
            }};
}

ApiCall idsCall(const std::string &name, std::function<nxt_result(nxt_cache *, int **, size_t *)> fn)
{
    return {name, [fn = std::move(fn)](nxt_cache *handle) {
                int *ids = nullptr;
                size_t count = 0;
                const nxt_result rc = fn(handle, &ids, &count);
                if (rc == NXT_OK)
                {
                    std::printf("        returned %zu ids\n", count);
                }
                nxt_free(ids);
                return rc;
            }};
}

std::vector<ApiCall> archiveCalls(int archiveId = kDamagedArchive)
{
    return {
        {"nxt_read_file_raw",
         [archiveId](nxt_cache *handle) {
             uint8_t *data = nullptr;
             size_t size = 0;
             const nxt_result rc = nxt_read_file_raw(handle, kEnumIndex, archiveId, 0, &data, &size);
             nxt_free(data);
             return rc;
         }},
        jsonCall("nxt_get_enum_json",
                 [archiveId](nxt_cache *h, char **out, size_t *len) {
                     return nxt_get_enum_json(h, archiveId << 8, out, len);
                 }),
        jsonCall("nxt_dump_all_json",
                 [](nxt_cache *h, char **out, size_t *len) { return nxt_dump_all_json(h, "enum", -1, out, len); }),
    };
}

std::vector<ApiCall> referenceCalls()
{
    std::vector<ApiCall> calls = archiveCalls();
    calls.push_back(idsCall("nxt_list_archive_ids", [](nxt_cache *h, int **ids, size_t *count) {
        return nxt_list_archive_ids(h, kEnumIndex, ids, count);
    }));
    calls.push_back(idsCall("nxt_list_type_ids", [](nxt_cache *h, int **ids, size_t *count) {
        return nxt_list_type_ids(h, "enum", ids, count);
    }));
    return calls;
}

// NOT_FOUND would tell the caller that the data does not exist, so it counts as wrong.
void expectApiErrors(nxt_cache *handle, const std::vector<ApiCall> &calls)
{
    for (const ApiCall &call : calls)
    {
        announce(call.name);
        const nxt_result rc = call.run(handle);
        const std::string error = rc == NXT_OK ? "" : nxt_last_error();
        check((rc == NXT_ERR_DECODE || rc == NXT_ERR_IO) && !error.empty(),
              call.name + " -> " + std::to_string(rc) + " \"" + error + "\"");
    }
}

void expectApiSuccess(nxt_cache *handle, const std::vector<ApiCall> &calls)
{
    for (const ApiCall &call : calls)
    {
        check(call.run(handle) == NXT_OK, "after a repair, same handle: " + call.name);
    }
}

void apiDamagedArchive(const Damaged &damaged)
{
    TempCache files("api");
    files.fillEnums(damaged.container);
    const CacheHandle handle(nxt_cache_open_local(files.path().c_str()));
    expectApiErrors(handle.get(), archiveCalls());
    char *text = nullptr;
    size_t size = 0;
    check(nxt_get_enum_json(handle.get(), 0, &text, &size) == NXT_OK, "a good enum beside it still reads");
    nxt_free(text);
    files.putArchive(kEnumIndex, kDamagedArchive, zlbContainer(enumRecord()));
    expectApiSuccess(handle.get(), archiveCalls());
}

void apiDamagedReference(const Bytes &container)
{
    TempCache files("api-reference");
    files.fillEnums(zlbContainer(enumRecord()));
    files.putReference(kEnumIndex, container);
    const CacheHandle handle(nxt_cache_open_local(files.path().c_str()));
    expectApiErrors(handle.get(), referenceCalls());
    files.putReference(kEnumIndex, zlbContainer(referenceTable({1, 1, 3})));
    expectApiSuccess(handle.get(), referenceCalls());
}

// Database rows are loaded once per handle, all from one archive.
void apiDamagedRows(const std::function<Bytes(const Bytes &)> &damage)
{
    constexpr int kConfigIndex = 2;
    constexpr int kRowArchive = 41;
    const Bytes good = zlbContainer({4, 5, 0});  // opcode 4: table 5
    Bytes table{6};
    putU32(table, 7);
    table.push_back(0);
    for (int value : {1, kRowArchive, 0, 0, 0, 0, 1, 0})  // one archive, crc, version, one file
    {
        putU16(table, value);
    }
    TempCache files("rows");
    files.create(kConfigIndex);
    files.putReference(kConfigIndex, zlbContainer(table));
    files.putArchive(kConfigIndex, kRowArchive, damage(good));
    const std::vector<ApiCall> calls{
        jsonCall("nxt_get_dbrow_json", [](nxt_cache *h, char **out, size_t *len) {
            const nxt_result rc = nxt_get_dbrow_json(h, 0, out, len);
            return rc == NXT_OK && std::strstr(*out, "\"tableId\":5") == nullptr ? NXT_ERR_INTERNAL : rc;
        }),
        jsonCall("nxt_dump_all_json", [](nxt_cache *h, char **out, size_t *len) {
            const nxt_result rc = nxt_dump_all_json(h, "dbrow", -1, out, len);
            return rc == NXT_OK && std::strstr(*out, "\"tableId\":5") == nullptr ? NXT_ERR_INTERNAL : rc;
        }),
    };
    // Each call is the first one on one of the handles.
    const CacheHandle first(nxt_cache_open_local(files.path().c_str()));
    const CacheHandle second(nxt_cache_open_local(files.path().c_str()));
    expectApiErrors(first.get(), {calls[0], calls[0], calls[1]});
    expectApiErrors(second.get(), {calls[1], calls[1], calls[0]});
    files.putArchive(kConfigIndex, kRowArchive, good);
    expectApiSuccess(first.get(), calls);
    expectApiSuccess(second.get(), {calls[1], calls[0]});
}

// The three-file archive, with a payload that decompresses but whose file table is wrong.
std::vector<Damaged> damagedFileTables()
{
    const auto table = [](uint8_t first, const std::vector<uint32_t> &offsets) {
        Bytes out{first};
        for (uint32_t offset : offsets)
        {
            putU32(out, offset);
        }
        append(out, sampleData(20));
        return out;
    };
    return {
        {"offsets-go-back", zlbContainer(table(1, {17, 30, 20, 37}))},
        {"offset-negative", zlbContainer(table(1, {17, 0xFFFFFFF0u, 30, 37}))},
        {"first-offset-negative", zlbContainer(table(1, {0xFFFFFFF1u, 20, 30, 37}))},
        {"first-offset-inside-the-table", zlbContainer(table(1, {16, 20, 30, 37}))},
        {"first-offset-too-small", zlbContainer(table(1, {5, 20, 30, 37}))},
        {"offset-past-the-end", zlbContainer(table(1, {17, 20, 30, 38}))},
        {"ends-before-the-data", zlbContainer(table(1, {17, 20, 30, 36}))},
        {"cut-short", zlbContainer(Bytes{1, 0, 0, 0, 0, 0, 0})},
        {"cut-inside-the-table", zlbContainer(Bytes{1, 0, 0, 0, 17, 0, 0, 0, 20})},
        {"without-files", zlbContainer(Bytes{1, 0, 0, 0, 5})},
        {"empty", zlbContainer(Bytes{})},
    };
}

void damagedFileTable(const Bytes &container)
{
    TempCache files("file-table");
    files.fillEnums(zlbContainer(enumRecord()));
    files.putArchive(kEnumIndex, kMultiArchive, container);
    RSCache cache(files.path());
    for (int attempt = 1; attempt <= 2; attempt++)
    {
        expectThrow([&] { cache.archive(kEnumIndex, kMultiArchive); }, "index 17 archive 2",
                    "RSCache::archive, attempt " + std::to_string(attempt));
    }
    check(peakMegabytes() < 500, "peak memory " + std::to_string(peakMegabytes()) + " MB");
    const CacheHandle handle(nxt_cache_open_local(files.path().c_str()));
    expectApiErrors(handle.get(), archiveCalls(kMultiArchive));
    // Empty files are valid, also first and last.
    files.putArchive(kEnumIndex, kMultiArchive, zlbContainer(localArchive({{}, {0, 0, 0}, {}})));
    Archive &repaired = cache.archive(kEnumIndex, kMultiArchive);
    check(readAll(repaired, 0).empty() && readAll(repaired, 1) == Bytes{0, 0, 0} &&
              readAll(repaired, 2).empty() && repaired.loaded,
          "after a repair the same cache reads it");
    expectApiSuccess(handle.get(), {archiveCalls(kMultiArchive).back()});
}

// Only the game's own container can hold a single file for several listed ones. In any
// other, data without a file table must not come back as the first file.
void fileTableInOtherContainer()
{
    Bytes data = localArchive({enumRecord(), enumRecord(), enumRecord()});
    data[0] = 9;
    TempCache cache("other-container");
    cache.fillEnums(zlbContainer(enumRecord()));
    cache.putArchive(kEnumIndex, kMultiArchive, js5Container(kGzip, data));
    Index index(kEnumIndex, cache.file(kEnumIndex).string());
    Archive &archive = index.archive(kMultiArchive);
    check(!archive.loaded, "not loaded");
    for (int file = 0; file < 3; file++)
    {
        check(readAll(archive, file).empty(), "file " + std::to_string(file) + " has no bytes");
    }
}

// An intact archive that is older than the reference table, as in a cache that the game
// has not finished updating: the table lists another number of files than it holds.
struct Outdated
{
    std::string name;
    int listed;
    Bytes container;
    std::vector<Bytes> files;  // what each listed file has to read as; empty: absent
};

std::vector<Outdated> outdatedArchives()
{
    // Its first four bytes would pass for one more offset, that of the first of two files.
    const Bytes lure{0, 0, 0, 13};
    const Bytes other = enumRecord();
    const Bytes third{0, 7, 7};
    // Two offsets that would pass for a table of one file, but it is the file.
    const Bytes tableLike = localArchive({{0, 0}});
    return {
        {"same-count", 2, zlbContainer(localArchive({lure, other})), {lure, other}},
        {"one-file-fewer", 3, zlbContainer(localArchive({lure, other})), {lure, other, {}}},
        {"two-files-fewer", 4, zlbContainer(localArchive({lure, other})), {lure, other, {}, {}}},
        {"many-files-fewer", 200, zlbContainer(localArchive({lure, other})), {lure, other}},
        {"one-file-held", 3, zlbContainer(other), {other, {}, {}}},
        {"one-file-held-in-a-table", 2, zlbContainer(localArchive({other})), {other, {}}},
        {"one-file-more", 2, zlbContainer(localArchive({lure, other, third})), {lure, other}},
        {"two-files-more", 2, zlbContainer(localArchive({lure, other, third, third})), {lure, other}},
        {"one-file-listed-two-held", 1, zlbContainer(localArchive({lure, other})), {lure}},
        {"one-file-listed-three-held", 1, zlbContainer(localArchive({lure, other, third})), {lure}},
        {"one-file-that-looks-like-a-table", 1, zlbContainer(tableLike), {tableLike}},
        {"one-file-in-a-js5-container", 1, js5Container(kGzip, localArchive({lure, other})), {localArchive({lure, other})}},
        {"no-file-listed", 0, zlbContainer(localArchive({lure, other})), {}},
        {"no-file-listed-one-held", 0, zlbContainer(other), {}},
        {"no-file-listed-one-held-that-starts-with-1", 0, zlbContainer({1, 2, 3}), {}},
    };
}

void outdatedFiles(TempCache &files, const Outdated &outdated)
{
    files.fillEnums(zlbContainer(enumRecord()));
    files.putReference(kEnumIndex, zlbContainer(referenceTable({1, 1, outdated.listed})));
    files.putArchive(kEnumIndex, kMultiArchive, outdated.container);
}

void indexOutdatedArchive(const Outdated &outdated)
{
    TempCache cache("outdated");
    outdatedFiles(cache, outdated);
    Index index(kEnumIndex, cache.file(kEnumIndex).string());
    Archive &archive = index.archive(kMultiArchive);
    check(archive.loaded && !archive.isDamaged, "loaded, and not damaged");
    int wrong = 0;
    for (int file = 0; file < outdated.listed + 3; file++)
    {
        const auto at = static_cast<size_t>(file);
        wrong += readAll(archive, file) != (at < outdated.files.size() ? outdated.files[at] : Bytes{});
    }
    check(wrong == 0, std::to_string(wrong) + " files with wrong bytes");
}

void apiOutdatedArchive(const Outdated &outdated)
{
    TempCache files("api-outdated");
    outdatedFiles(files, outdated);
    const CacheHandle handle(nxt_cache_open_local(files.path().c_str()));
    size_t held = 0;
    int wrongRaw = 0;
    int wrongJson = 0;
    for (int file = 0; file < outdated.listed + 3; file++)
    {
        const auto at = static_cast<size_t>(file);
        const Bytes expected = at < outdated.files.size() ? outdated.files[at] : Bytes{};
        held += !expected.empty();
        const nxt_result expectedCode = expected.empty() ? NXT_ERR_NOT_FOUND : NXT_OK;
        uint8_t *data = nullptr;
        size_t size = 0;
        const nxt_result rawCode = nxt_read_file_raw(handle.get(), kEnumIndex, kMultiArchive, file, &data, &size);
        wrongRaw += rawCode != expectedCode || Bytes(data, data + size) != expected;
        nxt_free(data);
        char *text = nullptr;
        wrongJson += nxt_get_enum_json(handle.get(), (kMultiArchive << 8) + file, &text, &size) != expectedCode;
        nxt_free(text);
    }
    check(wrongRaw == 0, std::to_string(wrongRaw) + " wrong answers from nxt_read_file_raw");
    check(wrongJson == 0, std::to_string(wrongJson) + " wrong answers from nxt_get_enum_json");
    char *text = nullptr;
    size_t size = 0;
    const nxt_result rc = nxt_dump_all_json(handle.get(), "enum", -1, &text, &size);
    size_t entries = 0;
    for (const char *at = text; at != nullptr && (at = std::strstr(at, "\"id\":")) != nullptr; at++)
    {
        entries++;
    }
    nxt_free(text);
    // The two archives beside it hold one enum each.
    check(rc == NXT_OK && entries == held + 2, "full dump: code " + std::to_string(rc) + ", " +
                                                   std::to_string(entries) + " of " + std::to_string(held + 2) +
                                                   " entries");
}

// --- cases ------------------------------------------------------------------

struct Case
{
    std::string name;
    std::function<void()> run;
};

void addJs5Cases(std::vector<Case> &cases)
{
    cases.push_back({"js5-empty-valid", js5EmptyValid});
    cases.push_back({"js5-short-headers", js5ShortHeaders});
    for (uint8_t type : {kRaw, kBzip2, kGzip, kLzma})
    {
        const std::string prefix = "js5-type" + std::to_string(type) + "-";
        cases.push_back({prefix + "valid", [type] { js5Valid(type); }});
        cases.push_back({prefix + "header-only-length-ffffffff", [type] { js5HeaderOnlyHugeLength(type); }});
        // Around the first length whose sum with the header size passes 32 bits, and
        // the limits of 31 and 32 bits.
        const uint32_t headerSize = type == kRaw ? 5 : 9;
        for (uint32_t length : {0x7FFFFFFFu, 0x80000000u, 0u - headerSize - 1, 0u - headerSize, 0xFFFFFFFFu})
        {
            cases.push_back({prefix + "length-" + hex(length), [=] { js5HugeLength(type, length); }});
        }
        if (type != kRaw)
        {
            cases.push_back({prefix + "empty-payload", [type] { js5EmptyPayload(type); }});
            cases.push_back({prefix + "damaged-payload", [type] { js5DamagedPayload(type); }});
        }
    }
    cases.push_back({"js5-type1-four-gigabytes", js5Bzip2FourGigabytes});
}

std::vector<Case> allCases()
{
    std::vector<Case> cases;
    addJs5Cases(cases);
    cases.push_back({"index-valid", indexValid});
    cases.push_back({"index-every-cut", indexEveryCut});
    cases.push_back({"index-table-without-files", indexTableWithoutFiles});
    cases.push_back({"index-table-variants", indexTableVariants});
    cases.push_back({"index-live-reference", indexLiveReference});
    cases.push_back({"cache-absent-archive", cacheAbsentArchive});
    cases.push_back({"provider-last-archive", providerLastArchive});
    cases.push_back({"api-rows-damaged", [] {
                         apiDamagedRows([](const Bytes &good) { return withFlippedByte(good, 8); });
                     }});
    cases.push_back({"api-rows-wrong-size", [] {
                         apiDamagedRows([](const Bytes &good) { return withFlippedByte(good, 7); });
                     }});
    for (const Damaged &damaged : damagedFileTables())
    {
        cases.push_back({"file-table-" + damaged.name, [damaged] { damagedFileTable(damaged.container); }});
    }
    cases.push_back({"file-table-in-another-container", fileTableInOtherContainer});
    for (const Outdated &outdated : outdatedArchives())
    {
        cases.push_back({"index-outdated-" + outdated.name, [outdated] { indexOutdatedArchive(outdated); }});
        cases.push_back({"api-outdated-" + outdated.name, [outdated] { apiOutdatedArchive(outdated); }});
    }
#ifdef _WIN32
    cases.push_back({"index-no-leak", indexNoLeak});
#endif
    for (const Damaged &damaged : damagedContainers())
    {
        cases.push_back({"index-archive-" + damaged.name, [damaged] { indexDamagedArchive(damaged); }});
        cases.push_back({"cache-archive-" + damaged.name, [damaged] { cacheDamagedArchive(damaged); }});
        cases.push_back({"api-archive-" + damaged.name, [damaged] { apiDamagedArchive(damaged); }});
    }
    for (const Damaged &damaged : damagedReferences())
    {
        cases.push_back({"cache-reference-" + damaged.name, [damaged] { damagedReference(damaged.container); }});
        cases.push_back({"api-reference-" + damaged.name, [damaged] { apiDamagedReference(damaged.container); }});
    }
    return cases;
}

int runCase(const std::string &name)
{
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    for (const Case &c : allCases())
    {
        if (c.name != name)
        {
            continue;
        }
        std::thread([] {
            std::this_thread::sleep_for(kCaseTimeLimit);
            std::printf("  FAIL  time limit reached\n");
            std::fflush(stdout);
            std::_Exit(kExitTimedOut);
        }).detach();
        try
        {
            c.run();
        }
        catch (const std::exception &e)
        {
            check(false, std::string("unexpected exception: ") + e.what());
        }
        std::fflush(stdout);
        // Not a return: the watchdog thread is still asleep.
        std::_Exit(failures == 0 ? 0 : 1);
    }
    std::printf("unknown case %s\n", name.c_str());
    return 2;
}

int runChild(const std::string &self, const std::string &name)
{
    std::string command = "\"" + self + "\" --case " + name;
#ifdef _WIN32
    command = "\"" + command + "\"";  // cmd.exe strips the outer pair
#endif
    return std::system(command.c_str());
}

int runAll(const std::string &self)
{
    std::vector<std::string> failed;
    const std::vector<Case> cases = allCases();
    for (const Case &c : cases)
    {
        std::printf("%s\n", c.name.c_str());
        std::fflush(stdout);
        const int code = runChild(self, c.name);
        if (code != 0)
        {
            const std::string how = code == 1               ? "checks failed"
                                    : code == kExitTimedOut ? "TIMED OUT"
                                                            : "CRASHED, exit " + hex(static_cast<uint32_t>(code));
            std::printf("  case failed: %s\n", how.c_str());
            failed.push_back(c.name + " (" + how + ")");
        }
    }
    std::printf("\n%zu cases, %zu failed\n", cases.size(), failed.size());
    for (const std::string &name : failed)
    {
        std::printf("  %s\n", name.c_str());
    }
    return failed.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--case")
    {
        return runCase(argv[2]);
    }
    return runAll(fs::absolute(argv[0]).string());
}
