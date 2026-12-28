// nxtcache-mirror against a loopback fake JS5 server and temp folders (no network, no
// game cache). The server holds synthetic cache versions, records each request and can
// change version, drop a connection or refuse new ones at any request.
//
//   nxtcache-mirror-test                          run every case
//   nxtcache-mirror-test --die-at-write <n> <dir>  mirror version B, die at the n-th write
//   nxtcache-mirror-test --die-at-request <n> <dir>  mirror the big version, die at request n
//
// The last two are the child processes of the "killed" cases. They exit with
// kExitKilled, or with 0 if the run finished before it got that far.
// Exit codes: 0 all checks passed, 1 a check failed.

#include "core/RSCache.h"
#include "gzip/compress.hpp"
#include "mirror/Mirror.h"
#include "mirror/MirrorCli.h"
// RSCache's destructor needs the JS5 types it owns by unique_ptr complete.
#include "network/Js5Config.h"
#include "network/Js5Socket.h"

#include <sqlite3.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <sstream>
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
#include <sys/wait.h>
#include <unistd.h>
using SOCKET = int;
constexpr SOCKET INVALID_SOCKET = -1;
inline int closesocket(SOCKET s)
{
    return ::close(s);
}
#endif

namespace
{

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
using FileKey = std::pair<int, int>;  // (major, minor) of a JS5 request
using Requests = std::vector<FileKey>;

#ifdef _WIN32
constexpr int kShutBoth = SD_BOTH;
constexpr int kSendFlags = 0;
#else
constexpr int kShutBoth = SHUT_RDWR;
constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

constexpr int kMaster = 255;
constexpr int kExitKilled = 9;
constexpr FileKey kMasterFile{kMaster, kMaster};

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

std::string text(const Requests &requests)
{
    std::string out;
    for (const auto &[major, minor] : requests)
    {
        out += "(" + std::to_string(major) + "," + std::to_string(minor) + ")";
    }
    return out.empty() ? "none" : out;
}

void checkRequests(const Requests &actual, const Requests &expected, const std::string &what)
{
    check(actual == expected, what + ": requested " + text(actual) +
                                  (actual == expected ? "" : ", expected " + text(expected)));
}

// --- synthetic cache versions -------------------------------------------------

void putU16(Bytes &out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void putU32(Bytes &out, uint32_t value)
{
    putU16(out, value >> 16);
    putU16(out, value & 0xFFFF);
}

void append(Bytes &out, const Bytes &more)
{
    out.insert(out.end(), more.begin(), more.end());
}

uint32_t crcOf(const Bytes &bytes)
{
    return static_cast<uint32_t>(crc32(0, bytes.data(), static_cast<uInt>(bytes.size())));
}

Bytes rawContainer(const Bytes &data)
{
    Bytes out{0};
    putU32(out, static_cast<uint32_t>(data.size()));
    append(out, data);
    return out;
}

Bytes gzipContainer(const Bytes &data)
{
    const std::string packed = gzip::compress(reinterpret_cast<const char *>(data.data()), data.size());
    Bytes out{2};
    putU32(out, static_cast<uint32_t>(packed.size()));
    putU32(out, static_cast<uint32_t>(data.size()));
    out.insert(out.end(), packed.begin(), packed.end());
    return out;
}

using Files = std::vector<std::string>;           // contents of files 0, 1, ...
using Content = std::map<int, std::map<int, Files>>;  // index -> archive -> files

// Network layout: the files, then the size of each as a difference, then the chunk count.
Bytes archivePayload(const Files &files)
{
    Bytes out;
    for (const std::string &file : files)
    {
        out.insert(out.end(), file.begin(), file.end());
    }
    if (files.size() > 1)
    {
        uint32_t previous = 0;
        for (const std::string &file : files)
        {
            const auto size = static_cast<uint32_t>(file.size());
            putU32(out, size - previous);
            previous = size;
        }
        out.push_back(1);
    }
    return out;
}

// What the server answers in one cache version, and what the files hold.
struct Version
{
    Content content;
    std::map<FileKey, Bytes> served;
};

struct Sizes
{
    uint32_t compressed;  // of the whole container
    uint32_t uncompressed;
};

// Without `sizes`, the table does not have any.
Bytes referenceTable(uint32_t version, const std::map<int, Files> &archives, const std::map<int, Bytes> &containers,
                     const std::map<int, Sizes> *sizes = nullptr)
{
    Bytes out{7};
    putU32(out, version);
    out.push_back(sizes ? 4 : 0);
    putU16(out, static_cast<uint32_t>(archives.size()));
    int previous = 0;
    for (const auto &[id, files] : archives)
    {
        putU16(out, static_cast<uint32_t>(id - previous));
        previous = id;
    }
    for (const auto &[id, container] : containers)
    {
        putU32(out, crcOf(container));
    }
    for (const auto &[id, files] : sizes ? archives : std::map<int, Files>{})
    {
        putU32(out, sizes->at(id).compressed);
        putU32(out, sizes->at(id).uncompressed);
    }
    for (size_t i = 0; i < archives.size(); i++)
    {
        putU32(out, version);
    }
    for (const auto &[id, files] : archives)
    {
        putU16(out, static_cast<uint32_t>(files.size()));
    }
    for (const auto &[id, files] : archives)
    {
        for (size_t i = 0; i < files.size(); i++)
        {
            putU16(out, i == 0 ? 0 : 1);
        }
    }
    return out;
}

// With `otherSizes`, the tables have sizes: the real ones, except for the archives in it.
Version makeVersion(uint32_t number, const Content &content, const std::map<FileKey, Sizes> *otherSizes = nullptr)
{
    Version version{content, {}};
    const int indexCount = content.rbegin()->first + 1;
    Bytes master{static_cast<uint8_t>(indexCount)};
    master.resize(1 + static_cast<size_t>(indexCount) * 80);
    for (const auto &[index, archives] : content)
    {
        std::map<int, Bytes> containers;
        std::map<int, Sizes> sizes;
        for (const auto &[id, files] : archives)
        {
            const Bytes payload = archivePayload(files);
            containers[id] = id % 2 == 0 ? rawContainer(payload) : gzipContainer(payload);
            version.served[{index, id}] = containers[id];
            sizes[id] = {static_cast<uint32_t>(containers[id].size()), static_cast<uint32_t>(payload.size())};
            if (otherSizes && otherSizes->contains({index, id}))
            {
                sizes[id] = otherSizes->at({index, id});
            }
        }
        const Bytes table = gzipContainer(referenceTable(number, archives, containers, otherSizes ? &sizes : nullptr));
        version.served[{kMaster, index}] = table;
        Bytes crc;
        putU32(crc, crcOf(table));
        std::copy(crc.begin(), crc.end(), master.begin() + 1 + static_cast<std::ptrdiff_t>(index) * 80);
    }
    version.served[kMasterFile] = rawContainer(master);
    return version;
}

// Index 2: archive 1 changes from A to B, 3 is added, 7 is removed and the others stay.
// Index 5: archive 4 changes, 0 stays. Archive 8 takes several network blocks.
Content contentA()
{
    return {{2, {{0, {"zero"}}, {1, {"one", "uno", ""}}, {2, {"two"}}, {7, {"gone", "in B"}},
                 {8, {std::string(250000, 'x')}}, {9, {"nine", "neuf"}}}},
            {5, {{0, {"five zero"}}, {4, {"five four"}}}}};
}

Content contentB()
{
    Content content = contentA();
    content[2][1] = {"ONE", "uno", "drei", "four"};
    content[2][3] = {"new", "archive"};
    content[2].erase(7);
    content[5][4] = {"FIVE FOUR"};
    return content;
}

const Version &versionA()
{
    static const Version version = makeVersion(100, contentA());
    return version;
}

const Version &versionB()
{
    static const Version version = makeVersion(200, contentB());
    return version;
}

// More archives than the mirror commits at once (500).
constexpr int kBigArchives = 1100;

const Version &versionBig()
{
    static const Version version = []
    {
        Content content;
        for (int id = 0; id < kBigArchives; id++)
        {
            content[2][id] = {"archive " + std::to_string(id)};
        }
        return makeVersion(300, content);
    }();
    return version;
}

// --- fake server --------------------------------------------------------------

class FakeJs5Server
{
public:
    enum class Reply
    {
        Full,
        CutShort,  // half of the file, then the connection is closed
    };

    // Runs before the n-th request (from 1) is answered. It may change `serving`,
    // `isRefusing` and `refusalsLeft`.
    using Hook = std::function<Reply(FakeJs5Server &, int number, FileKey file)>;

    const Version *serving;
    bool isRefusing = false;  // answers each handshake with "wrong version"
    int refusalsLeft = 0;     // the same, for this many handshakes

    explicit FakeJs5Server(const Version &version, Hook hook = {}) : serving(&version), hook(std::move(hook))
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
        acceptor = std::jthread([this]() { acceptLoop(); });
    }

    ~FakeJs5Server()
    {
        isStopping = true;
        // shutdown() before close: on Linux, close() alone does not wake a thread that
        // is blocked in accept() or recv(). The client closes its own connection.
        shutdown(listener, kShutBoth);
        closesocket(listener);
    }

    FakeJs5Server(const FakeJs5Server &) = delete;
    FakeJs5Server &operator=(const FakeJs5Server &) = delete;

    // Only while no client is connected.
    [[nodiscard]] const Requests &requests() const { return log; }
    [[nodiscard]] int connectionCount() const { return connections; }

    [[nodiscard]] js5::ServerConfig config() const
    {
        js5::ServerConfig config;
        config.key = std::string(32, 'k');
        config.serverVersionMajor = 947;
        config.endpoint = "127.0.0.1";
        config.port = port;
        config.connectTimeoutMs = 5000;
        config.ioTimeoutMs = 10000;
        return config;
    }

private:
    // The mirror has one connection at a time, so one thread serves them in turn.
    void acceptLoop()
    {
        while (!isStopping)
        {
            const SOCKET s = accept(listener, nullptr, nullptr);
            if (s == INVALID_SOCKET)
            {
                return;
            }
            connections++;
            serve(s);
            shutdown(s, kShutBoth);
            closesocket(s);
        }
    }

    static bool receive(SOCKET s, Bytes &out, size_t size)
    {
        out.resize(size);
        size_t got = 0;
        while (got < size)
        {
            const int r = recv(s, reinterpret_cast<char *>(out.data() + got), static_cast<int>(size - got), 0);
            if (r <= 0)
            {
                return false;
            }
            got += static_cast<size_t>(r);
        }
        return true;
    }

    static void sendAll(SOCKET s, const Bytes &bytes)
    {
        size_t sent = 0;
        while (sent < bytes.size())
        {
            const int r = send(s, reinterpret_cast<const char *>(bytes.data() + sent),
                               static_cast<int>(bytes.size() - sent), kSendFlags);
            if (r <= 0)
            {
                return;
            }
            sent += static_cast<size_t>(r);
        }
    }

    void serve(SOCKET s)
    {
        Bytes in;
        if (!receive(s, in, 44))
        {
            return;
        }
        const bool isRefused = isRefusing || refusalsLeft > 0;
        refusalsLeft -= refusalsLeft > 0 ? 1 : 0;
        sendAll(s, {static_cast<uint8_t>(isRefused ? 6 : 0)});
        if (isRefused || !receive(s, in, 20))
        {
            return;
        }
        while (receive(s, in, 10))
        {
            const FileKey file{in[1], in[2] << 24 | in[3] << 16 | in[4] << 8 | in[5]};
            log.push_back(file);
            const Reply reply = hook ? hook(*this, static_cast<int>(log.size()), file) : Reply::Full;
            const auto found = serving->served.find(file);
            if (isRefusing || refusalsLeft > 0 || found == serving->served.end())
            {
                return;
            }
            Bytes out = framed(file, found->second);
            if (reply == Reply::CutShort)
            {
                out.resize(out.size() / 2);
            }
            sendAll(s, out);
            if (reply == Reply::CutShort)
            {
                return;
            }
        }
    }

    // Blocks of 102400 bytes, each of which starts with the 5 bytes that name the file.
    static Bytes framed(FileKey file, const Bytes &container)
    {
        constexpr size_t kBlockData = 102400 - 5;
        Bytes out;
        for (size_t at = 0; at < container.size(); at += kBlockData)
        {
            out.push_back(static_cast<uint8_t>(file.first));
            putU32(out, static_cast<uint32_t>(file.second));
            const size_t end = std::min(at + kBlockData, container.size());
            out.insert(out.end(), container.begin() + static_cast<std::ptrdiff_t>(at),
                       container.begin() + static_cast<std::ptrdiff_t>(end));
        }
        return out;
    }

    Hook hook;
    Requests log;
    std::atomic<int> connections{0};
    std::atomic<bool> isStopping{false};
    SOCKET listener{INVALID_SOCKET};
    int port{0};
    std::jthread acceptor;  // declared last: joined first
};

using Reply = FakeJs5Server::Reply;

// The version changes after the reply to `after`: an update in the middle of a run.
FakeJs5Server::Hook updateAfter(FileKey after, const Version &next)
{
    return [after, &next, isDue = false](FakeJs5Server &server, int, FileKey file) mutable
    {
        if (isDue)
        {
            server.serving = &next;
        }
        isDue = isDue || file == after;
        return Reply::Full;
    };
}

// The server goes away for good at request `number`.
FakeJs5Server::Hook refuseFrom(int number)
{
    return [number](FakeJs5Server &server, int current, FileKey)
    {
        server.isRefusing = current >= number;
        return Reply::Full;
    };
}

// --- mirror runs and what they leave on disk ------------------------------------

class TempDir
{
public:
    const fs::path path;

    explicit TempDir(const std::string &name) : path(create(name)) {}

    ~TempDir()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;

private:
    // Several runs of this test at once may ask for the same name: only one of them gets it.
    static fs::path create(const std::string &name)
    {
        while (true)
        {
            const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
            fs::path dir = fs::temp_directory_path() / ("nxtcache-mirror-" + name + "-" + std::to_string(now));
            if (fs::create_directory(dir))
            {
                return dir;
            }
        }
    }
};

struct Outcome
{
    MirrorStats stats;
    std::string error;  // empty if the run did not throw
    std::string output;
};

// Collects what the mirror prints, which would hide the results of the checks.
class CapturedOutput
{
public:
    CapturedOutput() : previousOut(std::cout.rdbuf(text.rdbuf())), previousErr(std::cerr.rdbuf(errors.rdbuf())) {}
    ~CapturedOutput()
    {
        std::cout.rdbuf(previousOut);
        std::cerr.rdbuf(previousErr);
    }
    CapturedOutput(const CapturedOutput &) = delete;
    CapturedOutput &operator=(const CapturedOutput &) = delete;

    std::ostringstream text;  // standard output
    std::ostringstream errors;

private:
    std::streambuf *previousOut;
    std::streambuf *previousErr;
};

Outcome mirror(const FakeJs5Server &server, const fs::path &dir, std::vector<int> indices = {2, 5})
{
    Outcome out;
    CapturedOutput captured;
    try
    {
        out.stats = runMirror({dir.string(), std::move(indices), 0}, server.config());
    }
    catch (const std::exception &e)
    {
        out.error = e.what();
    }
    out.output = captured.text.str() + captured.errors.str();
    return out;
}

void mirrorAll(const Version &version, const fs::path &dir, std::vector<int> indices = {2, 5})
{
    const FakeJs5Server server(version);
    const Outcome outcome = mirror(server, dir, std::move(indices));
    if (!outcome.error.empty() || outcome.stats.isRerunNeeded())
    {
        throw std::runtime_error("test setup: a plain mirror run failed: " + outcome.error + "\n" + outcome.output);
    }
}

fs::path indexFile(const fs::path &dir, int index)
{
    return dir / ("js5-" + std::to_string(index) + ".jcache");
}

void execute(const fs::path &file, const std::string &sql)
{
    sqlite3 *db = nullptr;
    const bool isOk = sqlite3_open(file.string().c_str(), &db) == SQLITE_OK &&
                      sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    const std::string error = isOk ? "" : sqlite3_errmsg(db);
    sqlite3_close(db);
    if (!isOk)
    {
        throw std::runtime_error("test: " + sql + ": " + error);
    }
}

Bytes readFile(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

void writeFile(const fs::path &file, const Bytes &bytes)
{
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

fs::path withSuffix(fs::path file, const char *suffix)
{
    file += suffix;
    return file;
}

enum class KilledWhile
{
    Writing,     // changed pages are in the file, the transaction is still open
    Committing,  // the commit has written the first page and nothing else
};

// Leaves the file as a process does that is killed during `sql`, with a pending journal.
// `sql` must change more than fits in the small page cache.
void leavePendingWrite(const fs::path &file, const std::string &sql, KilledWhile when)
{
    constexpr std::ptrdiff_t kPage = 4096;
    const Bytes before = readFile(file);
    sqlite3 *db = nullptr;
    sqlite3_open(file.string().c_str(), &db);
    const bool hasBegun =
        sqlite3_exec(db, ("PRAGMA cache_size=5; BEGIN; " + sql).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    const Bytes journal = readFile(withSuffix(file, "-journal"));
    Bytes left = readFile(file);
    if (when == KilledWhile::Committing)
    {
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        const Bytes after = readFile(file);
        left = before;
        std::copy(after.begin(), after.begin() + kPage, left.begin());
    }
    sqlite3_close(db);
    writeFile(file, left);
    writeFile(withSuffix(file, "-journal"), journal);
    if (!hasBegun || journal.empty() || left == before)
    {
        throw std::runtime_error("test setup: no pending write in " + file.string());
    }
}

// Every row of `table`. Also rolls back what a killed run left half written.
std::map<int, Bytes> rows(const fs::path &file, const std::string &table)
{
    std::map<int, Bytes> out;
    if (!fs::exists(file))
    {
        return out;
    }
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    sqlite3_open(file.string().c_str(), &db);
    // No such table: the run was killed before it created one.
    if (sqlite3_prepare_v2(db, ("SELECT key, data FROM " + table).c_str(), -1, &stmt, nullptr) == SQLITE_OK)
    {
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            const auto *data = static_cast<const uint8_t *>(sqlite3_column_blob(stmt, 1));
            out[sqlite3_column_int(stmt, 0)] = Bytes(data, data + sqlite3_column_bytes(stmt, 1));
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return out;
}

// The archives that the stored table lists and that are not as in the version of that
// table. That version is the one that serves the same table.
std::string mismatches(const fs::path &dir, int index, const std::vector<const Version *> &versions)
{
    const std::map<int, Bytes> archives = rows(indexFile(dir, index), "cache");
    const std::map<int, Bytes> tables = rows(indexFile(dir, index), "cache_index");
    if (tables.empty())
    {
        return archives.empty() ? "" : "archives without a table";
    }
    for (const Version *version : versions)
    {
        const auto table = version->served.find({kMaster, index});
        if (table == version->served.end() || table->second != tables.begin()->second)
        {
            continue;
        }
        std::string out;
        for (const auto &[id, container] : archives)
        {
            const auto expected = version->served.find({index, id});
            if (expected != version->served.end() && expected->second != container)
            {
                out += " " + std::to_string(id);
            }
        }
        return out;
    }
    return "a table of no version";
}

void checkInvariant(const fs::path &dir, const std::string &when)
{
    for (int index : {2, 5})
    {
        const std::string wrong = mismatches(dir, index, {&versionA(), &versionB(), &versionBig()});
        check(wrong.empty(), when + ": the stored archives of index " + std::to_string(index) +
                                 " match the stored table" + (wrong.empty() ? "" : ", WRONG:" + wrong));
    }
}

// The index holds the version's table and its archives, all of them and nothing else.
void checkIndexIs(const fs::path &dir, int index, const Version &version, const std::string &what)
{
    std::map<int, Bytes> expected;
    for (const auto &[file, container] : version.served)
    {
        if (file.first == index)
        {
            expected[file.second] = container;
        }
    }
    const std::string name = what + ": index " + std::to_string(index);
    check(rows(indexFile(dir, index), "cache_index") ==
              std::map<int, Bytes>{{index, version.served.at({kMaster, index})}},
          name + " has the table of the version");
    check(rows(indexFile(dir, index), "cache") == expected, name + " has exactly the archives of the version");
}

void checkMasterIs(const fs::path &dir, const Version &version, const std::string &what)
{
    check(rows(indexFile(dir, kMaster), "cache_index") ==
              std::map<int, Bytes>{{kMaster, version.served.at(kMasterFile)}},
          what + ": the stored master table is the one of the version");
}

void checkFilesReadBack(const fs::path &dir, const Version &version)
{
    RSCache cache(dir.string());
    bool isEqual = true;
    size_t count = 0;
    for (const auto &[index, archives] : version.content)
    {
        isEqual = isEqual && cache.archiveIds(index).size() == archives.size();
        for (const auto &[id, files] : archives)
        {
            Archive &archive = cache.archive(index, id);
            for (size_t i = 0; i < files.size(); i++)
            {
                const RSBuffer data = archive.readFile(static_cast<int>(i));
                const std::string stored = data.buffer ? std::string(data.buffer + data.readPosition,
                                                                     data.buffer + data.writePosition)
                                                       : std::string();
                isEqual = isEqual && stored == files[i];
                count++;
            }
        }
    }
    check(isEqual, "the library's reader returns all " + std::to_string(count) + " files of the version");
}

void checkComplete(const fs::path &dir, const Version &version, const std::string &what)
{
    checkMasterIs(dir, version, what);
    checkIndexIs(dir, 2, version, what);
    checkIndexIs(dir, 5, version, what);
    checkFilesReadBack(dir, version);
}

void checkSaysRerun(const Outcome &outcome, bool isExpected, const std::string &what)
{
    check(outcome.error.empty() && outcome.stats.isRerunNeeded() == isExpected &&
              (outcome.output.find("un the same command again") != std::string::npos) == isExpected,
          what + (isExpected ? " says that a rerun is needed" : " says nothing of a rerun") +
              (outcome.error.empty() ? "" : ", THREW: " + outcome.error));
}

// Name and bytes of every file in the folder.
std::map<std::string, Bytes> snapshot(const fs::path &dir)
{
    std::map<std::string, Bytes> out;
    for (const auto &entry : fs::directory_iterator(dir))
    {
        out[entry.path().filename().string()] = readFile(entry.path());
    }
    return out;
}

// --- cases ----------------------------------------------------------------------

void interruptAtArchive7(const fs::path &dir)
{
    const FakeJs5Server server(versionA(),
                               [](FakeJs5Server &self, int, FileKey file)
                               {
                                   self.isRefusing = self.isRefusing || file == FileKey{2, 7};
                                   return Reply::Full;
                               });
    mirror(server, dir);
    const std::map<int, Bytes> stored = rows(indexFile(dir, 2), "cache");
    check(stored.size() == 3 && stored.contains(0) && stored.contains(1) && stored.contains(2),
          "the interrupted run stored archives 0, 1 and 2");
    checkInvariant(dir, "before the resume");
}

void resumedAfterUpdate()
{
    const TempDir dir("update");
    interruptAtArchive7(dir.path);
    const FakeJs5Server server(versionB());
    checkSaysRerun(mirror(server, dir.path), false, "the resumed run");
    checkComplete(dir.path, versionB(), "resumed at B");
    checkRequests(server.requests(),
                  {kMasterFile, {kMaster, 2}, {2, 1}, {2, 3}, {2, 8}, {2, 9}, {kMaster, 5}, {5, 0}, {5, 4}},
                  "archives 0 and 2 are kept");
}

void completeThenUpdated()
{
    const TempDir dir("complete-update");
    mirrorAll(versionA(), dir.path);
    const FakeJs5Server server(versionB());
    checkSaysRerun(mirror(server, dir.path), false, "the run after the update");
    checkComplete(dir.path, versionB(), "updated to B");
    checkRequests(server.requests(), {kMasterFile, {kMaster, 2}, {2, 1}, {2, 3}, {kMaster, 5}, {5, 4}},
                  "only new and changed archives");
}

void resumedWithoutUpdate()
{
    const TempDir dir("resume");
    interruptAtArchive7(dir.path);
    const std::map<int, Bytes> before = rows(indexFile(dir.path, 2), "cache");
    const FakeJs5Server server(versionA());
    const Outcome outcome = mirror(server, dir.path);
    checkSaysRerun(outcome, false, "the resumed run");
    check(outcome.stats.skipped == 3 && outcome.stats.downloaded == 5, "3 archives skipped, 5 downloaded");
    checkComplete(dir.path, versionA(), "resumed at A");
    const std::map<int, Bytes> after = rows(indexFile(dir.path, 2), "cache");
    check(std::includes(after.begin(), after.end(), before.begin(), before.end()),
          "the bytes stored before are unchanged");
    checkRequests(server.requests(),
                  {kMasterFile, {kMaster, 2}, {2, 7}, {2, 8}, {2, 9}, {kMaster, 5}, {5, 0}, {5, 4}},
                  "only missing archives");
}

void runAgainWhenComplete()
{
    const TempDir dir("again");
    mirrorAll(versionA(), dir.path);
    const auto before = snapshot(dir.path);
    const FakeJs5Server server(versionA());
    checkSaysRerun(mirror(server, dir.path), false, "the second run");
    checkRequests(server.requests(), {kMasterFile, {kMaster, 2}, {kMaster, 5}}, "no archive");
    check(snapshot(dir.path) == before, "every file is unchanged, byte for byte");
}

void connectionCutInsideFile()
{
    const TempDir dir("cut");
    const FakeJs5Server server(versionA(), [](FakeJs5Server &, int number, FileKey)
                               { return number == 2 || number == 7 ? Reply::CutShort : Reply::Full; });
    checkSaysRerun(mirror(server, dir.path), false, "a run with two cut connections");
    check(server.connectionCount() == 3, "it reconnected twice");
    checkComplete(dir.path, versionA(), "after two cuts");
}

void damagedArchiveIsReplaced()
{
    const TempDir dir("damaged");
    mirrorAll(versionA(), dir.path);
    execute(indexFile(dir.path, 2), "UPDATE cache SET data = x'0000000001FF' WHERE key = 2");
    const FakeJs5Server server(versionA());
    mirror(server, dir.path);
    checkRequests(server.requests(), {kMasterFile, {kMaster, 2}, {2, 2}, {kMaster, 5}}, "only the damaged archive");
    checkComplete(dir.path, versionA(), "repaired");
}

void rerunReaches(const fs::path &dir, const Version &version)
{
    const FakeJs5Server server(version);
    checkSaysRerun(mirror(server, dir), false, "the rerun");
    checkComplete(dir, version, "after the rerun");
}

// The table is A's. `after` is the last file that is still served from A.
void updatedDuringRun(FileKey after, const std::vector<int> &expectedChanged, bool hadCache)
{
    const TempDir dir("during");
    if (hadCache)
    {
        mirrorAll(makeVersion(50, {{2, {{0, {"older"}}, {1, {"older"}}}}, {5, {{0, {"older"}}}}}), dir.path);
    }
    const FakeJs5Server server(versionA(), updateAfter(after, versionB()));
    const Outcome outcome = mirror(server, dir.path);
    checkInvariant(dir.path, "updated after " + text({after}));
    const std::map<int, Bytes> stored = rows(indexFile(dir.path, 2), "cache");
    for (int id : expectedChanged)
    {
        check(!stored.contains(id), "archive " + std::to_string(id) + " of B is not stored under the table of A");
    }
    checkSaysRerun(outcome, true, "the run");
    const Requests &log = server.requests();
    check(std::count(log.begin(), log.end(), FileKey{2, 1}) == 1, "a changed archive is requested once");
    rerunReaches(dir.path, versionB());
}

void updatedBetweenTableAndArchives()
{
    updatedDuringRun({kMaster, 2}, {1}, false);
    updatedDuringRun({kMaster, 2}, {1}, true);
}

void updatedBetweenArchives()
{
    // The server no longer has archive 7, so that download fails.
    updatedDuringRun({2, 0}, {1, 7}, false);
}

void updatedBetweenIndices()
{
    const TempDir dir("indices");
    const FakeJs5Server server(versionA(), updateAfter({2, 9}, versionB()));
    const Outcome outcome = mirror(server, dir.path);
    checkIndexIs(dir.path, 2, versionA(), "before the update");
    checkIndexIs(dir.path, 5, versionB(), "after the update");
    check(outcome.stats.otherVersions == std::vector<int>{5}, "index 5 is reported as another version");
    checkSaysRerun(outcome, true, "the run");
    rerunReaches(dir.path, versionB());
}

// Every stored table is of the master table's version: only the archives give it away.
void updatedAfterLastTable()
{
    const TempDir dir("last");
    const FakeJs5Server server(versionA(), updateAfter({kMaster, 5}, versionB()));
    const Outcome outcome = mirror(server, dir.path);
    checkInvariant(dir.path, "updated after the last table");
    check(outcome.stats.changed == 1 && outcome.stats.failed == 0 && outcome.stats.otherVersions.empty(),
          "one changed archive and nothing else is reported");
    checkSaysRerun(outcome, true, "the run");
    rerunReaches(dir.path, versionB());
}

void someIndicesOnly()
{
    const TempDir dir("some");
    mirrorAll(versionA(), dir.path);
    const FakeJs5Server server(versionB());
    const Outcome outcome = mirror(server, dir.path, {5});
    checkMasterIs(dir.path, versionB(), "only index 5 mirrored");
    checkIndexIs(dir.path, 5, versionB(), "only index 5 mirrored");
    checkIndexIs(dir.path, 2, versionA(), "left out");
    check(outcome.stats.otherVersions == std::vector<int>{2}, "index 2 is reported as another version");
    check(outcome.output.find("another version than index 2.") != std::string::npos, "the output names index 2");
    checkSaysRerun(outcome, false, "the run, which a rerun would not change,");

    Content content = contentA();
    content[2][0] = {"changed"};
    content[5][0] = {"changed"};
    content[8][0] = {"new index"};
    const Version versionC = makeVersion(400, content);
    const FakeJs5Server serverC(versionC);
    check(mirror(serverC, dir.path, {8}).stats.otherVersions == std::vector<int>{2, 5},
          "with only index 8 mirrored, both others are reported");
}

// `number`: 1 is the master table, 2 the first reference table.
void tableFetchFails(int number)
{
    const TempDir dir("offline");
    mirrorAll(versionA(), dir.path);
    const auto before = snapshot(dir.path);
    const FakeJs5Server server(versionB(), refuseFrom(number));
    const Outcome outcome = mirror(server, dir.path);
    check(!outcome.error.empty(), "the run fails: " + outcome.error);
    check(snapshot(dir.path) == before, "every file is unchanged, byte for byte");
    rerunReaches(dir.path, versionB());
}

void networkFailures()
{
    std::printf(" on the master table\n");
    tableFetchFails(1);
    std::printf(" on a reference table\n");
    tableFetchFails(2);
}

// Indices 0, 1, 3 and 4 are not in use: their CRC in the master table is 0, and the
// server closes the connection when it is asked for their tables.
void unusedIndices()
{
    const TempDir dir("full");
    {
        const FakeJs5Server server(versionA());
        const Outcome outcome = mirror(server, dir.path, {});
        checkSaysRerun(outcome, false, "a full run");
        checkComplete(dir.path, versionA(), "full run");
        check(outcome.output.find("leaving out 4 indices that the game does not use: 0,1,3,4\n") != std::string::npos,
              "the output names the indices left out");
        check(!fs::exists(indexFile(dir.path, 0)), "there is no file for index 0");
        check(server.connectionCount() == 1, "the server never had to close the connection");
    }
    {
        const FakeJs5Server server(versionB());
        checkSaysRerun(mirror(server, dir.path, {}), false, "a full run after an update");
        checkComplete(dir.path, versionB(), "full run after an update");
        checkRequests(server.requests(), {kMasterFile, {kMaster, 2}, {2, 1}, {2, 3}, {kMaster, 5}, {5, 4}},
                      "only new and changed archives");
    }
    const auto before = snapshot(dir.path);
    for (int index : {0, 6, kMaster, -1})
    {
        const FakeJs5Server server(versionA());
        const Outcome outcome = mirror(server, dir.path, {2, index});
        check(outcome.error == "the game has no index " + std::to_string(index) + "; the ones it has are 2,5",
              "--indices 2," + std::to_string(index) + " fails: " + outcome.error);
        checkRequests(server.requests(), {kMasterFile}, "nothing else");
    }
    check(snapshot(dir.path) == before, "every file is unchanged, byte for byte");
}

// Without the CRCs nothing may be left out: the run tries index 0 and fails.
void shortMasterTable()
{
    const TempDir dir("short");
    Version version = versionA();
    Bytes &master = version.served.at(kMasterFile);
    master = rawContainer(Bytes(master.begin() + 5, master.end() - 1));
    {
        const FakeJs5Server server(version);
        const Outcome outcome = mirror(server, dir.path, {});
        check(!outcome.error.empty(), "a full run fails: " + outcome.error);
        const Requests &log = server.requests();
        check(log.size() > 1 && log[1] == FileKey{kMaster, 0}, "it asked for index 0");
    }
    const FakeJs5Server server(version);
    const Outcome outcome = mirror(server, dir.path);
    check(outcome.error.empty() && outcome.output.find("shorter than expected") != std::string::npos,
          "selected indices are mirrored, and the output says what is not checked");
    checkComplete(dir.path, version, "selected indices");
}

void droppedIndex()
{
    for (const bool hasLaterIndex : {true, false})
    {
        std::printf(" %s\n", hasLaterIndex ? "listed with CRC 0" : "past the end of the master table");
        const TempDir dir("dropped");
        mirrorAll(versionA(), dir.path);
        Content content = contentB();
        content.erase(5);
        if (hasLaterIndex)
        {
            content[7][0] = {"new index"};
        }
        const Version version = makeVersion(500, content);
        const FakeJs5Server server(version);
        const Outcome outcome = mirror(server, dir.path, {});
        checkSaysRerun(outcome, false, "the run, which a rerun would not change,");
        checkIndexIs(dir.path, 2, version, "updated");
        checkIndexIs(dir.path, 5, versionA(), "kept");
        check(outcome.stats.dropped == std::vector<int>{5} &&
                  outcome.output.find("the master table of this run has no index 5.") != std::string::npos,
              "index 5 is reported");
    }
}

void damagedTable()
{
    const TempDir dir("table");
    mirrorAll(versionA(), dir.path);
    const auto before = snapshot(dir.path);
    Version broken = versionB();
    Bytes table = referenceTable(200, {{0, {"x"}}, {1, {"y"}}}, {{0, {1}}, {1, {2}}});
    table.resize(table.size() - 6);
    broken.served[{kMaster, 2}] = rawContainer(table);
    const FakeJs5Server server(broken);
    const Outcome outcome = mirror(server, dir.path);
    check(!outcome.error.empty(), "the run fails: " + outcome.error);
    check(snapshot(dir.path) == before, "every file is unchanged, byte for byte");
}

// What a game update does when it changes the build: this one is refused from then on.
void serverRefusesForGood()
{
    const TempDir dir("refused");
    {
        const FakeJs5Server server(versionBig(), refuseFrom(3 + 600));
        const Outcome outcome = mirror(server, dir.path, {2});
        check(!outcome.error.empty(), "the run stops: " + outcome.error);
        check(server.connectionCount() < 200, "after " + std::to_string(server.connectionCount()) +
                                                  " connections, not after all " + std::to_string(kBigArchives) +
                                                  " archives");
        check(rows(indexFile(dir.path, 2), "cache").size() == 600, "the 600 archives it had are stored");
    }
    mirrorAll(versionBig(), dir.path, {2});
    checkIndexIs(dir.path, 2, versionBig(), "resumed");
}

// Failures of single archives, and outages that end, leave the rest of the run alone.
void failuresThatDoNotStop()
{
    std::printf(" the server does not have 25 archives in a row\n");
    {
        const TempDir dir("lacks");
        Version lacking = versionBig();
        for (int id = 100; id < 125; id++)
        {
            lacking.served.erase({2, id});
        }
        const FakeJs5Server server(lacking);
        const Outcome outcome = mirror(server, dir.path, {2});
        checkSaysRerun(outcome, true, "the run");
        check(outcome.stats.failed == 25 && outcome.stats.downloaded == kBigArchives - 25,
              "25 archives failed, all others are stored");
    }
    std::printf(" two outages of 15 archives each\n");
    {
        const TempDir dir("outages");
        // The archive that is cut off uses up 5 more attempts, each one after it 6.
        const FakeJs5Server server(versionBig(),
                                   [](FakeJs5Server &self, int number, FileKey)
                                   {
                                       self.refusalsLeft = number == 100 || number == 300 ? 5 + 15 * 6 : 0;
                                       return Reply::Full;
                                   });
        const Outcome outcome = mirror(server, dir.path, {2});
        checkSaysRerun(outcome, true, "the run");
        check(outcome.stats.failed == 32 && outcome.stats.downloaded == kBigArchives - 32,
              "32 archives failed, all others are stored");
    }
}

// sqlite refuses one statement of the update. All of it must be undone.
void sqliteCallFails()
{
    for (const std::string statement : {"DELETE ON cache", "INSERT ON cache_index", "INSERT ON cache"})
    {
        const TempDir dir("sqlite");
        mirrorAll(versionA(), dir.path);
        execute(indexFile(dir.path, 2),
                "CREATE TRIGGER refuse BEFORE " + statement + " BEGIN SELECT RAISE(ABORT, 'refused by the test'); END");
        const FakeJs5Server server(versionB());
        const Outcome outcome = mirror(server, dir.path);
        check(outcome.error.find("refused by the test") != std::string::npos,
              "no " + statement + ": the run fails: " + outcome.error);
        checkInvariant(dir.path, "no " + statement);
        execute(indexFile(dir.path, 2), "DROP TRIGGER refuse");
        rerunReaches(dir.path, versionB());
    }
}

const std::string kGameColumns = "(KEY INTEGER PRIMARY KEY,DATA BLOB,VERSION INTEGER,CRC INTEGER)";

void createGameFile(const fs::path &file)
{
    execute(file, "CREATE TABLE cache" + kGameColumns + "; CREATE TABLE cache_index" + kGameColumns +
                      "; INSERT INTO cache VALUES(0, x'5A4C4201', 1, 2)"
                      "; INSERT INTO cache_index VALUES(1, x'5A4C4201', 1, 2)");
}

void checkRefused(const fs::path &dir, const std::string &what)
{
    const auto before = snapshot(dir);
    const FakeJs5Server server(versionA());
    const Outcome outcome = mirror(server, dir);
    check(outcome.error.find("refusing") != std::string::npos, what + ": " + outcome.error);
    check(snapshot(dir) == before, what + ": every file is unchanged, byte for byte, and none is added");
    check(server.connectionCount() == 0, what + ": the server was not contacted");
}

const std::string kBigWrite = "UPDATE cache SET data = zeroblob(200000);"
                              "INSERT INTO cache(key, data) VALUES(1001, randomblob(200000))";

void pendingGameFileIsRefused()
{
    for (KilledWhile when : {KilledWhile::Writing, KilledWhile::Committing})
    {
        const std::string what = when == KilledWhile::Writing ? "killed while writing" : "killed while committing";
        const TempDir dir("pending %41 #1");
        const fs::path file = indexFile(dir.path, 5);
        createGameFile(file);
        const Bytes committed = readFile(file);
        leavePendingWrite(file, kBigWrite, when);
        checkRefused(dir.path, what);
        // Shows that the journal was a real one: sqlite undoes the write when it reads.
        rows(file, "cache");
        check(readFile(file) == committed && !fs::exists(withSuffix(file, "-journal")),
              what + ": opened with sqlite, the same file is rolled back");
    }
}

void pendingOwnFileIsResumed()
{
    for (KilledWhile when : {KilledWhile::Writing, KilledWhile::Committing})
    {
        std::printf(" killed while %s\n", when == KilledWhile::Writing ? "writing" : "committing");
        const TempDir dir("pending-own");
        mirrorAll(versionA(), dir.path);
        leavePendingWrite(indexFile(dir.path, 2), kBigWrite, when);
        rerunReaches(dir.path, versionB());
    }
    std::printf(" killed before the first table was there\n");
    const TempDir dir("pending-empty");
    writeFile(indexFile(dir.path, 2), {});
    rerunReaches(dir.path, versionB());
}

void otherFormsOfForeignFiles()
{
    {
        const TempDir dir("upper");
        createGameFile(dir.path / "JS5-5.JCACHE");
        checkRefused(dir.path, "upper case name");
    }
    {
        const TempDir dir("text");
        writeFile(indexFile(dir.path, 5), Bytes(5000, 'x'));
        checkRefused(dir.path, "not a database");
    }
    {
        const TempDir dir("one-table");
        execute(indexFile(dir.path, 5), "CREATE TABLE cache" + kGameColumns +
                                            "; CREATE TABLE cache_index (key INTEGER PRIMARY KEY, data BLOB)");
        checkRefused(dir.path, "only one of two tables is foreign");
    }
    {
        // More tables than the first page can list. Without secure_delete it would keep old texts.
        const TempDir dir("many-tables");
        std::string sql;
        for (int i = 0; i < 200; i++)
        {
            sql += "CREATE TABLE t" + std::to_string(i) + kGameColumns + ";";
        }
        execute(indexFile(dir.path, 5), "PRAGMA secure_delete=ON; BEGIN;" + sql + "COMMIT");
        checkRefused(dir.path, "200 foreign tables");
    }
    {
        // The tables are only in the write-ahead log while the database is open.
        const TempDir source("wal-source");
        const TempDir dir("wal");
        const fs::path file = indexFile(source.path, 5);
        sqlite3 *db = nullptr;
        sqlite3_open(file.string().c_str(), &db);
        sqlite3_exec(db, ("PRAGMA journal_mode=WAL; CREATE TABLE cache" + kGameColumns).c_str(), nullptr, nullptr,
                     nullptr);
        writeFile(indexFile(dir.path, 5), readFile(file));
        writeFile(withSuffix(indexFile(dir.path, 5), "-wal"), readFile(withSuffix(file, "-wal")));
        sqlite3_close(db);
        checkRefused(dir.path, "write-ahead log");
    }
}

// Only the list of tables counts, not what the archives hold.
void archiveThatNamesATable()
{
    const TempDir dir("text-in-archive");
    Content content = contentA();
    content[2][0] = {"CREATE TABLE other(x)"};
    const Version version = makeVersion(600, content);
    mirrorAll(version, dir.path);
    const Bytes file = readFile(indexFile(dir.path, 2));
    const std::string name = "CREATE TABLE other";
    const auto at = std::search(file.begin(), file.end(), name.begin(), name.end());
    check(at != file.end() && at - file.begin() < 65536, "the text is near the start of the file");
    rerunReaches(dir.path, version);
}

void unrelatedFilesAreIgnored()
{
    const TempDir dir("names");
    const fs::path unrelated = dir.path / fs::path(u8"\u65e5\u672c\u8a9e.txt");
    writeFile(unrelated, {1, 2, 3});
    writeFile(dir.path / "notes.jcache", {1, 2, 3});
    rerunReaches(dir.path, versionA());
    check(readFile(unrelated) == Bytes{1, 2, 3}, "the file with a Japanese name is still there");
}

void gameCacheIsRefused()
{
    const TempDir dir("game");
    execute(indexFile(dir.path, 0), "");
    createGameFile(indexFile(dir.path, 5));
    const auto before = snapshot(dir.path);
    const FakeJs5Server server(versionA());
    // Index 2 has no file there and index 0 an empty one: neither may be written either.
    for (const std::vector<int> &indices : {std::vector<int>{5}, std::vector<int>{2}, std::vector<int>{0}})
    {
        const Outcome outcome = mirror(server, dir.path, indices);
        check(outcome.error.find("refusing") != std::string::npos,
              "--indices " + std::to_string(indices[0]) + ": " + outcome.error);
        check(snapshot(dir.path) == before, "every file is unchanged, byte for byte, and none is added");
    }
    check(server.connectionCount() == 0, "the server was not contacted");
}

// --- exit codes of the command line tool --------------------------------------------

struct CliOutcome
{
    int exitCode;
    std::string output;
    std::string standardOutput;  // the part of `output` that is not on standard error
    int configFetches;
    bool isBeta;  // the last config that was asked for
};

// Without a server the config cannot be fetched, so that no run can start.
CliOutcome runTool(const FakeJs5Server *server, const std::vector<std::string> &args)
{
    std::vector<const char *> argv{"nxtcache-mirror"};
    for (const std::string &arg : args)
    {
        argv.push_back(arg.c_str());
    }
    int fetches = 0;
    bool isBeta = false;
    const auto fetchConfig = [&](bool isBetaAsked)
    {
        fetches++;
        isBeta = isBetaAsked;
        if (!server)
        {
            throw std::runtime_error("no config from the test");
        }
        return server->config();
    };
    CapturedOutput captured;
    const int exitCode =
        runMirrorCli(static_cast<int>(argv.size()), argv.data(), fetchConfig, {.reconnectDelayMs = 0});
    return {exitCode, captured.text.str() + captured.errors.str(), captured.text.str(), fetches, isBeta};
}

bool says(const CliOutcome &outcome, const std::string &what)
{
    return outcome.output.find(what) != std::string::npos;
}

// The output asks for a rerun exactly when the exit code does.
void checkExit(const CliOutcome &outcome, int expected, const std::string &what)
{
    check(outcome.exitCode == expected,
          what + ": exit code " + std::to_string(outcome.exitCode) + ", expected " + std::to_string(expected));
    if (expected == 0 || expected == 3)
    {
        check(says(outcome, "un the same command again") == (expected == 3),
              what + (expected == 3 ? " asks for a rerun" : " does not ask for a rerun"));
    }
}

CliOutcome checkTool(const Version &version, const std::vector<std::string> &args, int expected,
                     const std::string &what)
{
    const FakeJs5Server server(version);
    const CliOutcome outcome = runTool(&server, args);
    checkExit(outcome, expected, what);
    return outcome;
}

void exitComplete()
{
    const TempDir dir("exit-complete");
    const std::vector<std::string> args{"--out", dir.path.string()};
    checkTool(versionA(), args, 0, "a complete run");
    checkComplete(dir.path, versionA(), "the first run");
    checkTool(versionA(), args, 0, "the same run again");
}

void exitArchiveFails()
{
    const TempDir dir("exit-failed");
    const std::vector<std::string> args{"--out", dir.path.string()};
    Version lacking = versionA();
    lacking.served.erase({2, 1});
    lacking.served.erase({2, 7});
    lacking.served.erase({5, 4});
    for (const std::string what : {"archives that the server lacks", "the same again"})
    {
        const CliOutcome outcome = checkTool(lacking, args, 3, what);
        check(says(outcome, "failed in index 2: 1,7\n") && says(outcome, "failed in index 5: 4\n"),
              what + ": the summary names them");
        check(outcome.standardOutput.find("INCOMPLETE") != std::string::npos &&
                  outcome.standardOutput.find("failed in index 2: 1,7\n") != std::string::npos,
              what + ": the summary is on standard output");
    }
    checkTool(versionA(), args, 0, "the rerun with a healthy server");
    checkComplete(dir.path, versionA(), "after the rerun");
}

void exitManyArchivesFail()
{
    const TempDir dir("exit-many");
    Version lacking = versionBig();
    std::string first20;
    for (int id = 100; id < 125; id++)
    {
        lacking.served.erase({2, id});
        first20 += id < 120 ? (id > 100 ? "," : "") + std::to_string(id) : "";
    }
    const CliOutcome outcome = checkTool(lacking, {"--out", dir.path.string()}, 3, "25 archives fail");
    check(says(outcome, "failed in index 2: " + first20 + " and 5 more\n"), "the summary names 20 of them");
}

void exitUpdatedDuringRun()
{
    const TempDir dir("exit-updated");
    const std::vector<std::string> args{"--out", dir.path.string()};
    {
        // Only archive 4 of index 5 changes: every table is of the master table's version.
        const FakeJs5Server server(versionA(), updateAfter({kMaster, 5}, versionB()));
        const CliOutcome outcome = runTool(&server, args);
        checkExit(outcome, 3, "an archive changed during the run");
        check(says(outcome, "changed in index 5: 4\n") && !says(outcome, "failed in index"),
              "the summary names it, as changed only");
    }
    checkTool(versionB(), args, 0, "the rerun");
    checkComplete(dir.path, versionB(), "after the rerun");
}

void exitCoveredIndexIsOther()
{
    const TempDir dir("exit-covered");
    const std::vector<std::string> args{"--out", dir.path.string()};
    {
        const FakeJs5Server server(versionA(), updateAfter({2, 9}, versionB()));
        const CliOutcome outcome = runTool(&server, args);
        checkExit(outcome, 3, "index 5 ended at another version");
        check(says(outcome, "another version than index 5."), "the summary names index 5");
        check(says(outcome, "failed=0 changed=0"), "nothing else is wrong");
    }
    checkTool(versionB(), args, 0, "the rerun");
    checkComplete(dir.path, versionB(), "after the rerun");
}

void exitLeftOutIndexIsOther()
{
    const TempDir dir("exit-left-out");
    mirrorAll(versionA(), dir.path);
    const std::vector<std::string> args{"--out", dir.path.string(), "--indices", "5"};
    for (const std::string what : {"--indices leaves out an older index", "the same again"})
    {
        const CliOutcome outcome = checkTool(versionB(), args, 0, what);
        check(says(outcome, "another version than index 2."), what + ": the output names index 2");
    }
    checkTool(versionB(), {"--out", dir.path.string()}, 0, "a run of every index");
    checkComplete(dir.path, versionB(), "after a run of every index");
}

// Index 2 is older and left out, index 5 is covered and updated during the run.
void exitBothAreOther()
{
    const TempDir dir("exit-both");
    mirrorAll(makeVersion(50, {{2, {{0, {"older"}}}}, {5, {{0, {"older"}}}}}), dir.path);
    const std::vector<std::string> args{"--out", dir.path.string(), "--indices", "5"};
    {
        const FakeJs5Server server(versionA(), updateAfter(kMasterFile, versionB()));
        const CliOutcome outcome = runTool(&server, args);
        checkExit(outcome, 3, "a covered and a left out index");
        check(says(outcome, "another version than index 5.") && says(outcome, "another version than index 2."),
              "each has its own message");
    }
    const CliOutcome outcome = checkTool(versionB(), args, 0, "the rerun");
    check(says(outcome, "another version than index 2.") && !says(outcome, "another version than index 5."),
          "only the index left out remains");
}

// Version A has the unused indices 0, 1, 3 and 4.
void exitDroppedAndUnused()
{
    const TempDir dir("exit-dropped");
    const std::vector<std::string> args{"--out", dir.path.string()};
    check(says(checkTool(versionA(), args, 0, "unused indices"), "leaving out 4 indices"), "they are left out");
    Content content = contentB();
    content.erase(5);
    const Version version = makeVersion(500, content);
    for (const std::string what : {"an index dropped by the game", "the same again"})
    {
        check(says(checkTool(version, args, 0, what), "has no index 5."), what + ": the output names index 5");
    }
}

void exitError()
{
    const TempDir dir("exit-error");
    const std::vector<std::string> args{"--out", dir.path.string()};
    const CliOutcome noConfig = runTool(nullptr, args);
    checkExit(noConfig, 1, "no config");
    check(says(noConfig, "fatal: no config from the test"), "the output says why");
    const FakeJs5Server server(versionA(), refuseFrom(1));
    checkExit(runTool(&server, args), 1, "a server that refuses");
}

void configLiveOrBeta()
{
    const TempDir dir("exit-beta");
    const CliOutcome live = runTool(nullptr, {"--out", dir.path.string()});
    check(live.configFetches == 1 && !live.isBeta, "without --beta the live config is fetched");
    const CliOutcome beta = runTool(nullptr, {"--out", dir.path.string(), "--beta"});
    check(beta.configFetches == 1 && beta.isBeta, "with --beta the beta config is fetched");
}

void exitRepeatedIndex()
{
    const TempDir dir("exit-repeated");
    Version lacking = versionA();
    lacking.served.erase({2, 1});
    {
        const FakeJs5Server server(lacking);
        const CliOutcome outcome = runTool(&server, {"--out", dir.path.string(), "--indices", "2,2"});
        checkExit(outcome, 3, "--indices 2,2 with an archive that fails");
        check(says(outcome, "failed=1 ") && says(outcome, "failed in index 2: 1\n"), "it is counted and named once");
        const Requests &log = server.requests();
        check(std::count(log.begin(), log.end(), FileKey{kMaster, 2}) == 1, "the index is covered once");
    }
    const FakeJs5Server server(versionA());
    checkExit(runTool(&server, {"--out", dir.path.string(), "--indices", "5,2,5"}), 0, "--indices 5,2,5");
    checkRequests(server.requests(), {kMasterFile, {kMaster, 5}, {5, 0}, {5, 4}, {kMaster, 2}, {2, 1}},
                  "each index once, in the order given");
}

// --- archives that the server does not have -------------------------------------------

const std::string kLeftOut = "left out (listed with size 0, not on the server) in index 2: ";

// Version A with sizes. Archive 7 is absent, archive 2 has the uncompressed size 0.
const Version &versionAbsent()
{
    static const Version version = []
    {
        const std::map<FileKey, Sizes> sizes{{{2, 7}, {0, 0}}, {{2, 2}, {5, 0}}};
        Version made = makeVersion(700, contentA(), &sizes);
        made.served.erase({2, 7});
        return made;
    }();
    return version;
}

void absentArchive()
{
    const TempDir dir("absent");
    const std::vector<std::string> args{"--out", dir.path.string()};
    {
        const FakeJs5Server server(versionAbsent());
        const CliOutcome outcome = runTool(&server, args);
        checkExit(outcome, 0, "an absent archive");
        check(says(outcome, kLeftOut + "7\n") && says(outcome, "failed=0 "), "it is named, and has not failed");
        checkRequests(server.requests(),
                      {kMasterFile, {kMaster, 2}, {2, 0}, {2, 1}, {2, 2}, {2, 8}, {2, 9}, {kMaster, 5}, {5, 0}, {5, 4}},
                      "all but archive 7, also archive 2 with the uncompressed size 0");
        checkIndexIs(dir.path, 2, versionAbsent(), "without the absent archive");
    }
    const FakeJs5Server server(versionAbsent());
    const CliOutcome again = runTool(&server, args);
    checkExit(again, 0, "the same again");
    check(says(again, kLeftOut + "7\n"), "it is named again");
    checkRequests(server.requests(), {kMasterFile, {kMaster, 2}, {kMaster, 5}}, "no archive");
}

void absentBesideFailure()
{
    const TempDir dir("absent-failure");
    const std::vector<std::string> args{"--out", dir.path.string()};
    Version lacking = versionAbsent();
    lacking.served.erase({2, 1});
    const CliOutcome outcome = checkTool(lacking, args, 3, "an absent archive and one that fails");
    check(says(outcome, "failed in index 2: 1\n") && says(outcome, kLeftOut + "7\n"), "each is named as what it is");
    checkTool(versionAbsent(), args, 0, "the rerun with a healthy server");
}

// The same archive is missing, but this table has no sizes, which says nothing about it.
void absentWithoutSizes()
{
    const TempDir dir("absent-no-sizes");
    Version lacking = versionA();
    lacking.served.erase({2, 7});
    const FakeJs5Server server(lacking);
    const CliOutcome outcome = runTool(&server, {"--out", dir.path.string()});
    checkExit(outcome, 3, "a table without sizes");
    check(says(outcome, "downloaded=7 ") && says(outcome, "failed in index 2: 7\n") && !says(outcome, "left out ("),
          "every archive is requested, and the missing one failed");
}

void absentButStored()
{
    const TempDir dir("absent-stored");
    const std::vector<std::string> args{"--out", dir.path.string()};
    checkTool(versionA(), args, 0, "a run in which archive 7 exists");
    const Bytes stored = versionA().served.at({2, 7});
    {
        const FakeJs5Server server(versionAbsent());
        const CliOutcome outcome = runTool(&server, args);
        checkExit(outcome, 0, "absent now, with the CRC of the stored one");
        check(rows(indexFile(dir.path, 2), "cache")[7] == stored && !says(outcome, "left out ("),
              "it is kept, as the table describes it");
        checkRequests(server.requests(), {kMasterFile, {kMaster, 2}, {kMaster, 5}}, "no archive");
    }
    Content content = contentA();
    content[2][7] = {"another CRC"};
    const std::map<FileKey, Sizes> sizes{{{2, 7}, {0, 0}}};
    Version version = makeVersion(800, content, &sizes);
    version.served.erase({2, 7});
    const CliOutcome outcome = checkTool(version, args, 0, "absent now, with another CRC");
    check(says(outcome, kLeftOut + "7\n"), "it is named");
    checkIndexIs(dir.path, 2, version, "the outdated archive is removed");
}

// Runs in an empty current folder, which must stay empty.
void checkNothingDone(const std::vector<std::string> &args, int expected, const std::string &message)
{
    const TempDir dir("exit-arguments");
    const fs::path previous = fs::current_path();
    fs::current_path(dir.path);
    const CliOutcome outcome = runTool(nullptr, args);
    fs::current_path(previous);
    std::string what = "arguments:";
    for (const std::string &arg : args)
    {
        what += arg.empty() ? " \"\"" : " " + arg;
    }
    check(outcome.exitCode == expected, what + ": exit code " + std::to_string(outcome.exitCode));
    check(says(outcome, message), what + ": the output has \"" + message + "\"");
    check(outcome.configFetches == 0, what + ": the config was not fetched");
    check(fs::is_empty(dir.path), what + ": nothing was created");
}

void exitArguments()
{
    checkNothingDone({"--help"}, 0, "Exit codes:");
    checkNothingDone({"--out", "new", "--help"}, 0, "Exit codes:");
    checkNothingDone({"--out"}, 2, "Missing argument after --out");
    checkNothingDone({"--out", "new", "--indices"}, 2, "Missing argument after --indices");
    checkNothingDone({"--out", "--beta"}, 2, "Missing argument after --out");
    checkNothingDone({"--out", "--help"}, 2, "Missing argument after --out");
    checkNothingDone({"--indices", "--out", "new"}, 2, "Missing argument after --indices");
    checkNothingDone({"--out", "new", "--indices", "2,x"}, 2, "Invalid --indices list: 2,x");
    checkNothingDone({"--out", "new", "--unknown"}, 2, "Unknown argument: --unknown");
}

void exitNoOut()
{
    checkNothingDone({}, 2, "Missing --out <dir>");
    checkNothingDone({"--indices", "2", "--beta"}, 2, "Missing --out <dir>");
    checkNothingDone({"--out", ""}, 2, "Missing --out <dir>");
}

// --- killed runs ------------------------------------------------------------------

std::string ownPath;

int runChild(const std::string &mode, int number, const fs::path &dir)
{
    std::string command = "\"" + ownPath + "\" " + mode + " " + std::to_string(number) + " \"" + dir.string() + "\"";
#ifdef _WIN32
    command = "\"" + command + "\"";  // cmd.exe strips the outer pair
    return std::system(command.c_str());
#else
    const int status = std::system(command.c_str());
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

int writesUntilDeath = 0;

void countWrite()
{
    if (--writesUntilDeath == 0)
    {
        std::_Exit(kExitKilled);
    }
}

// sqlite calls this for every database that is opened: each changed row and each commit
// counts as a write.
int watchWrites(sqlite3 *db, char **, const void *)
{
    sqlite3_update_hook(db, [](void *, int, const char *, const char *, sqlite3_int64) { countWrite(); }, nullptr);
    sqlite3_commit_hook(
        db,
        [](void *)
        {
            countWrite();
            return 0;
        },
        nullptr);
    return SQLITE_OK;
}

int dieAtWrite(int number, const fs::path &dir)
{
    writesUntilDeath = number;
    sqlite3_auto_extension(reinterpret_cast<void (*)()>(watchWrites));
    const FakeJs5Server server(versionB());
    return mirror(server, dir).error.empty() ? 0 : 1;
}

int dieAtRequest(int number, const fs::path &dir)
{
    const FakeJs5Server server(versionBig(),
                               [number](FakeJs5Server &, int current, FileKey)
                               {
                                   if (current == number)
                                   {
                                       std::_Exit(kExitKilled);
                                   }
                                   return Reply::Full;
                               });
    return mirror(server, dir, {2}).error.empty() ? 0 : 1;
}

// A complete cache of version A is updated to B by a run that dies at its first write,
// then by one that dies at its second, and so on until one gets through.
void killedAtEveryWrite()
{
    const TempDir complete("kill-source");
    mirrorAll(versionA(), complete.path);
    const int failuresBefore = failures;
    int deaths = 0;
    int code = kExitKilled;
    while (code == kExitKilled && deaths < 200)
    {
        const TempDir dir("kill");
        fs::copy(complete.path, dir.path, fs::copy_options::recursive);
        code = runChild("--die-at-write", deaths + 1, dir.path);
        deaths += code == kExitKilled ? 1 : 0;
        const std::string when = "killed at write " + std::to_string(deaths);
        // First by the mirror itself: it has to cope with what the killed run left.
        const TempDir resumed("kill-resumed");
        fs::copy(dir.path, resumed.path, fs::copy_options::recursive);
        for (int index : {2, 5})
        {
            const std::string wrong = mismatches(dir.path, index, {&versionA(), &versionB()});
            if (!wrong.empty())
            {
                check(false, when + ": index " + std::to_string(index) + ", archives that do not match:" + wrong);
            }
        }
        const FakeJs5Server server(versionB());
        const Outcome outcome = mirror(server, resumed.path);
        const bool isB = outcome.error.empty() && mismatches(resumed.path, 2, {&versionB()}).empty() &&
                         rows(indexFile(resumed.path, 2), "cache").size() == contentB()[2].size() &&
                         mismatches(resumed.path, 5, {&versionB()}).empty() &&
                         rows(indexFile(resumed.path, 5), "cache").size() == contentB()[5].size();
        if (!isB)
        {
            check(false, when + ": the resumed run does not reach version B " + outcome.error);
        }
    }
    check(code == 0, "the last child got through (exit " + std::to_string(code) + ")");
    check(deaths > 10, "killed at " + std::to_string(deaths) + " different writes");
    check(failures == failuresBefore, "archives and table matched after each, and each resume reached version B");
}

void killedBetweenCommits()
{
    const TempDir dir("kill-batch");
    constexpr int kArchivesBefore = 700;
    const int code = runChild("--die-at-request", 2 + kArchivesBefore + 1, dir.path);
    check(code == kExitKilled, "the run was killed (exit " + std::to_string(code) + ")");
    const TempDir copy("kill-batch-copy");
    fs::copy(dir.path, copy.path, fs::copy_options::recursive);
    check(rows(indexFile(copy.path, 2), "cache").size() == 500, "one batch of 500 archives is on disk");
    checkInvariant(copy.path, "after the kill");
    const FakeJs5Server server(versionBig());
    checkSaysRerun(mirror(server, dir.path, {2}), false, "the resumed run");
    Requests expected{kMasterFile, {kMaster, 2}};
    for (int id = 500; id < kBigArchives; id++)
    {
        expected.emplace_back(2, id);
    }
    check(server.requests() == expected, "it requested exactly the 600 missing archives");
    checkIndexIs(dir.path, 2, versionBig(), "resumed");
}

struct Case
{
    const char *name;
    void (*run)();
};

constexpr Case kCases[] = {
    {"interrupted at A, resumed at B", resumedAfterUpdate},
    {"complete at A, run again at B", completeThenUpdated},
    {"interrupted and resumed without an update", resumedWithoutUpdate},
    {"complete and run again", runAgainWhenComplete},
    {"connection cut inside a file", connectionCutInsideFile},
    {"damaged stored archive", damagedArchiveIsReplaced},
    {"updated between a table and its archives", updatedBetweenTableAndArchives},
    {"updated between two archives", updatedBetweenArchives},
    {"updated between two indices", updatedBetweenIndices},
    {"updated after the last table", updatedAfterLastTable},
    {"only some indices", someIndicesOnly},
    {"network failure", networkFailures},
    {"all indices, some of them not in use", unusedIndices},
    {"master table without all entries", shortMasterTable},
    {"index dropped by the game", droppedIndex},
    {"damaged table from the server", damagedTable},
    {"server refuses for good", serverRefusesForGood},
    {"failures that do not stop a run", failuresThatDoNotStop},
    {"a sqlite call fails", sqliteCallFails},
    {"the game's own cache as target", gameCacheIsRefused},
    {"the game's own cache with a pending journal", pendingGameFileIsRefused},
    {"own cache with a pending journal", pendingOwnFileIsResumed},
    {"other forms of foreign files", otherFormsOfForeignFiles},
    {"archive that names a table", archiveThatNamesATable},
    {"unrelated files in the folder", unrelatedFilesAreIgnored},
    {"exit code: complete", exitComplete},
    {"exit code: archives that the server lacks", exitArchiveFails},
    {"exit code: more failures than are listed", exitManyArchivesFail},
    {"exit code: archive changed during the run", exitUpdatedDuringRun},
    {"exit code: covered index of another version", exitCoveredIndexIsOther},
    {"exit code: left out index of another version", exitLeftOutIndexIsOther},
    {"exit code: covered and left out index of another version", exitBothAreOther},
    {"exit code: dropped and unused indices", exitDroppedAndUnused},
    {"exit code: error", exitError},
    {"exit code: arguments", exitArguments},
    {"exit code: no --out", exitNoOut},
    {"exit code: repeated index", exitRepeatedIndex},
    {"live or beta config", configLiveOrBeta},
    {"absent archive", absentArchive},
    {"absent archive beside one that fails", absentBesideFailure},
    {"missing archive in a table without sizes", absentWithoutSizes},
    {"absent archive that is stored", absentButStored},
    {"killed at every write", killedAtEveryWrite},
    {"killed between two commits", killedBetweenCommits},
};

int runAll()
{
    std::vector<std::string> failed;
    for (const Case &c : kCases)
    {
        std::printf("%s\n", c.name);
        const int before = failures;
        try
        {
            c.run();
        }
        catch (const std::exception &e)
        {
            check(false, std::string("unexpected exception: ") + e.what());
        }
        if (failures != before)
        {
            failed.emplace_back(c.name);
        }
    }
    std::printf("\n%zu cases, %zu failed\n", std::size(kCases), failed.size());
    for (const std::string &name : failed)
    {
        std::printf("  %s\n", name.c_str());
    }
    return failed.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv)
{
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    if (argc == 4 && std::string(argv[1]) == "--die-at-write")
    {
        return dieAtWrite(std::atoi(argv[2]), argv[3]);
    }
    if (argc == 4 && std::string(argv[1]) == "--die-at-request")
    {
        return dieAtRequest(std::atoi(argv[2]), argv[3]);
    }
    ownPath = fs::absolute(argv[0]).string();
    return runAll();
}
