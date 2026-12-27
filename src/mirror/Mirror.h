#pragma once

#include "network/Js5Config.h"

#include <string>
#include <vector>

struct MirrorOptions
{
    std::string outDir;
    std::vector<int> indices;     // empty => mirror every index the master advertises
    int reconnectDelayMs = 1000;  // pause before reconnecting after a failure
};

struct MirrorStats
{
    long downloaded = 0;
    long skipped = 0;
    long failed = 0;
};

// Mirrors the cache that the JS5 server in `config` serves into opts.outDir. Throws
// std::runtime_error when the run cannot go on; what it committed until then stays.
MirrorStats runMirror(const MirrorOptions &opts, const js5::ServerConfig &config);
