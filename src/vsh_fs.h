#ifndef PS3_VSH_FS_H
#define PS3_VSH_FS_H

#include "guest_image.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

class VshFs {
public:
    ~VshFs();
    uint32_t mount_request(guest_image *memory, const uint64_t args[3]);
    uint32_t control(guest_image *memory, uint32_t fd, uint32_t operation, uint64_t argument,
                     uint64_t size);
    bool configure(const char *flash_root, const char *flash2_root, const char *flash3_root,
                   const char *hdd0_root, const char *usb0_root = nullptr,
                   const char *bdvd_root = nullptr);
    uint32_t open_file(guest_image *memory, const uint64_t args[6]);
    uint32_t read_file(guest_image *memory, uint32_t fd, uint64_t buffer, uint64_t size,
                       uint64_t out);
    uint32_t write_file(guest_image *memory, uint32_t fd, uint64_t buffer, uint64_t size,
                        uint64_t out);
    uint32_t close_file(uint32_t fd);
    uint32_t stat_path(guest_image *memory, uint64_t path, uint64_t out);
    /* The user turned the console off, so VSH does not check the disk at the next start. */
    void power_off() const;
    /* Whether the project's own network service has left its root certificate, which VSH then accepts. */
    bool trust_service(guest_image *memory);
    /* Some clients also compare the root's name: give them the service's, in this range of VSH's data. */
    void rename_roots(guest_image *memory, uint32_t address, uint32_t size) const;
    /* Bytes on the host disk behind /dev_hdd0, or 0. */
    uint64_t disk_size() const;
    uint32_t disk_free(guest_image *memory, uint64_t path, uint64_t total, uint64_t available);
    uint32_t fstat_file(guest_image *memory, uint32_t fd, uint64_t out);
    uint32_t make_directory(guest_image *memory, uint64_t path, uint32_t mode);
    uint32_t rename_path(guest_image *memory, uint64_t from, uint64_t to);
    uint32_t remove_directory(guest_image *memory, uint64_t path);
    uint32_t unlink_path(guest_image *memory, uint64_t path);
    uint32_t lseek_file(guest_image *memory, uint32_t fd, int64_t offset, uint32_t whence,
                        uint64_t out);
    uint32_t truncate_file(uint32_t fd, uint64_t size);
    /* `only_grow` is the call that reserves room for a file. */
    uint32_t truncate_path(guest_image *memory, uint64_t address, uint64_t size, bool only_grow = false);
    /* Where a file of the guest is on the host. It does not have to exist yet. */
    uint32_t host_file(const std::string &path, std::filesystem::path &host, bool &writable) const;
    uint32_t open_directory(guest_image *memory, uint64_t path, uint64_t out);
    uint32_t read_directory(guest_image *memory, uint32_t fd, uint64_t out, uint64_t count);
    uint32_t close_directory(uint32_t fd);

private:
    uint32_t transfer_at(guest_image *memory, uint32_t fd, bool write, uint64_t argument, uint64_t size);
    uint32_t allocate_area(guest_image *memory, uint64_t argument, uint64_t size) const;
    uint32_t free_size(guest_image *memory, uint64_t argument, uint64_t size) const;
    struct Entry {
        std::string name;
        uint8_t type;
    };

    struct Directory {
        std::vector<Entry> entries;
        size_t next{};
    };

    struct OpenFile {
        std::FILE *handle{};
        std::filesystem::path host_path;
        bool writable{};
        bool wrote{}; /* the last access, as stdio needs a seek in between */
    };

    struct ResolvedPath {
        std::filesystem::path host;
        bool writable{};
    };

    uint32_t resolve_path(const std::string &path, bool allow_missing_leaf,
                          ResolvedPath &resolved) const;
    Directory *directory(uint32_t fd);
    OpenFile *file(uint32_t fd);

    std::filesystem::path flash_root_;
    std::filesystem::path flash2_root_;
    std::filesystem::path flash3_root_;
    std::filesystem::path hdd0_root_;
    std::filesystem::path usb0_root_;
    std::filesystem::path bdvd_root_;
    std::filesystem::path service_root_;
    std::string service_name_;
    bool flash3_mounted_{};
    bool hdd0_mounted_{};
    std::array<Directory, 32> directories_{};
    std::array<OpenFile, 64> files_{};
};

#endif
