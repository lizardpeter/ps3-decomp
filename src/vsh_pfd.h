#ifndef PS3_VSH_PFD_H
#define PS3_VSH_PFD_H

#include "vsh_fs.h"

#include <map>

/* LV2 861, the databases of protected files (PARAM.PFD): for each file of a directory its keys, its hashes and its size.
 * VSH uses them for trophies and saved data, and only sees handles. A console encrypts and signs the file with keys of
 * its own. This one is this project's: the same tables, in the clear, with a mark in the header, so that neither side
 * takes the other's for its own. */
class VshPfd {
public:
    uint32_t call(guest_image *memory, const VshFs &fs, const uint64_t args[8]);

private:
    struct Record {
        std::string name;
        std::array<uint8_t, 32> keys{}; /* mixed with the hash that the caller gives */
        std::array<uint8_t, 120> hashes{};
        uint64_t size{};
    };
    struct Database {
        std::filesystem::path host;
        uint64_t version{};
        size_t next{};
        std::vector<Record> records;
        Record *find(const std::string &name);
        bool load();
        bool save() const;
    };

    unsigned run(guest_image *memory, const VshFs &fs, const uint64_t args[8]);
    unsigned open(guest_image *memory, const VshFs &fs, const uint64_t args[8]);

    std::map<uint32_t, Database> databases_;
    uint32_t next_handle_{0x65000100};
};

#endif
