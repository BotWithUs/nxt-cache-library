// nxt_index_version, through the C ABI only.
//
//   nxtcache-index-version-test [cache-dir]
//   nxtcache-index-version-test --offline
//
// cache-dir defaults to $NXTCACHE_TEST_CACHE, then C:\ProgramData\Jagex\RuneScape.
// The cache is only read. Synthetic caches go to a fresh temp directory that is deleted
// afterwards, and the live backend talks to a fake JS5 server on the loopback address.
//
// --offline stops after the synthetic part. Without it, indices 5 and 67 of the real cache
// must give the version that this test reads out of the raw cache_index row itself.
// Exit codes: 0 all passed, 1 a check failed, 77 js5-5.jcache or js5-67.jcache absent (SKIP).

#include "c_api/nxtcache_c.h"

#include <sqlite3.h>
#include <zlib.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SOCKET = int;
constexpr SOCKET INVALID_SOCKET = -1;
inline int closesocket(SOCKET s)
{
    return ::close(s);
}
#endif

namespace fs = std::filesystem;

namespace
{

#ifdef _WIN32
constexpr int kShutBoth = SD_BOTH;
#else
constexpr int kShutBoth = SHUT_RDWR;
#endif

constexpr int kExitSkip = 77;
constexpr int kMapIndex = 5;
constexpr int kGameValIndex = 67;
constexpr int32_t kPoison = 0x5A5A5A5A;

int failures = 0;

void check(bool isOk, const std::string &what)
{
    std::printf("  %s  %s\n", isOk ? "ok  " : "FAIL", what.c_str());
    if (!isOk)
    {
        failures++;
    }
}

std::string utf8(const fs::path &p)
{
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

struct CacheCloser
{
    void operator()(nxt_cache *cache) const { nxt_cache_close(cache); }
};

using CacheHandle = std::unique_ptr<nxt_cache, CacheCloser>;

CacheHandle openLocal(const fs::path &dir)
{
    CacheHandle cache(nxt_cache_open_local(utf8(dir).c_str()));
    check(cache != nullptr, "open_local");
    return cache;
}

// ---- the call under test ----------------------------------------------------

// Leaves another call's message behind, so that a stale one cannot pass for a new one.
void plantOtherError()
{
    nxt_list_archive_ids(nullptr, 0, nullptr, nullptr);
}

bool hasOwnError()
{
    return std::string(nxt_last_error()).find("nxt_index_version: ") == 0;
}

void expectVersion(nxt_cache *cache, int indexId, int32_t want, const std::string &what)
{
    int32_t version = kPoison;
    const nxt_result rc = nxt_index_version(cache, indexId, &version);
    check(rc == NXT_OK && version == want,
          what + " -> NXT_OK, " + std::to_string(want) + " (got rc " + std::to_string(rc) + ", " +
              std::to_string(version) + ")");
}

void expectError(nxt_cache *cache, int indexId, nxt_result want, const std::string &what)
{
    plantOtherError();
    int32_t version = kPoison;
    const nxt_result rc = nxt_index_version(cache, indexId, &version);
    check(rc == want && version == 0 && hasOwnError(),
          what + " -> error " + std::to_string(want) + ", value 0 (got rc " + std::to_string(rc) + ", " +
              std::to_string(version) + ": " + nxt_last_error() + ")");
}

// ---- synthetic reference tables and caches ----------------------------------

struct Table
{
    int format = 6;
    int32_t version = 0;           // not stored in format 5
    std::vector<int> archiveIds;  // each with one file, id 0
};

void putInt(std::string &out, int32_t v)
{
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        out.push_back(static_cast<char>(v >> shift));
    }
}

void putShort(std::string &out, int v)
{
    out.push_back(static_cast<char>(v >> 8));
    out.push_back(static_cast<char>(v));
}

// Ids and counts below 32768 take two bytes in every format.
std::string tableBytes(const Table &table)
{
    std::string t(1, static_cast<char>(table.format));
    if (table.format >= 6)
    {
        putInt(t, table.version);
    }
    t.push_back('\0');  // no names, whirlpools, sizes or hashes
    const size_t count = table.archiveIds.size();
    putShort(t, static_cast<int>(count));
    int previous = 0;
    for (int id : table.archiveIds)
    {
        putShort(t, id - previous);
        previous = id;
    }
    for (size_t i = 0; i < count * 2; i++)
    {
        putInt(t, 1000);  // every crc, then every archive version
    }
    for (size_t i = 0; i < count; i++)
    {
        putShort(t, 1);  // file count
    }
    t.append(count * 2, '\0');  // file ids: 0
    return t;
}

// An uncompressed JS5 container.
std::string container(const std::string &payload)
{
    std::string out(1, '\0');
    putInt(out, static_cast<int32_t>(payload.size()));
    return out + payload;
}

std::string storedTable(const Table &table)
{
    return container(tableBytes(table));
}

fs::path jcache(const fs::path &dir, int indexId)
{
    return dir / ("js5-" + std::to_string(indexId) + ".jcache");
}

bool execute(sqlite3 *db, const char *sql)
{
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

// Creates the index's file with the game's columns when it is missing. nullopt leaves
// cache_index without a row.
void writeIndex(const fs::path &dir, int indexId, const std::optional<std::string> &blob)
{
    fs::create_directories(dir);
    sqlite3 *db = nullptr;
    bool isWritten = sqlite3_open(utf8(jcache(dir, indexId)).c_str(), &db) == SQLITE_OK;
    for (const char *table : {"cache", "cache_index"})
    {
        const std::string sql = std::string("CREATE TABLE IF NOT EXISTS ") + table +
                                "(KEY INTEGER PRIMARY KEY, DATA BLOB, VERSION INTEGER, CRC INTEGER)";
        isWritten = isWritten && execute(db, sql.c_str());
    }
    if (blob)
    {
        sqlite3_stmt *stmt = nullptr;
        isWritten = isWritten && sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO cache_index (key, data) VALUES (1, ?)",
                                                    -1, &stmt, nullptr) == SQLITE_OK;
        sqlite3_bind_blob(stmt, 1, blob->data(), static_cast<int>(blob->size()), SQLITE_TRANSIENT);
        isWritten = isWritten && sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    if (!isWritten)
    {
        check(false, "synthetic cache written: " + utf8(dir));
    }
}

void writeFile(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

// Every file in the directory with its content.
std::map<std::string, std::string> snapshot(const fs::path &dir)
{
    std::map<std::string, std::string> files;
    for (const fs::directory_entry &entry : fs::directory_iterator(dir))
    {
        std::ifstream f(entry.path(), std::ios::binary);
        files[utf8(entry.path().filename())] =
            std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    return files;
}

// ---- local caches -----------------------------------------------------------

void testVersions(const fs::path &tmp)
{
    std::printf("versions of formats 6 and 7\n");
    int run = 0;
    for (int format : {6, 7})
    {
        for (int32_t version : {int32_t{0}, int32_t{-1}, int32_t{-123456}, INT32_MIN, INT32_MAX, int32_t{1729}})
        {
            const fs::path dir = tmp / ("version-" + std::to_string(run++));
            writeIndex(dir, kMapIndex, storedTable({format, version, {3, 9}}));
            const CacheHandle cache = openLocal(dir);
            expectVersion(cache.get(), kMapIndex, version, "format " + std::to_string(format));
        }
    }
}

void testFormat5(const fs::path &tmp)
{
    std::printf("format 5 has no version\n");
    const fs::path dir = tmp / "format-5";
    writeIndex(dir, kMapIndex, storedTable({5, 0, {3, 9}}));
    const CacheHandle cache = openLocal(dir);
    expectError(cache.get(), kMapIndex, NXT_ERR_NOT_FOUND, "format 5");
    int *ids = nullptr;
    size_t count = 0;
    check(nxt_list_archive_ids(cache.get(), kMapIndex, &ids, &count) == NXT_OK && count == 2,
          "that table was read: it lists 2 archives");
    nxt_free(ids);
}

void testSeveralIndices(const fs::path &tmp)
{
    std::printf("several indices in one cache, none of them changed by reading\n");
    const fs::path dir = tmp / "several";
    writeIndex(dir, 0, storedTable({6, 100, {1}}));
    writeIndex(dir, kMapIndex, storedTable({7, 200, {1, 2}}));
    writeIndex(dir, 6, storedTable({5, 0, {1}}));
    writeIndex(dir, 7, storedTable({6, 300, {}}));
    writeIndex(dir, kGameValIndex, storedTable({7, -400, {24, 28}}));
    writeIndex(dir, 254, storedTable({7, 500, {1}}));
    writeIndex(dir, 255, storedTable({7, 600, {1}}));
    const auto before = snapshot(dir);
    {
        const CacheHandle cache = openLocal(dir);
        expectVersion(cache.get(), 0, 100, "index 0");
        expectVersion(cache.get(), kMapIndex, 200, "index 5");
        expectError(cache.get(), 6, NXT_ERR_NOT_FOUND, "index 6 (format 5)");
        expectVersion(cache.get(), 7, 300, "index 7, which lists no archives");
        expectVersion(cache.get(), kGameValIndex, -400, "index 67");
        int32_t gameval = kPoison;
        check(nxt_gameval_index_version(cache.get(), &gameval) == NXT_OK && gameval == -400,
              "nxt_gameval_index_version gives the same value for index 67");
        expectVersion(cache.get(), 254, 500, "index 254, the highest id");
        expectError(cache.get(), 255, NXT_ERR_INVALID, "index 255, although js5-255.jcache holds a table");
        expectVersion(cache.get(), kMapIndex, 200, "index 5 again");
    }
    check(snapshot(dir) == before, "the cache directory is byte-for-byte unchanged");
}

void testEmptyGameVals(const fs::path &tmp)
{
    std::printf("index 67 without archives: the two calls differ\n");
    const fs::path dir = tmp / "empty-67";
    writeIndex(dir, kGameValIndex, storedTable({7, 41, {}}));
    const CacheHandle cache = openLocal(dir);
    expectVersion(cache.get(), kGameValIndex, 41, "nxt_index_version");
    int32_t version = kPoison;
    check(nxt_gameval_index_version(cache.get(), &version) == NXT_ERR_NOT_FOUND && version == 0,
          "nxt_gameval_index_version -> NXT_ERR_NOT_FOUND");
}

void testArguments(const fs::path &tmp)
{
    std::printf("arguments\n");
    const fs::path dir = tmp / "arguments";
    writeIndex(dir, kMapIndex, storedTable({6, 12, {1}}));
    const CacheHandle cache = openLocal(dir);
    expectError(nullptr, kMapIndex, NXT_ERR_INVALID, "null cache");
    plantOtherError();
    check(nxt_index_version(cache.get(), kMapIndex, nullptr) == NXT_ERR_INVALID && hasOwnError(), "null out_version");
    plantOtherError();
    check(nxt_index_version(nullptr, kMapIndex, nullptr) == NXT_ERR_INVALID && hasOwnError(), "both null");
    for (int indexId : {-1, 255, 256, INT_MIN, INT_MAX})
    {
        expectError(cache.get(), indexId, NXT_ERR_INVALID, "index_id " + std::to_string(indexId));
    }
    expectError(cache.get(), 254, NXT_ERR_NOT_FOUND, "index_id 254, absent here");
    expectVersion(cache.get(), kMapIndex, 12, "the handle still works");
}

void testUnavailable(const fs::path &tmp)
{
    std::printf("no reference table\n");
    const fs::path dir = tmp / "unavailable";
    fs::create_directories(dir);
    writeFile(jcache(dir, 1), "");
    writeIndex(dir, 2, std::nullopt);
    writeIndex(dir, 3, std::string());
    writeFile(jcache(dir, 4), std::string(8192, 'x'));
    writeIndex(dir, 6, storedTable({6, 66, {1}}));
    const auto before = snapshot(dir);
    {
        const CacheHandle cache = openLocal(dir);
        expectError(cache.get(), kMapIndex, NXT_ERR_NOT_FOUND, "no js5-5.jcache");
        expectError(cache.get(), 1, NXT_ERR_NOT_FOUND, "an empty file");
        expectError(cache.get(), 2, NXT_ERR_NOT_FOUND, "no cache_index row");
        expectError(cache.get(), 3, NXT_ERR_NOT_FOUND, "a cache_index row without data");
        expectError(cache.get(), 4, NXT_ERR_NOT_FOUND, "a file that is not a database");
        expectVersion(cache.get(), 6, 66, "a good index on the same handle");
    }
    check(snapshot(dir) == before, "no file was created or changed");
}

void testDamaged(const fs::path &tmp)
{
    std::printf("damaged tables\n");
    const fs::path dir = tmp / "damaged";
    const Table good{7, 77, {3, 9}};
    writeIndex(dir, kMapIndex, storedTable({9, 77, {3, 9}}));
    const CacheHandle cache = openLocal(dir);
    expectError(cache.get(), kMapIndex, NXT_ERR_IO, "format 9");
    writeIndex(dir, kMapIndex, storedTable(good).substr(0, 12));
    expectError(cache.get(), kMapIndex, NXT_ERR_IO, "a container cut short");
    writeIndex(dir, kMapIndex, std::string("ZLB\1\0\0\0\x20garbage", 15));
    expectError(cache.get(), kMapIndex, NXT_ERR_IO, "compressed data that is garbage");

    // Every length, so that no cut can pass a half-read version off as a real one.
    const std::string whole = tableBytes(good);
    size_t refused = 0;
    for (size_t length = 0; length < whole.size(); length++)
    {
        writeIndex(dir, kMapIndex, container(whole.substr(0, length)));
        int32_t version = kPoison;
        refused += nxt_index_version(cache.get(), kMapIndex, &version) == NXT_ERR_IO && version == 0 ? 1 : 0;
    }
    check(refused == whole.size(), "a table cut to each of its " + std::to_string(whole.size()) +
                                       " shorter lengths -> NXT_ERR_IO (" + std::to_string(refused) + ")");

    writeIndex(dir, kMapIndex, storedTable(good));
    expectVersion(cache.get(), kMapIndex, 77, "the same handle once the table is repaired");
}

void testHandleKeepsAnswer(const fs::path &tmp)
{
    std::printf("a handle keeps the table it read\n");
    const fs::path dir = tmp / "kept";
    writeIndex(dir, kMapIndex, storedTable({6, 10, {1}}));
    const CacheHandle cache = openLocal(dir);
    expectVersion(cache.get(), kMapIndex, 10, "first read");
    expectError(cache.get(), 6, NXT_ERR_NOT_FOUND, "index 6, absent");
    writeIndex(dir, kMapIndex, storedTable({6, 11, {1}}));
    writeIndex(dir, 6, storedTable({6, 12, {1}}));
    expectVersion(cache.get(), kMapIndex, 10, "after an update, same handle");
    expectError(cache.get(), 6, NXT_ERR_NOT_FOUND, "index 6 now stored, same handle");
    const CacheHandle fresh = openLocal(dir);
    expectVersion(fresh.get(), kMapIndex, 11, "after the update, new handle");
    expectVersion(fresh.get(), 6, 12, "index 6, new handle");
}

// ---- the live source, against a fake server ---------------------------------

bool recvExactly(SOCKET s, uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n)
    {
        const auto r = recv(s, reinterpret_cast<char *>(dst + got), static_cast<int>(n - got), 0);
        if (r <= 0)
        {
            return false;
        }
        got += static_cast<size_t>(r);
    }
    return true;
}

// Loopback JS5 server that serves reference tables, one connection at a time. A request it
// has no answer for closes the connection. Close every cache that uses it before it goes.
class FakeJs5Server
{
public:
    explicit FakeJs5Server(std::map<int, std::string> tables) : tables(std::move(tables))
    {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (listener == INVALID_SOCKET || bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            listen(listener, 8) != 0)
        {
            throw std::runtime_error("fake server: bind/listen failed");
        }
#ifdef _WIN32
        int len = sizeof(addr);
#else
        socklen_t len = sizeof(addr);
#endif
        getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);
        worker = std::jthread([this]() { serve(); });
    }

    ~FakeJs5Server()
    {
        shutdown(listener, kShutBoth);
        closesocket(listener);  // unblocks accept()
    }

    FakeJs5Server(const FakeJs5Server &) = delete;
    FakeJs5Server &operator=(const FakeJs5Server &) = delete;

    [[nodiscard]] nxt_js5_server_config config() const
    {
        nxt_js5_server_config c{};
        c.struct_size = sizeof(c);
        c.key = "0123456789abcdefGHIJKLMNOPQRSTUV";
        c.build_major = 951;
        c.build_minor = 1;
        c.host = "127.0.0.1";
        c.port = port;
        return c;
    }

    [[nodiscard]] int tableRequestCount() const { return tableRequests.load(); }
    [[nodiscard]] int otherRequestCount() const { return otherRequests.load(); }

private:
    void serve()
    {
        while (true)
        {
            const SOCKET s = accept(listener, nullptr, nullptr);
            if (s == INVALID_SOCKET)
            {
                return;
            }
            serveConnection(s);
            closesocket(s);
        }
    }

    void serveConnection(SOCKET s)
    {
        uint8_t handshake[44];
        if (!recvExactly(s, handshake, sizeof(handshake)))
        {
            return;
        }
        const char accepted = 0;
        send(s, &accepted, 1, 0);
        // The rest of the handshake and the file requests are all 10 bytes.
        uint8_t message[10];
        while (recvExactly(s, message, sizeof(message)))
        {
            const bool isRequest = message[0] == 0x01 || message[0] == 0x21;
            if (isRequest && !answer(s, message))
            {
                return;
            }
        }
    }

    bool answer(SOCKET s, const uint8_t *message)
    {
        if (message[1] != 255)
        {
            otherRequests++;
            return false;
        }
        tableRequests++;
        const auto it = tables.find(message[5]);
        if (it == tables.end())
        {
            return false;
        }
        const std::string response = std::string(reinterpret_cast<const char *>(message + 1), 5) + it->second;
        return send(s, response.data(), static_cast<int>(response.size()), 0) == static_cast<int>(response.size());
    }

    const std::map<int, std::string> tables;
    SOCKET listener{INVALID_SOCKET};
    uint16_t port{0};
    std::atomic<int> tableRequests{0};
    std::atomic<int> otherRequests{0};
    std::jthread worker;  // declared last: joined first
};

void testLive()
{
    std::printf("live source (fake server)\n");
    FakeJs5Server server({
        {1, storedTable({6, 0, {3}})},
        {2, storedTable({5, 0, {3}})},
        {3, storedTable({7, -5, {3}})},
        {4, storedTable({7, 44, {}})},
        {6, storedTable({9, 1, {3}})},
        {7, container(tableBytes({7, 0x01020304, {3}}).substr(0, 3))},
    });
    const nxt_js5_server_config config = server.config();
    const CacheHandle cache(nxt_cache_open_live_with_config(&config));
    check(cache != nullptr, "open_live_with_config");
    expectVersion(cache.get(), 1, 0, "a real version 0");
    expectError(cache.get(), 2, NXT_ERR_NOT_FOUND, "format 5");
    expectVersion(cache.get(), 3, -5, "a negative version");
    expectVersion(cache.get(), 4, 44, "a table without archives");
    expectError(cache.get(), 6, NXT_ERR_IO, "format 9");
    int32_t version = kPoison;
    check(nxt_index_version(cache.get(), 7, &version) != NXT_OK && version == 0,
          "a table that ends inside its version is not NXT_OK with 0");
    expectError(cache.get(), 8, NXT_ERR_IO, "the server closes the connection");
    expectError(cache.get(), 255, NXT_ERR_INVALID, "index 255");
    const int before = server.tableRequestCount();
    expectVersion(cache.get(), 1, 0, "index 1 again, after the lost connection");
    check(server.tableRequestCount() == before, "the kept table was not requested again");
    check(server.otherRequestCount() == 0, "no archive was requested");
}

void testFallback(const fs::path &tmp)
{
    std::printf("local cache with the live fallback (fake server)\n");
    const fs::path dir = tmp / "fallback";
    writeIndex(dir, 1, storedTable({6, 10, {3}}));
    writeIndex(dir, 2, storedTable({9, 10, {3}}));
    const auto before = snapshot(dir);
    FakeJs5Server server({
        {1, storedTable({6, 20, {3}})},
        {2, storedTable({6, 20, {3}})},
        {3, storedTable({6, 0, {3}})},
        {4, storedTable({5, 0, {3}})},
    });
    const nxt_js5_server_config config = server.config();
    {
        const CacheHandle cache = openLocal(dir);
        expectError(cache.get(), 3, NXT_ERR_NOT_FOUND, "index 3 before the fallback is enabled");
        check(nxt_cache_enable_live_fallback_with_config(cache.get(), &config) == NXT_OK, "fallback enabled");
        expectError(cache.get(), 3, NXT_ERR_NOT_FOUND, "index 3 after it, same handle");
    }
    {
        const CacheHandle cache = openLocal(dir);
        check(nxt_cache_enable_live_fallback_with_config(cache.get(), &config) == NXT_OK, "fallback enabled first");
        expectVersion(cache.get(), 1, 10, "a stored table wins over the server's");
        expectError(cache.get(), 2, NXT_ERR_IO, "a damaged stored table is not replaced by the server's");
        check(server.tableRequestCount() == 0, "nothing was requested for a stored table");
        expectVersion(cache.get(), 3, 0, "no stored table: the server's version, a real 0");
        expectError(cache.get(), 4, NXT_ERR_NOT_FOUND, "no stored table: the server's is format 5");
        expectError(cache.get(), 5, NXT_ERR_NOT_FOUND, "no stored table and the fetch fails");
    }
    check(server.otherRequestCount() == 0, "no archive was requested");
    check(snapshot(dir) == before, "no file was created or changed");
}

// ---- the real cache ---------------------------------------------------------

// The table's container as stored, empty when there is none.
std::string readRawRow(const fs::path &file)
{
    std::string blob;
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_open_v2(utf8(file).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT data FROM cache_index", -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_blob(stmt, 0) != nullptr)
    {
        blob.assign(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                    static_cast<size_t>(sqlite3_column_bytes(stmt, 0)));
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return blob;
}

// The version field of a table, read without the library. Knows the game's container
// ("ZLB\1", size, zlib data) and the gzip one that nxtcache-mirror stores as served.
// nullopt for anything else, and for a table that is not format 6 or 7.
std::optional<int32_t> versionInBlob(const std::string &blob)
{
    const bool isGameContainer = blob.compare(0, 4, "ZLB\1") == 0;
    const size_t headerSize = isGameContainer ? 8 : 9;
    if (blob.size() <= headerSize || (!isGameContainer && blob[0] != 2))
    {
        return std::nullopt;
    }
    std::string input = blob.substr(headerSize);
    unsigned char head[5]{};
    z_stream stream{};
    stream.next_in = reinterpret_cast<Bytef *>(input.data());
    stream.avail_in = static_cast<uInt>(input.size());
    stream.next_out = head;
    stream.avail_out = sizeof(head);
    if (inflateInit2(&stream, MAX_WBITS + 32) != Z_OK)  // + 32: zlib or gzip
    {
        return std::nullopt;
    }
    inflate(&stream, Z_SYNC_FLUSH);
    inflateEnd(&stream);
    if (stream.avail_out != 0 || (head[0] != 6 && head[0] != 7))
    {
        return std::nullopt;
    }
    return static_cast<int32_t>(uint32_t{head[1]} << 24 | uint32_t{head[2]} << 16 | uint32_t{head[3]} << 8 | head[4]);
}

void testRealIndex(const fs::path &dir, int indexId)
{
    const std::string name = "index " + std::to_string(indexId);
    const std::optional<int32_t> want = versionInBlob(readRawRow(jcache(dir, indexId)));
    check(want.has_value(), name + ": the raw cache_index row holds a table with a version");
    if (!want)
    {
        return;
    }
    const CacheHandle cache = openLocal(dir);
    int32_t version = kPoison;
    const auto start = std::chrono::steady_clock::now();
    const nxt_result rc = nxt_index_version(cache.get(), indexId, &version);
    const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - start;
    check(rc == NXT_OK && version == *want, name + " -> NXT_OK, " + std::to_string(version) + ", the raw row's " +
                                                std::to_string(*want));
    std::printf("        first call on a new handle: %.2f ms\n", took.count());
}

int testRealCache(const fs::path &dir)
{
    if (!fs::exists(jcache(dir, kMapIndex)) || !fs::exists(jcache(dir, kGameValIndex)))
    {
        std::printf("SKIP: no js5-5.jcache / js5-67.jcache in %s\n", utf8(dir).c_str());
        return kExitSkip;
    }
    std::printf("real cache\n");
    testRealIndex(dir, kMapIndex);
    testRealIndex(dir, kGameValIndex);
    return 0;
}

fs::path cachePathFrom(int argc, char **argv)
{
    if (argc > 1)
    {
        return argv[1];
    }
    const char *env = std::getenv("NXTCACHE_TEST_CACHE");
    return env != nullptr ? env : R"(C:\ProgramData\Jagex\RuneScape)";
}

void testSynthetic(const fs::path &tmp)
{
    testVersions(tmp);
    testFormat5(tmp);
    testSeveralIndices(tmp);
    testEmptyGameVals(tmp);
    testArguments(tmp);
    testUnavailable(tmp);
    testDamaged(tmp);
    testHandleKeepsAnswer(tmp);
    testLive();
    testFallback(tmp);
}

}  // namespace

int main(int argc, char **argv)
{
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    std::random_device random;
    const fs::path tmp = fs::temp_directory_path() / ("nxtcache-iv-" + std::to_string(random()));
    fs::create_directories(tmp);
    testSynthetic(tmp);
    std::error_code ec;
    fs::remove_all(tmp, ec);

    const fs::path cacheDir = cachePathFrom(argc, argv);
    const int skipCode = cacheDir == "--offline" ? 0 : testRealCache(cacheDir);
    std::printf("\n%s: %d failure(s)\n", failures != 0 ? "FAIL" : (skipCode != 0 ? "SKIP" : "PASS"), failures);
    return failures != 0 ? 1 : skipCode;
}
