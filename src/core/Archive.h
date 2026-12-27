#pragma once

#include "core/FileHeader.h"
#include "core/RSBuffer.h"

#include <map>
#include <optional>
#include <set>

class Archive
{
public:
    int id;
    int nameHash{};
    int crc{};
    int hash{};
    int version{};  // from the reference table
    // The version saved beside the data last read from a local cache. nullopt when
    // there is none to compare: a cache without the column, a NULL, or live data.
    std::optional<int> storedVersion;
    int compressedSize{};
    int uncompressedSize{};
    bool loaded = false;
    // The last read found stored data that does not decompress, or whose file table
    // is wrong. Stays false when nothing is stored for the archive, and when the stored
    // data is intact but older than the reference table.
    bool isDamaged = false;
    char whirlpool[64]{};
    std::multiset<int> fileIds;
    std::map<int, FileHeader> files;
    RSBuffer data;

    explicit Archive(int id) : id(id), data(nullptr, 0) {}

    explicit Archive() : id(-1), data(nullptr, 0) {}

    FileHeader &file(int fileId);

    void makeFile(int fileId);

    RSBuffer readFile(int fileId);
};
