#pragma once

#include "core/Archive.h"
#include "core/RSBuffer.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

#define INDEX_OK 0
#define SQL_STATEMENT_FAILURE 1
#define SQL_DATABASE_NOT_OPEN 2
#define INDEX_ID_OUT_OF_BOUNDS 3
#define SQL_DATABASE_NOT_READABLE 4
#define SQL_DATABASE_IS_CLOSED 5
#define DECOMPRESSION_OK 6
#define SQL_BIND_FAILURE 7
#define SQL_EXECUTION_FAILURE 8
#define ARCHIVE_BAD_BUFFER 9
#define FAILED_DECOMPRESSION 10
#define ARCHIVE_BAD_FILE_TABLE 11
#define REFERENCE_BAD_TABLE 12

class Index
{
    sqlite3 *db{};
    int mask{};
public:
    // Fallback resolver invoked when the local sqlite cache has no blob for
    // (indexId, archiveId). Returns the JS5 *network*-format compressed bytes
    // for that group (1-byte type + 4-byte size + ...) or std::nullopt to give
    // up. For reference-table fallback the indexId is 255 and archiveId is the
    // major to fetch.
    using FallbackFn =
        std::function<std::optional<std::vector<uint8_t>>(int /*indexId*/, int /*archiveId*/)>;

    int id;
    int version{};
    bool hasVersion{};  // false: no table was read, or it is format 5, which has no version
    std::vector<int> archiveIds;
    std::map<int, Archive> archives;

    // Throws std::runtime_error when the stored reference table is damaged, and
    // std::bad_alloc. A cache without one gives an index with no archives.
    explicit Index(int id, const std::string &file, FallbackFn fallback = {});

    ~Index();

    Index(const Index &) = delete;
    Index &operator=(const Index &) = delete;

    // Damaged data leaves the archive not loaded with isDamaged set, and the next
    // call reads it again. RSCache::archive turns that into an exception.
    // std::bad_alloc is thrown as it is and says nothing about the data.
    Archive &archive(int archiveId);

    // Lets RSCache install/replace the fallback after construction (e.g. when
    // enableLiveFallback is called on a cache that already has loaded indices).
    void setFallback(FallbackFn fallback) { fallback_ = std::move(fallback); }

private:
    FallbackFn fallback_;

    Index(int id, FallbackFn fallback);

    bool loadLiveReference();

    char readReferenceBlob(RSBuffer &buffer);

    char decodeReferenceBlob(RSBuffer &buffer);

    char readArchiveBlob(int archiveId, RSBuffer &buffer, std::optional<int> &outStoredVersion);

    static char decodeArchiveBlob(Archive &archive, RSBuffer &buffer, bool isGameContainer);

    static char decompress(RSBuffer &buffer);
};
