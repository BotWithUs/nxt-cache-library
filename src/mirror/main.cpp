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
//
// The exit code is 3 when the run finished but the same command has to run again to
// complete the mirror; the last lines of the output name what is missing.

#include "mirror/MirrorCli.h"

int main(int argc, char **argv)
{
    const auto fetchConfig = [](bool isBeta)
    { return isBeta ? js5::fetchServerConfigBeta() : js5::fetchServerConfig(); };
    return runMirrorCli(argc, argv, fetchConfig);
}
