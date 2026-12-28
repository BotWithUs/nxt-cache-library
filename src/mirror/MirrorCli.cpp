#include "mirror/MirrorCli.h"

#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr int kExitComplete = 0;
constexpr int kExitError = 1;
constexpr int kExitBadArguments = 2;
constexpr int kExitIncomplete = 3;

struct CliOptions
{
    MirrorOptions mirror;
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
        << "Usage: " << prog << " --out <dir> [--indices <a,b,c>] [--beta]\n\n"
        << "Options:\n"
        << "  --out <dir>        Output directory for js5-*.jcache (required)\n"
        << "  --indices <list>   Comma-separated index ids to mirror (default: all)\n"
        << "  --beta             Use the beta JS5 endpoint/config\n"
        << "  --help             Show this message\n\n"
        << "Always mirrors the master (255,255) and each index's reference table.\n"
        << "Resumable: a re-run keeps the archives that are still current and downloads the rest.\n"
        << "After a game update it replaces the old version. To keep that, use another --out.\n\n"
        << "Exit codes:\n"
        << "  0  complete, or --help\n"
        << "  1  stopped by an error\n"
        << "  2  bad arguments\n"
        << "  3  finished, but incomplete: archives failed or the game was updated during the run.\n"
        << "     Run the same command again.\n";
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

ParseResult parseArgs(int argc, const char *const *argv, const MirrorOptions &defaults, CliOptions &outOpts)
{
    outOpts.mirror = defaults;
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
            if (i + 1 >= argc || std::string_view(argv[i + 1]).starts_with("--"))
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
    if (outOpts.mirror.outDir.empty())
    {
        std::cerr << "Missing --out <dir>: name the folder for the js5-*.jcache files\n";
        return ParseResult::Error;
    }
    return ParseResult::Run;
}

}  // namespace

int runMirrorCli(int argc, const char *const *argv, const ConfigFetcher &fetchConfig, const MirrorOptions &defaults)
{
    CliOptions opts;
    ParseResult pr = parseArgs(argc, argv, defaults, opts);
    if (pr == ParseResult::Help)
    {
        return kExitComplete;
    }
    if (pr == ParseResult::Error)
    {
        return kExitBadArguments;
    }

    try
    {
        js5::ServerConfig config = fetchConfig(opts.beta);
        std::cout << "Connected to " << (opts.beta ? "BETA" : "live") << " JS5: build "
                  << config.serverVersionMajor << " @ " << config.endpoint << ":" << config.port << "\n";
        return runMirror(opts.mirror, config).isRerunNeeded() ? kExitIncomplete : kExitComplete;
    }
    catch (const std::exception &e)
    {
        std::cerr << "fatal: " << e.what() << "\n";
        return kExitError;
    }
}
