#include "core/Index.h"

#include "gzip/decompress.hpp"
#include "network/Js5Archive.h"
#include "network/Js5Compression.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{

bool isZlbContainer(const RSBuffer &buffer)
{
    return buffer.canRead(4) &&
           std::memcmp(buffer.buffer + buffer.readPosition, "ZLB\x01", 4) == 0;
}

// Splits a decompressed multi-file archive that is in the JS5 network layout.
char decodeNetworkLayout(Archive &archive, const RSBuffer &buffer)
{
    try
    {
        const std::vector<uint8_t> payload(buffer.buffer, buffer.buffer + buffer.writePosition);
        const std::vector<int> subIds(archive.fileIds.begin(), archive.fileIds.end());
        js5::unpackNetworkArchive(payload, subIds, archive);
        return 0;
    }
    catch (const std::exception &e)
    {
        std::printf("Archive %d: %s\n", archive.id, e.what());
        return ARCHIVE_BAD_BUFFER;
    }
}

}  // namespace

Index::Index(int id, const std::string &file, FallbackFn fallback)
    : Index(id, std::move(fallback))
{
    // Read-only: an Index never writes, and plain sqlite3_open would create an
    // empty js5-<id>.jcache in the game's cache dir for an index it lacks (e.g.
    // index 67 in a pre-951-1 cache). A missing file now fails the open, which
    // the reads below already treat as "no reference table".
    auto rc = sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    if (rc != SQLITE_OK)
    {
        std::printf("Failed to open %s database: %s\n", file.c_str(), sqlite3_errmsg(db));
    }
    RSBuffer buffer(0);
    readReferenceBlob(buffer);
    if (buffer.size() == 0)
    {
        // sqlite has no reference table for this index — try the live source.
        if (!fallback_ || !loadLiveReference())
        {
            std::printf("No reference table for index %d\n", id);
        }
        return;
    }

    // An index without archives would pass for a cache that lacks this index.
    if (Index::decompress(buffer) != DECOMPRESSION_OK)
    {
        throw std::runtime_error("index " + std::to_string(id) +
                                 ": the reference table is damaged and cannot be decompressed");
    }
    if (decodeReferenceBlob(buffer) != 0)
    {
        throw std::runtime_error("index " + std::to_string(id) +
                                 ": the reference table is damaged and cannot be decoded");
    }
}

// Exists so that the public constructor can delegate to it: once it has returned, the
// destructor runs, and closes the database, even if the public one then throws.
Index::Index(int id, FallbackFn fallback)
    : id(id), fallback_(std::move(fallback))
{
}

// False, with the reason logged and the index left empty, when the live source has no
// usable reference table.
bool Index::loadLiveReference()
{
    try
    {
        auto raw = fallback_(255, id);
        if (!raw || raw->empty())
        {
            return false;
        }
        auto decompressed = js5::decompress(raw->data(), raw->size());
        RSBuffer buffer(reinterpret_cast<char *>(decompressed.data()), decompressed.size());
        if (decodeReferenceBlob(buffer) != 0)
        {
            throw std::runtime_error("the table is damaged and cannot be decoded");
        }
        return true;
    }
    catch (const std::exception &e)
    {
        std::fprintf(stderr, "Live fallback for ref table %d failed: %s\n", id, e.what());
        return false;
    }
}

Index::~Index()
{
    sqlite3_close(db);
}

Archive &Index::archive(int archiveId)
{
    auto &archive = archives[archiveId];
    if (archive.loaded || archive.id == -1)
    {
        return archive;
    }
    archive.isDamaged = false;
    RSBuffer buffer(0);
    char err = readArchiveBlob(archiveId, buffer, archive.storedVersion);
    if (err != 0)
    {
        std::printf("Failed to read archive blob\n");
    }

    if (buffer.size() == 0 && fallback_)
    {
        // sqlite has no blob for this archive — fall back to the live source.
        try
        {
            auto raw = fallback_(id, archiveId);
            if (raw && !raw->empty())
            {
                auto decompressed = js5::decompress(raw->data(), raw->size());
                std::vector<int> subIds(archive.fileIds.begin(), archive.fileIds.end());
                js5::unpackNetworkArchive(decompressed, subIds, archive);
                archive.loaded = true;
                return archive;
            }
        }
        catch (const std::exception &e)
        {
            std::fprintf(stderr,
                         "Live fallback for archive %d.%d failed: %s\n",
                         id, archiveId, e.what());
        }
    }

    const bool isStored = buffer.size() != 0;
    const bool isGameContainer = isStored && buffer.canRead(4) && std::memcmp(buffer.buffer, "ZLB\x01", 4) == 0;
    err = decodeArchiveBlob(archive, buffer, isGameContainer);
    if (err != 0)
    {
        archive.isDamaged = isStored && (err == FAILED_DECOMPRESSION || err == ARCHIVE_BAD_FILE_TABLE);
        std::printf("Failed to decode archive blob\n");
        // Leave loaded=false so a later setFallback + retry can recover.
        return archive;
    }
    archive.loaded = true;
    return archive;
}

namespace
{

// Finalizes a statement even when copying a row out of it throws. One left open would
// keep the database, and its file, open for good.
struct StatementFinalizer
{
    void operator()(sqlite3_stmt *stmt) const { sqlite3_finalize(stmt); }
};

using StatementOwner = std::unique_ptr<sqlite3_stmt, StatementFinalizer>;

}  // namespace

char Index::readReferenceBlob(RSBuffer &buffer)
{
    if (id < 0 || id > 255)
    {
        std::printf("Invalid index id.\n");
        return INDEX_ID_OUT_OF_BOUNDS;
    }

    if (!db)
    {
        std::printf("Database connection is null or not open.\n");
        return SQL_DATABASE_NOT_OPEN;
    }

    if (sqlite3_errcode(db) == SQLITE_MISUSE)
    {
        std::printf("Database connection is closed or invalid.\n");
        return SQL_DATABASE_IS_CLOSED;
    }

    if (sqlite3_db_readonly(db, nullptr) == -1)
    {
        std::printf("Database handle is invalid or not writable.\n");
        return SQL_DATABASE_NOT_READABLE;
    }

    sqlite3_stmt *stmt;
    const char *sql = "SELECT key, data FROM cache_index";

    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
    {
        std::printf("Failed to prepare statement: %s\n", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return SQL_STATEMENT_FAILURE;
    }

    const StatementOwner owner(stmt);
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        sqlite3_column_int(stmt, 0);
        const void *blob_data = sqlite3_column_blob(stmt, 1);
        int blob_size = sqlite3_column_bytes(stmt, 1);
        buffer.writeFully((char *) blob_data, blob_size);
    }
    return INDEX_OK;
}

char Index::readArchiveBlob(int archiveId, RSBuffer &buffer, std::optional<int> &outStoredVersion)
{
    outStoredVersion.reset();
    if (!db)
    {
        std::printf("Database connection is null or not open.\n");
        return SQL_DATABASE_NOT_OPEN;
    }

    if (sqlite3_errcode(db) == SQLITE_MISUSE)
    {
        std::printf("Database connection is closed or invalid.\n");
        return SQL_DATABASE_IS_CLOSED;
    }

    if (sqlite3_db_readonly(db, nullptr) == -1)
    {
        std::printf("Database handle is invalid or not writable.\n");
        return SQL_DATABASE_NOT_READABLE;
    }

    // The game's caches have a version column, the mirror tool's do not. Only
    // SQLITE_ERROR means "no such column"; on a busy database keep asking for it,
    // so that a running update cannot pass for a cache without versions.
    const bool hasVersion = sqlite3_table_column_metadata(db, nullptr, "cache", "version", nullptr, nullptr,
                                                          nullptr, nullptr, nullptr) != SQLITE_ERROR;
    sqlite3_stmt *stmt;
    const char *sql = hasVersion ? "SELECT key, data, version FROM cache WHERE key = ?"
                                 : "SELECT key, data FROM cache WHERE key = ?";

    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK)
    {
        std::printf("Failed to prepare statement: %s\n", sqlite3_errmsg(db));
        return SQL_STATEMENT_FAILURE;
    }

    const StatementOwner owner(stmt);
    rc = sqlite3_bind_int(stmt, 1, archiveId);
    if (rc != SQLITE_OK)
    {
        std::printf("Failed to bind parameter: %s\n", sqlite3_errmsg(db));
        return SQL_BIND_FAILURE;
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        int key = sqlite3_column_int(stmt, 0);
        const void *blob_data = sqlite3_column_blob(stmt, 1);
        int blob_size = sqlite3_column_bytes(stmt, 1);

        if (blob_data && blob_size > 0)
        {
            buffer.writeFully((char *) blob_data, blob_size);
            if (hasVersion && sqlite3_column_type(stmt, 2) != SQLITE_NULL)
            {
                outStoredVersion = sqlite3_column_int(stmt, 2);
            }
        }
        else
        {
            std::printf("No blob data found for key %d.\n", key);
        }
    }

    if (rc != SQLITE_DONE)
    {
        std::printf("Failed to execute statement: %s\n", sqlite3_errmsg(db));
        return SQL_EXECUTION_FAILURE;
    }
    return 0;
}

namespace
{

// One count, id or id delta of a reference table. Never negative.
int readTableInt(RSBuffer &buffer, int format)
{
    return format >= 7 ? buffer.readSmartInt() : buffer.readUnsignedShort();
}

// Ids are stored as the difference to the id before them, which cannot be negative, so
// a list is always in ascending order. A difference of 0 would list the same id twice;
// a table has one record per id, so it is refused like an id beyond the int range.
bool readTableIds(RSBuffer &buffer, int format, size_t count, std::vector<int> &outIds)
{
    outIds.clear();
    outIds.reserve(count);
    int64_t next = 0;
    for (size_t i = 0; i < count; i++)
    {
        const int delta = readTableInt(buffer, format);
        next += delta;
        if ((delta == 0 && i != 0) || next > std::numeric_limits<int>::max())
        {
            return false;
        }
        outIds.push_back(static_cast<int>(next));
    }
    return true;
}

// The fixed-size fields of every archive, stored field by field.
void readArchiveFields(RSBuffer &buffer, int mask, const std::vector<Archive *> &archives)
{
    const auto readAll = [&](int Archive::*field)
    {
        for (Archive *archive : archives)
        {
            archive->*field = buffer.readInt();
        }
    };
    if ((mask & 0x1) != 0)
    {
        readAll(&Archive::nameHash);
    }
    readAll(&Archive::crc);
    if ((mask & 0x8) != 0)
    {
        readAll(&Archive::hash);
    }
    if ((mask & 0x2) != 0)
    {
        for (Archive *archive : archives)
        {
            // Always fits: the caller checked the archive count against the table's size.
            buffer.read(archive->whirlpool, sizeof(archive->whirlpool));
        }
    }
    if ((mask & 0x4) != 0)
    {
        for (Archive *archive : archives)
        {
            archive->compressedSize = buffer.readInt();
            archive->uncompressedSize = buffer.readInt();
        }
    }
    readAll(&Archive::version);
}

// The file ids of every archive, and their name hashes. False when the table lists
// more files than it has room for, or a wrong id.
bool readTableFiles(RSBuffer &buffer, int format, bool hasNames, const std::vector<Archive *> &archives)
{
    std::vector<size_t> counts;
    counts.reserve(archives.size());
    uint64_t total = 0;
    for (size_t i = 0; i < archives.size(); i++)
    {
        counts.push_back(static_cast<size_t>(readTableInt(buffer, format)));
        total += counts.back();
    }
    const size_t minFileSize = hasNames ? 6 : 2;
    if (total > buffer.remaining() / minFileSize)
    {
        return false;
    }

    std::vector<std::vector<int>> fileIds(archives.size());
    for (size_t i = 0; i < archives.size(); i++)
    {
        if (!readTableIds(buffer, format, counts[i], fileIds[i]))
        {
            return false;
        }
        for (int fileId : fileIds[i])
        {
            archives[i]->makeFile(fileId);
        }
    }
    if (hasNames)
    {
        for (size_t i = 0; i < archives.size(); i++)
        {
            for (int fileId : fileIds[i])
            {
                archives[i]->file(fileId).name = buffer.readInt();
            }
        }
    }
    return true;
}

}  // namespace

// Fills the index only when the whole table is good.
char Index::decodeReferenceBlob(RSBuffer &buffer)
{
    const int format = buffer.readUnsignedByte();
    if (format < 5 || format > 7)
    {
        std::printf("Invalid Format %d\n", format);
        return REFERENCE_BAD_TABLE;
    }
    const int tableVersion = format >= 6 ? buffer.readInt() : 0;
    const int tableMask = buffer.readUnsignedByte();
    const bool hasNames = (tableMask & 0x1) != 0;
    const bool hasWhirlpools = (tableMask & 0x2) != 0;
    const bool hasSizes = (tableMask & 0x4) != 0;
    const bool hasHashes = (tableMask & 0x8) != 0;

    // An archive takes at least an id, a crc, a version and a file count.
    const size_t minArchiveSize = size_t{2 + 4 + 4 + 2} + (hasNames ? 4 : 0) + (hasHashes ? 4 : 0) +
                                  (hasWhirlpools ? 64 : 0) + (hasSizes ? 8 : 0);
    const auto archiveCount = static_cast<size_t>(readTableInt(buffer, format));
    std::vector<int> ids;
    if (archiveCount > buffer.remaining() / minArchiveSize || !readTableIds(buffer, format, archiveCount, ids))
    {
        std::printf("Reference table: bad archive list\n");
        return REFERENCE_BAD_TABLE;
    }

    std::map<int, Archive> decoded;
    std::vector<Archive *> listed;
    listed.reserve(ids.size());
    for (int archiveId : ids)
    {
        listed.push_back(&decoded.emplace(archiveId, Archive(archiveId)).first->second);
    }
    readArchiveFields(buffer, tableMask, listed);
    if (!readTableFiles(buffer, format, hasNames, listed) || buffer.hasOverrun)
    {
        std::printf("Reference table: bad file lists\n");
        return REFERENCE_BAD_TABLE;
    }
    version = tableVersion;
    hasVersion = format >= 6;
    mask = tableMask;
    archiveIds = std::move(ids);
    archives = std::move(decoded);
    return 0;
}

char Index::decompress(RSBuffer &buffer)
{
    if (buffer.remaining() >= 4)
    {
        unsigned char z = buffer.readUnsignedByte();
        unsigned char l = buffer.readUnsignedByte();
        unsigned char b = buffer.readUnsignedByte();
        unsigned char level = buffer.readUnsignedByte();
        if (z == 'Z' && l == 'L' && b == 'B' && level == 0x1)
        {
            auto uncompressed_size = buffer.readInt();
            auto compressed_size = buffer.remaining();
            if (compressed_size == 0)
            {
                // gzip::decompress never returns on empty input.
                std::printf("ZLB decompress failed: no compressed data\n");
                return FAILED_DECOMPRESSION;
            }
            try
            {
                auto uncompressed = gzip::decompress(buffer.buffer + buffer.readPosition, compressed_size);
                if (static_cast<size_t>(uncompressed_size) != uncompressed.size())
                {
                    std::printf("Uncompressed size mismatch\n");
                    return FAILED_DECOMPRESSION;
                }
                buffer.writeFully(uncompressed.data(), uncompressed.size());
                return DECOMPRESSION_OK;
            }
            catch (const std::bad_alloc &)
            {
                throw;  // says nothing about the data
            }
            catch (const std::exception &e)
            {
                std::printf("ZLB decompress failed: %s\n", e.what());
                return FAILED_DECOMPRESSION;
            }
        }
        else
        {
            // Not the ZLB container — this is a standard JS5 compression
            // container ([type][compressedSize:4][...]). The byte we read as
            // `z` is the JS5 compression type. Hand the full raw blob to
            // js5::decompress, which handles types 0/1/2/3 (incl. LZMA, used by
            // index 47 models). Replace the buffer with the decoded payload so
            // decodeArchiveBlob reads the file offset table from it.
            try
            {
                auto decompressed = js5::decompress(
                    reinterpret_cast<const uint8_t *>(buffer.buffer),
                    buffer.writePosition);
                buffer.writeFully(reinterpret_cast<char *>(decompressed.data()),
                                  decompressed.size());
                return DECOMPRESSION_OK;
            }
            catch (const std::bad_alloc &)
            {
                throw;  // says nothing about the data
            }
            catch (const std::exception &e)
            {
                std::printf("JS5 decompress failed: %s\n", e.what());
                return FAILED_DECOMPRESSION;
            }
        }
    }
    return FAILED_DECOMPRESSION;
}

namespace
{

// Where each file an archive holds starts, and where the last one ends.
using FileBounds = std::vector<size_t>;

// The archive's own file table: byte 1, then the bounds as 4-byte offsets, the last one
// being the size of the data. Empty when the data does not start with an intact one.
FileBounds readFileTable(const RSBuffer &data)
{
    RSBuffer reader(data.buffer, data.size());
    if (reader.readUnsignedByte() != 1)
    {
        return {};
    }
    const auto readOffset = [&reader] { return static_cast<size_t>(static_cast<uint32_t>(reader.readInt())); };
    // The first file starts where the table ends, which tells how long the table is.
    const size_t tableEnd = readOffset();
    if (tableEnd < 9 || tableEnd % 4 != 1 || tableEnd > data.size())
    {
        return {};
    }
    FileBounds bounds{tableEnd};
    bounds.reserve((tableEnd - 1) / 4);
    while (reader.readPosition < tableEnd)
    {
        const size_t offset = readOffset();
        if (offset < bounds.back())
        {
            return {};
        }
        bounds.push_back(offset);
    }
    return bounds.back() == data.size() ? bounds : FileBounds{};
}

// Hands the held files to the listed ids in order. While the game updates a cache, an
// archive can still be older than the reference table and hold another number of files:
// a listed file that it does not hold gets no bytes, and files past the listed ones are
// dropped.
void keepListedFiles(Archive &archive, const RSBuffer &data, const FileBounds &bounds)
{
    const size_t held = bounds.size() - 1;
    size_t position = 0;
    for (int fileId : archive.fileIds)
    {
        archive.files[fileId].fileOffset = static_cast<int>(bounds[std::min(position, held)]);
        position++;
    }
    archive.data.writeFully(data.buffer, bounds[std::min(position, held)]);
}

}  // namespace

char Index::decodeArchiveBlob(Archive &archive, RSBuffer &buffer, bool isGameContainer)
{
    // The container decides the layout of a multi-file archive. The game re-packs
    // each one as ZLB with an offset table in front; a JS5 container, as the mirror
    // tool stores it, still holds the network layout. The payload cannot tell them
    // apart: network file data may also start with byte 1. Look before decompress()
    // replaces the container.
    const bool isZlb = isZlbContainer(buffer);
    auto err = Index::decompress(buffer);
    if (err != DECOMPRESSION_OK)
    {
        return err;
    }
    if (!isZlb && archive.fileIds.size() > 1)
    {
        return decodeNetworkLayout(archive, buffer);
    }
    if (archive.fileIds.size() == 1)
    {
        // Stored without a file table, unless the archive held more files back then.
        const FileBounds table = isGameContainer ? readFileTable(buffer) : FileBounds{};
        keepListedFiles(archive, buffer, table.size() > 2 ? table : FileBounds{0, buffer.size()});
        return 0;
    }
    FileBounds bounds = readFileTable(buffer);
    if (bounds.empty())
    {
        // One without a table held a single file back then. A table starts with 1; a
        // changed byte does not explain another start, the container has a checksum.
        const bool isSingleFile = isGameContainer && buffer.size() != 0 && buffer.buffer[0] != 1;
        if (!isSingleFile && !archive.fileIds.empty())
        {
            return ARCHIVE_BAD_FILE_TABLE;
        }
        bounds = {0, buffer.size()};
    }
    keepListedFiles(archive, buffer, bounds);
    return 0;
}
