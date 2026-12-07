#ifndef PS3_VSH_FS_H
#define PS3_VSH_FS_H

#include "guest_image.h"

#include <array>
#include <filesystem>
#include <string>
#include <vector>

class VshFs {
public:
    uint32_t mount_request(guest_image *memory, const uint64_t args[3]);
    static uint32_t log_open_file(guest_image *memory, uint64_t address, uint64_t flags);
    static uint32_t control(guest_image *memory, uint32_t fd, uint32_t operation, uint64_t argument,
                            uint64_t size);
    bool configure(const char *flash2_root, const char *flash3_root);
    uint32_t open_directory(guest_image *memory, uint64_t path, uint64_t out);
    uint32_t read_directory(guest_image *memory, uint32_t fd, uint64_t out, uint64_t count);
    uint32_t close_directory(uint32_t fd);

private:
    struct Entry {
        std::string name;
        uint8_t type;
    };

    struct Directory {
        std::vector<Entry> entries;
        size_t next{};
    };

    Directory *directory(uint32_t fd);

    std::filesystem::path flash2_root_;
    std::filesystem::path flash3_root_;
    bool flash3_mounted_{};
    std::array<Directory, 32> directories_{};
};

#endif
