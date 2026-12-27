// Running out of memory is not damage: RSBuffer and Index, with every single allocation
// failing once. Compiles the library sources in, instead of linking the library, so that
// the operator new below is the one they use. No game cache, no network.
//
// Exit codes: 0 all checks passed, 1 a check failed, 77 not run: a debug build. There the
// containers of MSVC's library allocate where they must not throw, so that a failing
// allocation ends the process.

#include "core/Index.h"
#include "core/RSBuffer.h"
#include "gzip/compress.hpp"

#include <bzlib.h>
#include <lzma.h>
#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{

long long liveBlocks = 0;
long long allocationsLeft = -1;  // -1: never fail; 0: the next one fails
bool hasFailed = false;

void *allocate(std::size_t size)
{
    if (allocationsLeft == 0)
    {
        allocationsLeft = -1;
        hasFailed = true;
        throw std::bad_alloc();
    }
    if (allocationsLeft > 0)
    {
        allocationsLeft--;
    }
    void *block = std::malloc(size != 0 ? size : 1);
    if (block == nullptr)
    {
        throw std::bad_alloc();
    }
    liveBlocks++;
    return block;
}

void release(void *block) noexcept
{
    if (block != nullptr)
    {
        liveBlocks--;
        std::free(block);
    }
}

}  // namespace

void *operator new(std::size_t size) { return allocate(size); }
void *operator new[](std::size_t size) { return allocate(size); }
void operator delete(void *block) noexcept { release(block); }
void operator delete[](void *block) noexcept { release(block); }
void operator delete(void *block, std::size_t) noexcept { release(block); }
void operator delete[](void *block, std::size_t) noexcept { release(block); }

namespace
{

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

int failures = 0;

void check(bool isOk, const std::string &what)
{
    std::fprintf(stderr, "  %s  %s\n", isOk ? "ok  " : "FAIL", what.c_str());
    if (!isOk)
    {
        failures++;
    }
}

// Makes allocation number `index` from here on fail, once, until the end of the scope.
class FailingAllocation
{
public:
    explicit FailingAllocation(long long index)
    {
        hasFailed = false;
        allocationsLeft = index;
    }
    ~FailingAllocation() { allocationsLeft = -1; }
    FailingAllocation(const FailingAllocation &) = delete;
    FailingAllocation &operator=(const FailingAllocation &) = delete;
};

// --- containers -------------------------------------------------------------

void putU16(Bytes &out, int value)
{
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void putU32(Bytes &out, size_t value)
{
    putU16(out, static_cast<int>(value >> 16));
    putU16(out, static_cast<int>(value & 0xFFFF));
}

void append(Bytes &out, const Bytes &more)
{
    out.insert(out.end(), more.begin(), more.end());
}

Bytes zlbContainer(const Bytes &data)
{
    const std::string packed = gzip::compress(reinterpret_cast<const char *>(data.data()), data.size());
    Bytes out{'Z', 'L', 'B', 1};
    putU32(out, data.size());
    out.insert(out.end(), packed.begin(), packed.end());
    return out;
}

Bytes js5Container(uint8_t type, const Bytes &data)
{
    Bytes payload = data;
    if (type == 1)
    {
        Bytes source = data;
        Bytes packed(data.size() * 2 + 1000);
        unsigned int size = static_cast<unsigned int>(packed.size());
        if (BZ2_bzBuffToBuffCompress(reinterpret_cast<char *>(packed.data()), &size,
                                     reinterpret_cast<char *>(source.data()),
                                     static_cast<unsigned int>(source.size()), 8, 0, 0) != BZ_OK)
        {
            throw std::runtime_error("test setup: bzip2 compress failed");
        }
        payload.assign(packed.begin() + 4, packed.begin() + size);
    }
    else if (type == 2)
    {
        const std::string packed = gzip::compress(reinterpret_cast<const char *>(data.data()), data.size());
        payload.assign(packed.begin(), packed.end());
    }
    else if (type == 3)
    {
        lzma_options_lzma options{};
        lzma_lzma_preset(&options, 1);
        const lzma_filter filters[2] = {{LZMA_FILTER_LZMA1, &options}, {LZMA_VLI_UNKNOWN, nullptr}};
        payload.assign(data.size() * 2 + 1000, 0);
        size_t size = 5;
        if (lzma_properties_encode(&filters[0], payload.data()) != LZMA_OK ||
            lzma_raw_buffer_encode(filters, nullptr, data.data(), data.size(), payload.data(), &size,
                                   payload.size()) != LZMA_OK)
        {
            throw std::runtime_error("test setup: lzma encode failed");
        }
        payload.resize(size);
    }
    Bytes out{type};
    putU32(out, payload.size());
    if (type != 0)
    {
        putU32(out, data.size());
    }
    append(out, payload);
    return out;
}

// Format 6: archive 0 with one file, archive 1 with three.
Bytes referenceTable()
{
    Bytes out{6};
    putU32(out, 7);
    out.push_back(0);
    for (int value : {2, 0, 1})
    {
        putU16(out, value);  // archive count, id deltas
    }
    for (int i = 0; i < 4; i++)
    {
        putU32(out, 0);  // crcs, versions
    }
    for (int value : {1, 3, 0, 0, 1, 1})
    {
        putU16(out, value);  // file counts, file id deltas
    }
    return out;
}

const Bytes kSingleFile(3000, 0x5A);

// Byte 1, the offsets of files of 2, 0 and 3 bytes and of the end, then the files.
Bytes threeFiles()
{
    Bytes out{1};
    for (size_t offset : {17, 19, 19, 22})
    {
        putU32(out, offset);
    }
    append(out, {1, 2, 3, 4, 5});
    return out;
}

class TempIndex
{
    fs::path path;

    void run(const std::string &sql, const Bytes *blob = nullptr)
    {
        sqlite3 *db = nullptr;
        sqlite3_stmt *stmt = nullptr;
        bool isOk = sqlite3_open(path.string().c_str(), &db) == SQLITE_OK &&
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
    template <typename Pack>
    explicit TempIndex(Pack &&pack)
        : path(fs::temp_directory_path() /
               ("nxtcache-low-memory-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".jcache"))
    {
        run("CREATE TABLE cache(KEY INTEGER PRIMARY KEY, DATA BLOB)");
        run("CREATE TABLE cache_index(KEY INTEGER PRIMARY KEY, DATA BLOB)");
        const Bytes table = pack(referenceTable());
        const Bytes single = pack(kSingleFile);
        const Bytes multi = zlbContainer(threeFiles());
        run("INSERT INTO cache_index VALUES(1, ?)", &table);
        run("INSERT INTO cache VALUES(0, ?)", &single);
        run("INSERT INTO cache VALUES(1, ?)", &multi);
    }

    ~TempIndex()
    {
        std::error_code ignored;
        fs::remove(path, ignored);
    }

    TempIndex(const TempIndex &) = delete;
    TempIndex &operator=(const TempIndex &) = delete;

    std::string file() const { return path.string(); }

    // Windows refuses to rename a file that a leaked database handle still holds.
    bool isClosed() const
    {
        const fs::path moved = path.string() + ".moved";
        std::error_code ec;
        fs::rename(path, moved, ec);
        if (ec)
        {
            return false;
        }
        fs::rename(moved, path);
        return true;
    }
};

Bytes readAll(Archive &archive, int fileId)
{
    const RSBuffer buffer = archive.readFile(fileId);
    if (buffer.buffer == nullptr)
    {
        return {};
    }
    return Bytes(buffer.buffer, buffer.buffer + buffer.writePosition);
}

bool isContentRight(Index &index, int archiveId)
{
    Archive &archive = index.archive(archiveId);
    if (!archive.loaded || archive.isDamaged)
    {
        return false;
    }
    return archiveId == 0 ? readAll(archive, 0) == kSingleFile
                          : readAll(archive, 0) == Bytes{1, 2} && readAll(archive, 1).empty() &&
                                readAll(archive, 2) == Bytes{3, 4, 5};
}

// --- tests ------------------------------------------------------------------

void testBuffer()
{
    std::fprintf(stderr, "RSBuffer::writeFully\n");
    char first[] = "first";
    char second[] = "a second, longer text";
    {
        RSBuffer buffer(0);
        buffer.writeFully(first, 5);
        buffer.readByte();
        bool isThrown = false;
        {
            const FailingAllocation failing(0);
            try
            {
                buffer.writeFully(second, sizeof(second));
            }
            catch (const std::bad_alloc &)
            {
                isThrown = true;
            }
        }
        check(isThrown, "a failed allocation is thrown");
        check(buffer.capacity == 5 && buffer.size() == 5 && buffer.readPosition == 1 &&
                  std::memcmp(buffer.buffer, first, 5) == 0,
              "and the old content stays");
        buffer.writeFully(second, sizeof(second));
        check(std::memcmp(buffer.buffer, second, sizeof(second)) == 0, "a later write works");
        buffer.writeFully(buffer.buffer + 2, 6);
        check(buffer.size() == 6 && std::memcmp(buffer.buffer, "second", 6) == 0,
              "a source inside the old content works");
    }
}

// Fails allocation 0, 1, 2, ... until one read needs no more than that.
void testArchive(const TempIndex &cache, int archiveId, const std::string &what)
{
    const long long blocksBefore = liveBlocks;
    int failed = 0;
    int wrong = 0;
    int notRetried = 0;
    for (bool isDone = false; !isDone;)
    {
        Index index(17, cache.file());
        bool isThrown = false;
        {
            const FailingAllocation failing(failed);
            try
            {
                index.archive(archiveId);
            }
            catch (const std::bad_alloc &)
            {
                isThrown = true;
            }
        }
        isDone = !hasFailed;
        Archive &archive = index.archives.at(archiveId);
        const bool isRight = isDone ? archive.loaded : isThrown && !archive.loaded && !archive.isDamaged;
        wrong += !isRight;
        notRetried += !isContentRight(index, archiveId);
        failed += !isDone;
    }
    // Before check(), whose text is an allocation too.
    const bool isBalanced = liveBlocks == blocksBefore;
    check(failed > 0 && wrong == 0, what + ": each of " + std::to_string(failed) +
                                        " failed allocations is thrown and not taken for damage (" +
                                        std::to_string(wrong) + " wrong)");
    check(notRetried == 0, what + ": the next read on the same index works");
    check(cache.isClosed(), what + ": the cache file is not left open");
    check(isBalanced, what + ": nothing leaks");
}

void testConstructor(const TempIndex &cache, const std::string &what)
{
    const std::string file = cache.file();
    const long long blocksBefore = liveBlocks;
    int failed = 0;
    int wrong = 0;
    for (bool isDone = false; !isDone;)
    {
        std::optional<Index> index;
        bool isThrown = false;
        {
            const FailingAllocation failing(failed);
            try
            {
                index.emplace(17, file);
            }
            catch (const std::bad_alloc &)
            {
                isThrown = true;
            }
            catch (const std::exception &)
            {
                // Any other error blames the data, and counts as wrong below.
            }
        }
        isDone = !hasFailed;
        wrong += isDone ? !(index && index->archiveIds == std::vector<int>{0, 1}) : !isThrown;
        failed += !isDone;
    }
    const bool isBalanced = liveBlocks == blocksBefore;
    check(failed > 0 && wrong == 0, what + ": each of " + std::to_string(failed) +
                                        " failed allocations is thrown (" + std::to_string(wrong) + " wrong)");
    check(cache.isClosed(), what + ": the cache file is not left open");
    check(isBalanced, what + ": nothing leaks");
}

template <typename Pack>
void testContainer(const std::string &name, Pack &&pack)
{
    std::fprintf(stderr, "%s\n", name.c_str());
    const TempIndex cache(pack);
    testConstructor(cache, "reference table");
    testArchive(cache, 0, "single-file archive");
    testArchive(cache, 1, "three-file archive");
}

}  // namespace

int main()
{
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
    std::fprintf(stderr, "SKIPPED: needs a build without iterator debugging\n");
    return 77;
#endif
    // Index reports through stdout. The first line also makes the C library allocate its
    // buffer now, outside the checks.
    std::printf("low memory test\n");
    testBuffer();
    testContainer("game format", zlbContainer);
    for (int type = 0; type <= 3; type++)
    {
        testContainer("js5 type " + std::to_string(type),
                      [type](const Bytes &data) { return js5Container(static_cast<uint8_t>(type), data); });
    }
    std::fprintf(stderr, "%d failed\n", failures);
    return failures == 0 ? 0 : 1;
}
