#include "vsh_fs.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>

namespace {
namespace fs = std::filesystem;
constexpr uint32_t invalid_argument = 0x80010002;
constexpr uint32_t not_implemented = 0x80010003;
constexpr uint32_t no_entry = 0x80010006;
constexpr uint32_t bad_fd = 0x8001002a;
constexpr uint32_t not_directory = 0x8001002e;
constexpr uint32_t busy = 0x8001000a;
constexpr uint32_t bad_address = 0x8001000d;
constexpr uint32_t path_too_long = 0x80010034;
constexpr uint32_t not_supported = 0x80010037;
constexpr uint32_t access_denied = 0x80010029;
constexpr uint32_t io_error = 0x8001002b;
constexpr uint32_t too_many_files = 0x8001002c;
constexpr uint32_t first_fd = 3;
constexpr size_t dirent_size = 258;

uint32_t read_guest_string(guest_image *memory, uint64_t address, std::string &text)
{
    for (size_t index = 0; index < 1024; ++index) {
        const auto *byte = guest_span(memory, address + index, 1, false);
        if (!byte)
            return bad_address;
        if (!*byte)
            return 0;
        text += static_cast<char>(*byte);
    }
    return path_too_long;
}

uint32_t file_error(const std::error_code &error)
{
    if (error == std::errc::no_such_file_or_directory)
        return no_entry;
    if (error == std::errc::not_a_directory)
        return not_directory;
    if (error == std::errc::permission_denied)
        return access_denied;
    return io_error;
}
}

uint32_t VshFs::mount_request(guest_image *memory, const uint64_t args[3])
{
    std::string device, type, path;
    if (const auto result = read_guest_string(memory, args[0], device))
        return result;
    if (const auto result = read_guest_string(memory, args[1], type))
        return result;
    if (const auto result = read_guest_string(memory, args[2], path))
        return result;
    std::printf("LV2 837 sys_fs_mount %s (%s) on %s\n", device.c_str(), type.c_str(), path.c_str());
    if (device != "CELL_FS_IOS:BUILTIN_FLASH" || type != "CELL_FS_FAT")
        return not_implemented;
    if (path == "/dev_flash2" && !flash2_root_.empty()) {
        std::puts("  /dev_flash2 is already mounted");
        return busy;
    }
    if (path == "/dev_flash3" && !flash3_root_.empty()) {
        if (flash3_mounted_)
            return busy;
        flash3_mounted_ = true;
        std::puts("  Mounted /dev_flash3");
        return 0;
    }
    return not_implemented;
}

uint32_t VshFs::log_open_file(guest_image *memory, uint64_t address, uint64_t flags)
{
    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    std::printf("LV2 801 sys_fs_open %s (flags 0x%08x)\n", path.c_str(),
                static_cast<unsigned>(flags));
    return not_implemented;
}

uint32_t VshFs::control(guest_image *memory, uint32_t fd, uint32_t operation, uint64_t argument,
                        uint64_t size)
{
    std::printf("LV2 817 sys_fs_fcntl op 0x%08x\n", static_cast<unsigned>(operation));
    if (operation != 0xc0000006 || fd != UINT32_MAX)
        return not_implemented;
    if (size != 0x20)
        return invalid_argument;
    if (!guest_span(memory, argument, size, true))
        return bad_address;
    if (guest_read(memory, argument, 4) != size || guest_read(memory, argument + 4, 4) != 0x10 ||
        guest_read(memory, argument + 8, 4) != 0x18)
        return invalid_argument;

    const auto length = guest_read(memory, argument + 0xc, 4);
    const auto address = guest_read(memory, argument + 0x10, 4);
    if (length >= 1024)
        return path_too_long;
    const auto *path = guest_span(memory, address, length, false);
    if (!path)
        return bad_address;
    std::printf("  Mount query for %.*s\n", static_cast<int>(length),
                reinterpret_cast<const char *>(path));
    // The directory-backed mounts have no special device ID.
    guest_write(memory, argument + 0x18, 4, not_supported);
    guest_write(memory, argument + 0x1c, 4, 0);
    return 0;
}

bool VshFs::configure(const char *flash2_root, const char *flash3_root)
try {
    const auto resolve = [](const char *root, fs::path &destination) {
        if (!root)
            return true;
        std::error_code error;
        destination = fs::canonical(fs::path(std::u8string(root, root + std::strlen(root))), error);
        return !error && fs::is_directory(destination, error);
    };
    return resolve(flash2_root, flash2_root_) && resolve(flash3_root, flash3_root_);
} catch (const fs::filesystem_error &) {
    return false;
}

VshFs::Directory *VshFs::directory(uint32_t fd)
{
    const auto index = fd - first_fd;
    if (index >= directories_.size() || directories_[index].entries.empty())
        return nullptr;
    return &directories_[index];
}

uint32_t VshFs::open_directory(guest_image *memory, uint64_t address, uint64_t out)
try {
    if (!guest_span(memory, out, 4, true))
        return bad_address;

    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    std::printf("LV2 805 sys_fs_opendir %s\n", path.c_str());

    const auto slash = path.find('/', 1);
    const std::string_view mount(path.data(), slash == std::string::npos ? path.size() : slash);
    const fs::path *root = nullptr;
    if (mount == "/dev_flash2" && !flash2_root_.empty())
        root = &flash2_root_;
    else if (mount == "/dev_flash3" && flash3_mounted_)
        root = &flash3_root_;
    if (!root)
        return not_implemented;
    if (path.find_first_of("\\:") != std::string::npos)
        return invalid_argument;

    fs::path host = *root;
    std::string_view remaining(path);
    remaining.remove_prefix(mount.size());
    while (!remaining.empty()) {
        remaining.remove_prefix(1); // leading PS3 path separator
        const auto separator = remaining.find('/');
        const auto part = remaining.substr(0, separator);
        if (part == "..")
            return access_denied;
        if (!part.empty() && part != ".")
            host /= fs::path(std::u8string(part.begin(), part.end()));
        remaining.remove_prefix(part.size());
    }

    std::error_code error;
    host = fs::canonical(host, error);
    if (error)
        return file_error(error);
    if (std::mismatch(root->begin(), root->end(), host.begin(), host.end()).first != root->end())
        return access_denied;
    if (!fs::is_directory(host, error))
        return error ? file_error(error) : not_directory;
    const auto slot = std::find_if(directories_.begin(), directories_.end(),
                                   [](const Directory &item) { return item.entries.empty(); });
    if (slot == directories_.end())
        return too_many_files;

    Directory result{{{".", 1}, {"..", 1}}};
    for (fs::directory_iterator it(host, error), end; !error && it != end; it.increment(error)) {
        const auto name = it->path().filename().u8string();
        const auto status = it->symlink_status(error);
        if (error)
            break;
        if (name.size() > 255)
            continue;
        uint8_t type = 0;
        if (fs::is_directory(status))
            type = 1;
        else if (fs::is_regular_file(status))
            type = 2;
        else if (fs::is_symlink(status))
            type = 3;
        result.entries.push_back({std::string(name.begin(), name.end()), type});
    }
    if (error)
        return file_error(error);
    std::sort(result.entries.begin() + 2, result.entries.end(),
              [](const Entry &a, const Entry &b) { return a.name < b.name; });
    *slot = std::move(result);
    const auto fd = first_fd + static_cast<uint32_t>(slot - directories_.begin());
    guest_write(memory, out, 4, fd);
    std::printf("  Opened directory as fd %u\n", fd);
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::read_directory(guest_image *memory, uint32_t fd, uint64_t out, uint64_t count)
{
    auto *item = directory(fd);
    if (!item)
        return bad_fd;
    auto *record = guest_span(memory, out, dirent_size, true);
    if (!record || !guest_span(memory, count, 8, true))
        return bad_address;
    std::memset(record, 0, dirent_size);
    if (item->next == item->entries.size()) {
        guest_write(memory, count, 8, 0);
        return 0;
    }
    const auto &entry = item->entries[item->next++];
    record[0] = entry.type;
    record[1] = static_cast<uint8_t>(entry.name.size());
    std::memcpy(record + 2, entry.name.data(), entry.name.size());
    guest_write(memory, count, 8, dirent_size);
    return 0;
}

uint32_t VshFs::close_directory(uint32_t fd)
{
    auto *item = directory(fd);
    if (!item)
        return bad_fd;
    *item = {};
    return 0;
}
