#include "mirror/Mirror.h"

#include "network/Js5Compression.h"
#include "network/Js5Index.h"
#include "network/Js5Socket.h"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int kJs5Master = 255;          // master/checksum table lives at (255,255)
constexpr int kMaxRetries = 5;           // getFile attempts before a file is abandoned
constexpr int kCommitBatch = 500;        // archive inserts per BEGIN/COMMIT window
constexpr int kProgressEvery = 250;      // log progress every N processed archives
constexpr int kMaxUnreachable = 20;      // archives in a row without a connection before the run stops
constexpr size_t kMaxListed = 20;        // archive ids named per index in the summary
constexpr size_t kMaxPageSize = 65536;   // of a sqlite file

// sqlite stores these texts as they are, and the guard recognises our files by them.
constexpr std::string_view kCacheTable = "cache (key INTEGER PRIMARY KEY, data BLOB)";
constexpr std::string_view kCacheIndexTable = "cache_index (key INTEGER PRIMARY KEY, data BLOB)";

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

// `extraFlags` is SQLITE_OPEN_CREATE, or 0 for a file that must exist. After a run was
// killed while it wrote, the first access undoes the unfinished write, so this is only for
// files that refuseForeignCache has let through.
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

void execSql(sqlite3 *db, const std::string &sql)
{
    char *err = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK)
    {
        std::string msg = err ? err : "unknown error";
        sqlite3_free(err);
        throw std::runtime_error("sqlite exec failed (" + sql + "): " + msg);
    }
}

void ensureSchema(sqlite3 *db)
{
    execSql(db, "CREATE TABLE IF NOT EXISTS " + std::string(kCacheTable));
    execSql(db, "CREATE TABLE IF NOT EXISTS " + std::string(kCacheIndexTable));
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

// The file name in lower case, for comparison and messages. Characters outside ASCII
// become '?': converting them to the system's code page can fail.
std::string plainName(const std::filesystem::path &path)
{
    const std::filesystem::path file = path.filename();
    std::string name;
    for (const auto c : file.native())
    {
        const bool isAscii = c >= 0 && c < 128;
        name += isAscii ? static_cast<char>(std::tolower(static_cast<int>(c))) : '?';
    }
    return name;
}

// Why the sqlite file at `path` cannot be one of ours, empty if it can. sqlite itself must
// not open it: that writes to a file with a pending journal, and with recovery turned off it
// calls our own file malformed after a run was killed in the middle of a commit. The first
// page is never half new: it holds the text of each CREATE TABLE before and after.
std::string findForeignContent(const std::filesystem::path &path)
{
    std::filesystem::path wal = path;
    wal += "-wal";
    std::error_code noWal;
    if (std::filesystem::file_size(wal, noWal) > 0 && !noWal)
    {
        return "it has a write-ahead log, which this tool never uses";
    }
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        return "it cannot be read";
    }
    std::string page(kMaxPageSize, '\0');
    file.read(page.data(), static_cast<std::streamsize>(page.size()));
    page.resize(static_cast<size_t>(file.gcount()));
    if (page.empty())
    {
        return "";  // sqlite creates a file empty
    }
    // Byte 100 is the kind of the first page: 13 if it holds the whole list of tables.
    if (!page.starts_with("SQLite format 3") || page.size() <= 100 || page[100] != 13)
    {
        return "it is not a cache file";
    }
    const size_t pageSize = static_cast<size_t>(static_cast<uint8_t>(page[16])) << 8 | static_cast<uint8_t>(page[17]);
    page.resize(std::min(page.size(), pageSize == 1 ? kMaxPageSize : pageSize));
    const std::string create = "CREATE TABLE ";
    for (size_t at = page.find(create); at != std::string::npos; at = page.find(create, at + 1))
    {
        const std::string_view table = std::string_view(page).substr(at + create.size());
        if (!table.starts_with(kCacheTable) && !table.starts_with(kCacheIndexTable))
        {
            return "it has the table " + std::string(table.substr(0, std::min<size_t>(table.find(')'), 100) + 1));
        }
    }
    return "";
}

// A run removes archives that do not match the server's reference table. The game keeps
// its own cache in files of the same names, but adds bytes to each archive or re-packs it,
// so that none would match. Its tables also have a VERSION and a CRC column: refuse the
// folder, without changing anything in it, if any js5 file in it has other tables than ours.
void refuseForeignCache(const std::filesystem::path &outDir)
{
    for (const auto &entry : std::filesystem::directory_iterator(outDir))
    {
        const std::string name = plainName(entry.path());
        if (!name.starts_with("js5-") || !name.ends_with(".jcache"))
        {
            continue;
        }
        const std::string reason = findForeignContent(entry.path());
        if (!reason.empty())
        {
            throw std::runtime_error("refusing to write to " + outDir.string() + ": " + name +
                                     " was not made by this tool, " + reason +
                                     ". It looks like the game's own cache. Nothing was changed; "
                                     "choose another output directory");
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

// True if the table lists an archive that the server does not have: it closes the connection
// when it is asked for one. The compressed size includes the header of the container, so
// that of a real archive is never 0. The uncompressed size of a real one can be.
bool isAbsent(const js5::Js5Index &index, int archiveId)
{
    return index.hasSizes && index.archives.at(archiveId).compressedSize == 0;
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

    // False if the table is too short for that layout. Then it says nothing about an index.
    [[nodiscard]] bool hasEntries() const { return bytes.size() >= 1 + static_cast<size_t>(indexCount()) * 80; }

    // Empty for an index without a reference table, which the table lists with CRC 0. The
    // server closes the connection when it is asked for one. Only if hasEntries().
    [[nodiscard]] std::optional<uint32_t> refTableCrc(int indexId) const
    {
        if (indexId < 0 || indexId >= indexCount())
        {
            return std::nullopt;
        }
        const size_t at = 1 + static_cast<size_t>(indexId) * 80;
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
        ioStats.failedArchives[index.id].push_back(archiveId);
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
        ioStats.changedArchives[index.id].push_back(archiveId);
        return false;
    }
    storeBlob(db, "cache", archiveId, raw);
    ioStats.downloaded++;
    return true;
}

// Mirrors every archive of one index that is not in `current` or absent, batching inserts into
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
        else if (isAbsent(index, archiveId))
        {
            ioStats.absentArchives[index.id].push_back(archiveId);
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

// Reports the indices in outDir whose stored reference table is not the one the master
// table names: not in `covered` and older, or downloaded after an update during the run.
void findOtherVersions(const std::filesystem::path &outDir, const MasterTable &master,
                       const std::vector<int> &covered, MirrorStats &ioStats)
{
    for (int n = 0; n < kJs5Master && master.hasEntries(); n++)
    {
        if (!std::filesystem::exists(indexPath(outDir, n)))
        {
            continue;
        }
        const DbOwner db = openDb(indexPath(outDir, n), 0);
        if (!stepRow(db.get(), prepare(db.get(), "SELECT 1 FROM sqlite_master WHERE name = 'cache_index'")))
        {
            continue;
        }
        const std::vector<uint8_t> table = readRefTable(db.get(), n);
        if (table.empty())
        {
            continue;
        }
        const std::optional<uint32_t> expected = master.refTableCrc(n);
        if (!expected)
        {
            ioStats.dropped.push_back(n);
        }
        else if (containerCrc(table.data(), table.size()) != *expected)
        {
            ioStats.otherVersions.push_back(n);
            if (std::ranges::find(covered, n) != covered.end())
            {
                ioStats.otherCovered.push_back(n);
            }
        }
    }
}

std::string joined(const std::vector<int> &indices)
{
    std::string out;
    for (int n : indices)
    {
        out += (out.empty() ? "" : ",") + std::to_string(n);
    }
    return out;
}

void printArchives(const char *what, const std::map<int, std::vector<int>> &archives)
{
    for (const auto &[index, ids] : archives)
    {
        const size_t listed = std::min(ids.size(), kMaxListed);
        std::cout << "  " << what << " in index " << index << ": "
                  << joined({ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(listed)});
        if (ids.size() > listed)
        {
            std::cout << " and " << ids.size() - listed << " more";
        }
        std::cout << "\n";
    }
}

void printResult(const MirrorStats &stats)
{
    std::cout << "DONE. downloaded=" << stats.downloaded << " skipped=" << stats.skipped
              << " failed=" << stats.failed << " changed=" << stats.changed << "\n";
    printArchives("left out (listed with size 0, not on the server)", stats.absentArchives);
    if (stats.failed > 0 || stats.changed > 0)
    {
        std::cout << "INCOMPLETE: " << stats.failed << " archives could not be downloaded and " << stats.changed
                  << " were changed by a game update during this run. Run the same command again.\n";
        printArchives("failed", stats.failedArchives);
        printArchives("changed", stats.changedArchives);
    }
    if (!stats.otherCovered.empty())
    {
        std::cout << "MIXED VERSIONS: the master table is of another version than index "
                  << joined(stats.otherCovered)
                  << ". The game was updated during this run: run the same command again.\n";
    }
    std::vector<int> leftOut;
    std::ranges::set_difference(stats.otherVersions, stats.otherCovered, std::back_inserter(leftOut));
    if (!leftOut.empty())
    {
        std::cout << "MIXED VERSIONS: the master table is of another version than index " << joined(leftOut)
                  << ". This run did not cover them: mirror them too.\n";
    }
    if (!stats.dropped.empty())
    {
        std::cout << "MIXED VERSIONS: the master table of this run has no index " << joined(stats.dropped)
                  << ". Its js5-<N>.jcache comes from an older version or from another game (live or beta) and is "
                     "not updated by this run.\n";
    }
}

// The indices to mirror: an explicit --indices selection, else each one that has a
// reference table. Each one once. Throws if a selected one has none.
std::vector<int> resolveIndexList(const MirrorOptions &opts, const MasterTable &master)
{
    if (!master.hasEntries())
    {
        std::cout << "the master table is shorter than expected: it cannot tell which indices are in use or of "
                     "another version\n";
    }
    std::vector<int> used;
    std::vector<int> unused;
    for (int n = 0; n < master.indexCount(); n++)
    {
        const bool isUnused = master.hasEntries() && !master.refTableCrc(n);
        (isUnused ? unused : used).push_back(n);
    }
    if (opts.indices.empty())
    {
        if (!unused.empty())
        {
            std::cout << "leaving out " << unused.size() << " indices that the game does not use: " << joined(unused)
                      << "\n";
        }
        return used;
    }
    std::vector<int> selected;
    for (int n : opts.indices)
    {
        if (master.hasEntries() && !master.refTableCrc(n))
        {
            throw std::runtime_error("the game has no index " + std::to_string(n) + "; the ones it has are " +
                                     joined(used));
        }
        if (std::ranges::find(selected, n) == selected.end())
        {
            selected.push_back(n);
        }
    }
    return selected;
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

    std::vector<int> indices = resolveIndexList(opts, master);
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
    findOtherVersions(outDir, master, indices, stats);
    printResult(stats);
    return stats;
}
