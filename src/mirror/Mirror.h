#pragma once

#include "network/Js5Config.h"

#include <map>
#include <string>
#include <vector>

struct MirrorOptions
{
    std::string outDir;
    std::vector<int> indices;     // empty => every index that has a reference table
    int reconnectDelayMs = 1000;  // pause before reconnecting after a failure
};

struct MirrorStats
{
    long downloaded = 0;
    long skipped = 0;  // already stored and current
    long failed = 0;
    long changed = 0;                // not stored: updated on the server during the run
    std::vector<int> otherVersions;  // indices on disk that are not of the master table's version
    std::vector<int> otherCovered;   // the ones of otherVersions that this run covered
    std::vector<int> dropped;        // indices on disk that the master table does not have
    std::map<int, std::vector<int>> failedArchives;   // by index
    std::map<int, std::vector<int>> changedArchives;  // by index
    std::map<int, std::vector<int>> absentArchives;   // by index: listed, but not on the server

    // Only for what the same command can still complete: not for an index that it leaves out.
    [[nodiscard]] bool isRerunNeeded() const { return failed > 0 || changed > 0 || !otherCovered.empty(); }
};

// Mirrors the cache that the JS5 server in `config` serves into opts.outDir. At every
// commit, each stored archive that the stored reference table lists is as the table says.
// Throws std::runtime_error when the folder holds another kind of cache (nothing is
// changed) and when the run cannot go on (what it committed until then stays).
MirrorStats runMirror(const MirrorOptions &opts, const js5::ServerConfig &config);
