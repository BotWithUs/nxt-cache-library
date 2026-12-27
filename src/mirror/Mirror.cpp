#include "mirror/Mirror.h"

#include "network/Js5Compression.h"
#include "network/Js5Index.h"
#include "network/Js5Socket.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kJs5Master = 255;          // master/checksum table lives at (255,255)
constexpr int kMaxRetries = 5;           // getFile attempts before a file is abandoned
constexpr int kCommitBatch = 500;        // archive inserts per BEGIN/COMMIT window
constexpr int kProgressEvery = 250;      // log progress every N processed archives

// --- sqlite helpers ---------------------------------------------------------

[[noreturn]] void throwSqlite(sqlite3 *db, const std::string &what)
{
    throw std::runtime_error(what + ": " + (db ? sqlite3_errmsg(db) : "out of memory"));
}

sqlite3 *openDb(const std::filesystem::path &path)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.string().c_str(), &db) != SQLITE_OK)
    {
        std::string msg = db ? sqlite3_errmsg(db) : "out of memory";
        sqlite3_close(db);
        throw std::runtime_error("cannot open " + path.string() + ": " + msg);
    }
    return db;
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

// Returns true if `table` already holds a row with primary key `key`.
bool hasKey(sqlite3 *db, const char *table, int key)
{
    std::string sql = std::string("SELECT 1 FROM ") + table + " WHERE key = ? LIMIT 1";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        throwSqlite(db, "prepare hasKey");
    }
    sqlite3_bind_int(stmt, 1, key);
    bool found = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return found;
}

// Inserts the raw container bytes verbatim under `key`. SQLITE_TRANSIENT makes
// sqlite copy the blob, so a temporary `data` is safe.
void insertBlob(sqlite3 *db, const char *table, int key, const std::vector<uint8_t> &data)
{
    std::string sql = std::string("INSERT OR REPLACE INTO ") + table + " (key, data) VALUES (?, ?)";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        throwSqlite(db, "prepare insertBlob");
    }
    sqlite3_bind_int(stmt, 1, key);
    sqlite3_bind_blob(stmt, 2, data.data(), static_cast<int>(data.size()), SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
    {
        throwSqlite(db, std::string("insert into ") + table);
    }
}

// --- network helpers --------------------------------------------------------

struct Connection
{
    const js5::ServerConfig &config;
    int reconnectDelayMs;
    std::unique_ptr<js5::Js5Socket> socket;  // null after a failure, until the next attempt
};

// Fetches the raw JS5 container for (major, minor), reconnecting and retrying on
// any failure (network hiccup, peer reset). On the final attempt the error is
// rethrown. The socket is recreated lazily inside the try so a failed reconnect
// is itself retried within the same budget.
std::vector<uint8_t> getFileWithRetry(Connection &connection, int major, int minor)
{
    for (int attempt = 0; attempt <= kMaxRetries; attempt++)
    {
        try
        {
            if (!connection.socket)
            {
                connection.socket = std::make_unique<js5::Js5Socket>(connection.config);
            }
            return connection.socket->getFile(major, minor);
        }
        catch (const std::exception &e)
        {
            connection.socket.reset();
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

// Loads and decodes index `indexId`'s reference table into a Js5Index so its
// archive id list can be enumerated. Retries with reconnect like getFileWithRetry.
js5::Js5Index loadIndex(Connection &connection, int indexId)
{
    for (int attempt = 0; attempt <= kMaxRetries; attempt++)
    {
        try
        {
            if (!connection.socket)
            {
                connection.socket = std::make_unique<js5::Js5Socket>(connection.config);
            }
            return js5::Js5Index(indexId, connection.socket.get());
        }
        catch (const std::exception &e)
        {
            connection.socket.reset();
            if (attempt >= kMaxRetries)
            {
                throw;
            }
            std::cerr << "  index " << indexId << " ref-table load failed (" << e.what()
                      << "); reconnecting " << (attempt + 1) << "/" << kMaxRetries << "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(connection.reconnectDelayMs));
        }
    }
    throw std::runtime_error("loadIndex: retries exhausted");
}

// The master/checksum table (255,255) starts with a single byte count of the
// content indices that follow. Decompress and read it.
int parseMasterCount(const std::vector<uint8_t> &masterRaw)
{
    std::vector<uint8_t> bytes = js5::decompress(masterRaw.data(), masterRaw.size());
    if (bytes.empty())
    {
        throw std::runtime_error("master index decompressed to zero bytes");
    }
    return static_cast<int>(bytes[0]);
}

// --- mirror steps -----------------------------------------------------------

// Stores the raw master container into js5-255.jcache (cache_index, key=255) if
// absent, and returns the number of content indices it advertises.
int mirrorMasterAndCount(Connection &connection, const std::filesystem::path &outDir)
{
    std::vector<uint8_t> masterRaw = getFileWithRetry(connection, kJs5Master, kJs5Master);
    sqlite3 *db = openDb(outDir / "js5-255.jcache");
    ensureSchema(db);
    if (!hasKey(db, "cache_index", kJs5Master))
    {
        insertBlob(db, "cache_index", kJs5Master, masterRaw);
    }
    sqlite3_close(db);
    return parseMasterCount(masterRaw);
}

// Fetches and stores index `indexId`'s raw reference table (255,indexId) into its
// cache_index table if not already present.
void storeRefTableIfAbsent(sqlite3 *db, Connection &connection, int indexId)
{
    if (hasKey(db, "cache_index", indexId))
    {
        return;
    }
    std::vector<uint8_t> raw = getFileWithRetry(connection, kJs5Master, indexId);
    insertBlob(db, "cache_index", indexId, raw);
}

// Mirrors one archive (indexId,archiveId) into the `cache` table. Returns true if
// a new blob was inserted (so the caller can batch commits). Already-present
// archives are skipped; a permanently failing download is logged and counted.
bool mirrorOneArchive(sqlite3 *db, Connection &connection, int indexId, int archiveId, MirrorStats &ioStats)
{
    if (hasKey(db, "cache", archiveId))
    {
        ioStats.skipped++;
        return false;
    }
    try
    {
        std::vector<uint8_t> raw = getFileWithRetry(connection, indexId, archiveId);
        insertBlob(db, "cache", archiveId, raw);
        ioStats.downloaded++;
        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "  [index " << indexId << "] archive " << archiveId
                  << " abandoned: " << e.what() << "\n";
        ioStats.failed++;
        return false;
    }
}

// Mirrors every archive of one index, batching inserts into transactions and
// logging progress. Commits per kCommitBatch new blobs and once at the end.
void mirrorArchives(sqlite3 *db, Connection &connection, int indexId,
                    const std::vector<int> &archiveIds, MirrorStats &ioStats)
{
    const int total = static_cast<int>(archiveIds.size());
    int processed = 0;
    int sinceCommit = 0;
    execSql(db, "BEGIN");
    for (int archiveId : archiveIds)
    {
        if (mirrorOneArchive(db, connection, indexId, archiveId, ioStats))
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
            std::cout << "  index " << indexId << ": " << processed << "/" << total
                      << " archives (down=" << ioStats.downloaded << " skip=" << ioStats.skipped
                      << " fail=" << ioStats.failed << ")\n";
        }
    }
    execSql(db, "COMMIT");
}

// Mirrors a single content index: its reference table plus every archive it lists.
void mirrorOneIndex(Connection &connection, const std::filesystem::path &outDir, int indexId,
                    MirrorStats &ioStats)
{
    std::filesystem::path path = outDir / ("js5-" + std::to_string(indexId) + ".jcache");
    sqlite3 *db = openDb(path);
    ensureSchema(db);

    storeRefTableIfAbsent(db, connection, indexId);
    std::vector<int> archiveIds = loadIndex(connection, indexId).archiveIds;
    std::cout << "index " << indexId << ": " << archiveIds.size() << " archives\n";

    mirrorArchives(db, connection, indexId, archiveIds, ioStats);
    sqlite3_close(db);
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

    Connection connection{config, opts.reconnectDelayMs, std::make_unique<js5::Js5Socket>(config)};

    int indexCount = mirrorMasterAndCount(connection, outDir);
    std::cout << "master advertises " << indexCount << " content indices\n";

    std::vector<int> indices = resolveIndexList(opts, indexCount);
    std::cout << "mirroring " << indices.size() << " index(es) into " << outDir.string() << "\n";

    MirrorStats stats;
    for (int n : indices)
    {
        mirrorOneIndex(connection, outDir, n, stats);
    }
    std::cout << "DONE. downloaded=" << stats.downloaded << " skipped=" << stats.skipped
              << " failed=" << stats.failed << "\n";
    return stats;
}
