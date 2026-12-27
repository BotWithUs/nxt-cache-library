// nxtcache-mirror — byte-faithful JS5 cache mirror.
//
// Downloads the full RuneScape NXT cache from the LIVE game over the JS5 binary
// protocol and writes it to local `.jcache` sqlite files (one per index, named
// `js5-<N>.jcache`) that a separate Java server serves verbatim. Every blob is
// stored as the RAW JS5 container exactly as it came off the wire — never
// decompressed, decoded, or re-packed — because the downstream server is a
// pass-through.
//
// Per-index sqlite layout (the contract the Java reader expects):
//   cache       (key INTEGER PRIMARY KEY, data BLOB)  -- archive containers
//   cache_index (key INTEGER PRIMARY KEY, data BLOB)  -- this index's ref table
//
// Storage convention:
//   (255,255) master       -> js5-255.jcache, cache_index, key=255
//   (255,N)   ref table    -> js5-N.jcache,   cache_index, key=N
//   (N,A)     archive       -> js5-N.jcache,   cache,       key=A
//
// Resumable: a stored archive whose CRC-32 is the one in the server's current
// reference table is skipped, so a re-run continues where it left off. After a game
// update it replaces the table and removes the archives that changed or are no longer
// listed, in one transaction, and downloads what is missing: the files never mix
// versions within an index. Robust: a getFile network hiccup reconnects and retries
// before giving up on that file. Transactional: archive inserts are committed in
// batches per index for speed and crash-safety. A folder with the game's own cache is
// refused.

#include "network/Js5Compression.h"
#include "mirror/Mirror.h"
#include "network/Js5Config.h"

#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char *kDefaultOutDir = "E:/Projects/RevonX3/cache";

struct CliOptions
{
    MirrorOptions mirror{.outDir = kDefaultOutDir};
    bool beta = false;
};

enum class ParseResult
{
    Run,
    Help,
    Error
};

void usage(const char *prog)
{
    std::cerr
        << "nxtcache-mirror — byte-faithful JS5 cache mirror to .jcache sqlite files\n\n"
        << "Usage: " << prog << " [--out <dir>] [--indices <a,b,c>] [--beta]\n\n"
        << "Options:\n"
        << "  --out <dir>        Output directory for js5-*.jcache (default: " << kDefaultOutDir
        << ")\n"
        << "  --indices <list>   Comma-separated index ids to mirror (default: all)\n"
        << "  --beta             Use the beta JS5 endpoint/config\n"
        << "  --help             Show this message\n\n"
        << "Always mirrors the master (255,255) and each index's reference table.\n"
        << "Resumable: a re-run keeps the archives that are still current and downloads the rest.\n"
        << "After a game update it replaces the old version. To keep that, use another --out.\n";
}

bool parseIntList(const std::string &s, std::vector<int> &out)
{
    std::size_t start = 0;
    while (start <= s.size())
    {
        std::size_t comma = s.find(',', start);
        std::string tok = s.substr(start, comma == std::string::npos ? std::string::npos
                                                                      : comma - start);
        if (!tok.empty())
        {
            try
            {
                std::size_t end = 0;
                int v = std::stoi(tok, &end, 0);
                if (end != tok.size())
                {
                    return false;
                }
                out.push_back(v);
            }
            catch (...)
            {
                return false;
            }
        }
        if (comma == std::string::npos)
        {
            break;
        }
        start = comma + 1;
    }
    return true;
}

ParseResult parseArgs(int argc, char **argv, CliOptions &outOpts)
{
    for (int i = 1; i < argc; i++)
    {
        std::string_view a = argv[i];
        if (a == "--help" || a == "-h")
        {
            usage(argv[0]);
            return ParseResult::Help;
        }
        else if (a == "--beta")
        {
            outOpts.beta = true;
        }
        else if (a == "--out" || a == "--indices")
        {
            if (i + 1 >= argc)
            {
                std::cerr << "Missing argument after " << a << "\n";
                return ParseResult::Error;
            }
            std::string value = argv[++i];
            if (a == "--out")
            {
                outOpts.mirror.outDir = value;
            }
            else if (!parseIntList(value, outOpts.mirror.indices))
            {
                std::cerr << "Invalid --indices list: " << value << "\n";
                return ParseResult::Error;
            }
        }
        else
        {
            std::cerr << "Unknown argument: " << a << "\n\n";
            usage(argv[0]);
            return ParseResult::Error;
        }
    }
    return ParseResult::Run;
}

}  // namespace

int main(int argc, char **argv)
{
    CliOptions opts;
    ParseResult pr = parseArgs(argc, argv, opts);
    if (pr == ParseResult::Help)
    {
        return 0;
    }
    if (pr == ParseResult::Error)
    {
        return 2;
    }

    try
    {
        js5::ServerConfig config = opts.beta ? js5::fetchServerConfigBeta() : js5::fetchServerConfig();
        std::cout << "Connected to " << (opts.beta ? "BETA" : "live") << " JS5: build "
                  << config.serverVersionMajor << " @ " << config.endpoint << ":" << config.port << "\n";
        runMirror(opts.mirror, config);
    }
    catch (const std::exception &e)
    {
        std::cerr << "fatal: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
