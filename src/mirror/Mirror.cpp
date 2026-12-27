#include "mirror/Mirror.h"

#include "network/Js5Compression.h"
#include "network/Js5Index.h"
#include "network/Js5Socket.h"

#include <sqlite3.h>
#include <zlib.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int kJs5Master = 255;          // master/checksum table lives at (255,255)
constexpr int kMaxRetries = 5;           // getFile attempts before a file is abandoned
constexpr int kCommitBatch = 500;        // archive inserts per BEGIN/COMMIT window
constexpr int kProgressEvery = 250;      // log progress every N processed archives
constexpr int kMaxUnreachable = 20;      // archives in a row without a connection before the run stops

// --- sqlite helpers ---------------------------------------------------------

[[noreturn]] void throwSqlite(sqlite3 *db, const std::string &what)
{
    throw std::runtime_error(what + ": " + (db ? sqlite3_errmsg(db) : "out of memory"));
}

struct DbCloser
{
    void operator()(sqlite3 *db) const { sqlite3_close(db); }
};

struct StatementFinalizer
{
    void operator()(sqlite3_stmt *stmt) const { sqlite3_finalize(stmt); }
};

// Closing a database rolls back a transaction that is still open.
using DbOwner = std::unique_ptr<sqlite3, DbCloser>;
using StatementOwner = std::unique_ptr<sqlite3_stmt, StatementFinalizer>;

// `extraFlags` is SQLITE_OPEN_CREATE, or 0 for a file that must exist. Never read-only:
// that could not read a file whose last run was killed while it wrote.
DbOwner openDb(const std::filesystem::path &path, int extraFlags)
{
    sqlite3 *raw = nullptr;
    const int rc = sqlite3_open_v2(path.string().c_str(), &raw, SQLITE_OPEN_READWRITE | extraFlags, nullptr);
    DbOwner db(raw);
    if (rc != SQLITE_OK)
    {
        throw std::runtime_error("cannot open " + path.string() + ": " +
                                 (raw ? sqlite3_errmsg(raw) : "out of memory"));
    }
    return db;
}

StatementOwner prepare(sqlite3 *db, const std::string &sql)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        throwSqlite(db, "prepare " + sql);
    }
    return StatementOwner(stmt);
}

// True on a row, false at the end, throws on anything else.
bool stepRow(sqlite3 *db, const StatementOwner &stmt)
{
    const int rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
    {
        throwSqlite(db, sqlite3_sql(stmt.get()));
    }
    return rc == SQLITE_ROW;
}

void execSql(sqlite3 *db, const char *sql)
{
    char *err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK)
    {
        std::string msg = err ? err : "unknown error";
        sqlite3_free(err);
        throw std::runtime_error("sqlite exec failed (" + std::string(sql) + "): " + msg);
    }
}

void ensureSchema(sqlite3 *db)
{
    execSql(db, "CREATE TABLE IF NOT EXISTS cache (key INTEGER PRIMARY KEY, data BLOB)");
    execSql(db, "CREATE TABLE IF NOT EXISTS cache_index (key INTEGER PRIMARY KEY, data BLOB)");
    // Default rollback journal (crash-safe) with relaxed fsync for throughput.
    execSql(db, "PRAGMA synchronous=NORMAL");
}

// The reference table stored under `key`, empty if there is none.
std::vector<uint8_t> readRefTable(sqlite3 *db, int key)
{
    const StatementOwner stmt = prepare(db, "SELECT data FROM cache_index WHERE key = ?");
    sqlite3_bind_int(stmt.get(), 1, key);
    if (!stepRow(db, stmt))
    {
        return {};
    }
    const auto *data = static_cast<const uint8_t *>(sqlite3_column_blob(stmt.get(), 0));
    return std::vector<uint8_t>(data, data + sqlite3_column_bytes(stmt.get(), 0));
}

// Stores the raw container bytes verbatim under `key`, in place of any older ones.
void storeBlob(sqlite3 *db, const char *table, int key, const std::vector<uint8_t> &data)
{
    const StatementOwner stmt =
        prepare(db, std::string("INSERT OR REPLACE INTO ") + table + " (key, data) VALUES (?, ?)");
    sqlite3_bind_int(stmt.get(), 1, key);
    sqlite3_bind_blob(stmt.get(), 2, data.data(), static_cast<int>(data.size()), SQLITE_STATIC);
    stepRow(db, stmt);
}

// --- target guard -----------------------------------------------------------

// The columns of `table` in lower case and separated by commas, empty if there is no such table.
std::string columnsOf(sqlite3 *db, const std::string &table)
{
    const StatementOwner stmt =
        prepare(db, "SELECT lower(group_concat(name, ',')) FROM pragma_table_info('" + table + "')");
    stepRow(db, stmt);
    const unsigned char *text = sqlite3_column_text(stmt.get(), 0);
    return text ? reinterpret_cast<const char *>(text) : "";
}

// A run removes archives that do not match the server's reference table. The game keeps
// its own cache in files of the same names, but re-packed, so that none would match. Its
// tables also have a VERSION and a CRC column: refuse the folder if any js5 file in it
// has other columns than ours.
void refuseForeignCache(const std::filesystem::path &outDir)
{
    for (const auto &entry : std::filesystem::directory_iterator(outDir))
    {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("js5-") || !name.ends_with(".jcache"))
        {
            continue;
        }
        const DbOwner db = openDb(entry.path(), 0);
        for (const char *table : {"cache", "cache_index"})
        {
            const std::string columns = columnsOf(db.get(), table);
            if (!columns.empty() && columns != "key,data")
            {
                throw std::runtime_error("refusing to write to " + outDir.string() + ": " + name +
                                         " was not made by this tool (table " + table + " has the columns " +
                                         columns + "). It looks like the game's own cache. Nothing was changed; "
                                         "choose another output directory");
            }
        }
    }
}

// --- network helpers --------------------------------------------------------

struct Connection
{
    const js5::ServerConfig &config;
    int reconnectDelayMs;
    std::unique_ptr<js5::Js5Socket> socket;  // null after a failure, until the next attempt
    int unreachableInARow = 0;               // archives given up because no attempt got a connection
};

// No attempt to fetch a file got as far as a connection, so it says nothing about the file.
struct ServerUnreachable : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

// Fetches the raw JS5 container for (major, minor), reconnecting and retrying on
// any failure (network hiccup, peer reset). On the final attempt the error is
// rethrown, as ServerUnreachable if there was no connection in any attempt. The
// socket is recreated lazily inside the try so a failed reconnect is itself retried
// within the same budget.
std::vector<uint8_t> getFileWithRetry(Connection &connection, int major, int minor)
{
    bool hasConnected = false;
    for (int attempt = 0; attempt <= kMaxRetries; attempt++)
    {
        try
        {
            if (!connection.socket)
            {
                connection.socket = std::make_unique<js5::Js5Socket>(connection.config);
            }
            hasConnected = true;
            return connection.socket->getFile(major, minor);
        }
        catch (const std::exception &e)
        {
            connection.socket.reset();
            if (attempt >= kMaxRetries && !hasConnected)
            {
                throw ServerUnreachable(e.what());
            }
            if (attempt >= kMaxRetries)
            {
                throw;
            }
            std::cerr << "  getFile(" << major << "," << minor << ") failed (" << e.what()
                      << "); reconnecting " << (attempt + 1) << "/" << kMaxRetries << "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(connection.reconnectDelayMs));
        }
    }
    throw std::runtime_error("getFileWithRetry: retries exhausted");
}

// --- what the tables say ----------------------------------------------------

// A reference table holds the CRC-32 of each archive's container, and the master table
// that of each reference table's container, both exactly as the server sends them.
uint32_t containerCrc(const void *data, size_t size)
{
    return static_cast<uint32_t>(crc32(0, static_cast<const Bytef *>(data), static_cast<uInt>(size)));
}

bool isCurrent(const js5::Js5Index &index, int archiveId, const void *data, size_t size)
{
    const auto it = index.archives.find(archiveId);
    return it != index.archives.end() && containerCrc(data, size) == static_cast<uint32_t>(it->second.crc);
}

// The master/checksum table (255,255): one byte with the number of content indices, then
// 80 bytes for each of them, which start with the CRC of its reference table.
struct MasterTable
{
    std::vector<uint8_t> raw;
    std::vector<uint8_t> bytes;

    explicit MasterTable(std::vector<uint8_t> container)
        : raw(std::move(container)), bytes(js5::decompress(raw.data(), raw.size()))
    {
        if (bytes.empty())
        {
            throw std::runtime_error("master index decompressed to zero bytes");
        }
    }

    [[nodiscard]] int indexCount() const { return bytes[0]; }

    // Empty for an index without a reference table.
    [[nodiscard]] std::optional<uint32_t> refTableCrc(int indexId) const
    {
        const size_t at = 1 + static_cast<size_t>(indexId) * 80;
        if (indexId >= indexCount() || at + 4 > bytes.size())
        {
            return std::nullopt;
        }
        const uint32_t crc = static_cast<uint32_t>(bytes[at]) << 24 | static_cast<uint32_t>(bytes[at + 1]) << 16 |
                             static_cast<uint32_t>(bytes[at + 2]) << 8 | static_cast<uint32_t>(bytes[at + 3]);
        return crc != 0 ? std::optional(crc) : std::nullopt;
    }
};

// --- mirror steps -----------------------------------------------------------

std::filesystem::path indexPath(const std::filesystem::path &outDir, int indexId)
{
    return outDir / ("js5-" + std::to_string(indexId) + ".jcache");
}

// Stores the raw master container in js5-255.jcache (cache_index, key=255). An older one
// is only replaced if `shouldReplace`.
void storeMaster(const std::filesystem::path &outDir, const MasterTable &master, bool shouldReplace)
{
    const DbOwner db = openDb(indexPath(outDir, kJs5Master), SQLITE_OPEN_CREATE);
    ensureSchema(db.get());
    const std::vector<uint8_t> stored = readRefTable(db.get(), kJs5Master);
    if (stored.empty() || (shouldReplace && stored != master.raw))
    {
        storeBlob(db.get(), "cache_index", kJs5Master, master.raw);
    }
}

// Stores `rawTable`, which is `index` decoded, and removes every archive that is not as
// it says: changed since, damaged, or no longer listed. One transaction, so that the
// file never holds archives of one version under the table of another. Returns the
// archives that stay.
std::set<int> applyRefTable(sqlite3 *db, const js5::Js5Index &index, const std::vector<uint8_t> &rawTable)
{
    std::set<int> current;
    std::vector<int> outdated;
    execSql(db, "BEGIN IMMEDIATE");
    {
        const StatementOwner stored = prepare(db, "SELECT key, data FROM cache");
        while (stepRow(db, stored))
        {
            const int archiveId = sqlite3_column_int(stored.get(), 0);
            const void *data = sqlite3_column_blob(stored.get(), 1);
            const auto size = static_cast<size_t>(sqlite3_column_bytes(stored.get(), 1));
            if (isCurrent(index, archiveId, data, size))
            {
                current.insert(archiveId);
            }
            else
            {
                outdated.push_back(archiveId);
            }
        }
    }
    for (int archiveId : outdated)
    {
        const StatementOwner removal = prepare(db, "DELETE FROM cache WHERE key = ?");
        sqlite3_bind_int(removal.get(), 1, archiveId);
        stepRow(db, removal);
    }
    if (readRefTable(db, index.id) != rawTable)
    {
        storeBlob(db, "cache_index", index.id, rawTable);
    }
    execSql(db, "COMMIT");
    if (!outdated.empty())
    {
        std::cout << "index " << index.id << ": removed " << outdated.size()
                  << " stored archives that are not in the current version\n";
    }
    return current;
}

// Downloads one archive into the `cache` table. Returns true if it was stored (so the
// caller can batch commits). One that is not as the reference table says is not stored: the
// game was updated after the table was downloaded. A permanently failing download is
// logged and counted.
bool mirrorOneArchive(sqlite3 *db, Connection &connection, const js5::Js5Index &index, int archiveId,
                      MirrorStats &ioStats)
{
    const auto abandon = [&](const std::exception &e, int unreachableInARow)
    {
        std::cerr << "  [index " << index.id << "] archive " << archiveId
                  << " abandoned: " << e.what() << "\n";
        ioStats.failed++;
        connection.unreachableInARow = unreachableInARow;
        return false;
    };
    std::vector<uint8_t> raw;
    try
    {
        raw = getFileWithRetry(connection, index.id, archiveId);
    }
    catch (const ServerUnreachable &e)
    {
        return abandon(e, connection.unreachableInARow + 1);
    }
    catch (const std::exception &e)
    {
        return abandon(e, 0);
    }
    connection.unreachableInARow = 0;
    if (!isCurrent(index, archiveId, raw.data(), raw.size()))
    {
        ioStats.changed++;
        return false;
    }
    storeBlob(db, "cache", archiveId, raw);
    ioStats.downloaded++;
    return true;
}

// Mirrors every archive of one index that is not in `current`, batching inserts into
// transactions and logging progress. Commits per kCommitBatch new blobs and once at the end.
void mirrorArchives(sqlite3 *db, Connection &connection, const js5::Js5Index &index,
                    const std::set<int> &current, MirrorStats &ioStats)
{
    const int total = static_cast<int>(index.archiveIds.size());
    int processed = 0;
    int sinceCommit = 0;
    execSql(db, "BEGIN");
    for (int archiveId : index.archiveIds)
    {
        if (current.contains(archiveId))
        {
            ioStats.skipped++;
        }
        else if (mirrorOneArchive(db, connection, index, archiveId, ioStats))
        {
            sinceCommit++;
        }
        processed++;
        if (sinceCommit >= kCommitBatch)
        {
            execSql(db, "COMMIT");
            execSql(db, "BEGIN");
            sinceCommit = 0;
        }
        if (processed % kProgressEvery == 0 || processed == total)
        {
            std::cout << "  index " << index.id << ": " << processed << "/" << total
                      << " archives (down=" << ioStats.downloaded << " skip=" << ioStats.skipped
                      << " fail=" << ioStats.failed << " changed=" << ioStats.changed << ")\n";
        }
        if (connection.unreachableInARow >= kMaxUnreachable)
        {
            // An update can make the server refuse this build for good.
            execSql(db, "COMMIT");
            throw std::runtime_error("the server cannot be reached any more; run the same command again to continue");
        }
    }
    execSql(db, "COMMIT");
}

// Mirrors a single content index: its reference table plus every archive it lists. The
// table is downloaded once, before the file is touched.
void mirrorOneIndex(Connection &connection, const std::filesystem::path &outDir, int indexId,
                    MirrorStats &ioStats)
{
    const std::vector<uint8_t> rawTable = getFileWithRetry(connection, kJs5Master, indexId);
    const js5::Js5Index index(indexId, rawTable);
    std::cout << "index " << indexId << ": " << index.archiveIds.size() << " archives\n";

    const DbOwner db = openDb(indexPath(outDir, indexId), SQLITE_OPEN_CREATE);
    ensureSchema(db.get());
    const std::set<int> current = applyRefTable(db.get(), index, rawTable);
    mirrorArchives(db.get(), connection, index, current, ioStats);
}

// The indices in outDir whose stored reference table is not the one the master table
// names: not part of this run and older, or downloaded after an update during it.
std::vector<int> findOtherVersions(const std::filesystem::path &outDir, const MasterTable &master)
{
    std::vector<int> others;
    for (int n = 0; n < master.indexCount(); n++)
    {
        const std::optional<uint32_t> expected = master.refTableCrc(n);
        if (!expected || !std::filesystem::exists(indexPath(outDir, n)))
        {
            continue;
        }
        const DbOwner db = openDb(indexPath(outDir, n), 0);
        if (columnsOf(db.get(), "cache_index").empty())
        {
            continue;
        }
        const std::vector<uint8_t> table = readRefTable(db.get(), n);
        if (!table.empty() && containerCrc(table.data(), table.size()) != *expected)
        {
            others.push_back(n);
        }
    }
    return others;
}

void printResult(const MirrorStats &stats)
{
    std::cout << "DONE. downloaded=" << stats.downloaded << " skipped=" << stats.skipped
              << " failed=" << stats.failed << " changed=" << stats.changed << "\n";
    if (stats.failed > 0 || stats.changed > 0)
    {
        std::cout << "INCOMPLETE: " << stats.failed << " archives could not be downloaded and " << stats.changed
                  << " were changed by a game update during this run. Run the same command again.\n";
    }
    if (!stats.otherVersions.empty())
    {
        std::cout << "MIXED VERSIONS: the master table is of another version than index ";
        for (size_t i = 0; i < stats.otherVersions.size(); i++)
        {
            std::cout << (i == 0 ? "" : ",") << stats.otherVersions[i];
        }
        std::cout << ". If this run covered them, the game was updated meanwhile: run the same command again. "
                     "Otherwise mirror them too.\n";
    }
}

// Resolves the concrete index list: an explicit --indices selection, else every
// index id 0..indexCount-1 the master advertised.
std::vector<int> resolveIndexList(const MirrorOptions &opts, int indexCount)
{
    if (!opts.indices.empty())
    {
        return opts.indices;
    }
    std::vector<int> all;
    all.reserve(static_cast<std::size_t>(indexCount));
    for (int n = 0; n < indexCount; n++)
    {
        all.push_back(n);
    }
    return all;
}

}  // namespace

MirrorStats runMirror(const MirrorOptions &opts, const js5::ServerConfig &config)
{
    std::filesystem::path outDir = opts.outDir;
    std::filesystem::create_directories(outDir);
    refuseForeignCache(outDir);

    Connection connection{config, opts.reconnectDelayMs, std::make_unique<js5::Js5Socket>(config)};

    const MasterTable master(getFileWithRetry(connection, kJs5Master, kJs5Master));
    std::cout << "master advertises " << master.indexCount() << " content indices\n";

    std::vector<int> indices = resolveIndexList(opts, master.indexCount());
    std::cout << "mirroring " << indices.size() << " index(es) into " << outDir.string() << "\n";

    // An older master table stays until the indices are done, so that a run that gets no
    // further than this leaves the old cache as it was.
    storeMaster(outDir, master, false);
    MirrorStats stats;
    for (int n : indices)
    {
        mirrorOneIndex(connection, outDir, n, stats);
    }
    storeMaster(outDir, master, true);
    stats.otherVersions = findOtherVersions(outDir, master);
    printResult(stats);
    return stats;
}
