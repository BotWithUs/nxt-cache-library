#pragma once

#include "mirror/Mirror.h"
#include "network/Js5Config.h"

#include <functional>

// Returns the config of the live or the beta server; may throw. main() asks the web for it.
using ConfigFetcher = std::function<js5::ServerConfig(bool isBeta)>;

// The whole command line tool; returns the process exit code. `defaults` holds the options
// that the command line does not set.
int runMirrorCli(int argc, const char *const *argv, const ConfigFetcher &fetchConfig,
                 const MirrorOptions &defaults = {});
