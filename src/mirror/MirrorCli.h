#pragma once

#include "mirror/Mirror.h"
#include "network/Js5Config.h"

#include <functional>

// Returns the config of the live or the beta server; may throw. main() asks the web for it.
using ConfigFetcher = std::function<js5::ServerConfig(bool isBeta)>;

// The whole command line tool. `defaults` holds the options that the command line does not
// set. Returns the process exit code:
//   0  complete (also with a remark that the same command cannot settle), or --help
//   1  stopped by an error
//   2  bad arguments: nothing was requested or created
//   3  finished but incomplete: run the same command again
int runMirrorCli(int argc, const char *const *argv, const ConfigFetcher &fetchConfig,
                 const MirrorOptions &defaults = {});
