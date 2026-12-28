#include "vsh_fs.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

namespace {

#ifdef _WIN32
int host_seek(std::FILE *file, int64_t offset, int origin) { return _fseeki64(file, offset, origin); }
int64_t host_tell(std::FILE *file) { return _ftelli64(file); }
#else
int host_seek(std::FILE *file, int64_t offset, int origin) { return fseeko(file, static_cast<off_t>(offset), origin); }
int64_t host_tell(std::FILE *file) { return ftello(file); }
#endif

namespace fs = std::filesystem;
constexpr uint32_t invalid_argument = 0x80010002;
constexpr uint32_t not_implemented = 0x80010003;
constexpr uint32_t no_entry = 0x80010006;
constexpr uint32_t busy = 0x8001000a;
constexpr uint32_t bad_address = 0x8001000d;
constexpr uint32_t already_exists = 0x80010014;
constexpr uint32_t is_directory = 0x80010025;
constexpr uint32_t access_denied = 0x80010029;
constexpr uint32_t bad_fd = 0x8001002a;
constexpr uint32_t io_error = 0x8001002b;
constexpr uint32_t too_many_files = 0x8001002c;
constexpr uint32_t not_directory = 0x8001002e;
constexpr uint32_t path_too_long = 0x80010034;
constexpr uint32_t not_supported = 0x80010037;

constexpr uint32_t first_dir_fd = 3;
constexpr uint32_t first_file_fd = 35;
constexpr size_t dirent_size = 258;
constexpr size_t stat_size = 52;

constexpr uint64_t fs_o_accmode = 3;
constexpr uint64_t fs_o_rdonly = 0;
constexpr uint64_t fs_o_wronly = 1;
constexpr uint64_t fs_o_rdwr = 2;
constexpr uint64_t fs_o_creat = 0x40;
constexpr uint64_t fs_o_excl = 0x80;
constexpr uint64_t fs_o_trunc = 0x200;
constexpr uint64_t fs_o_append = 0x400;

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
    if (error == std::errc::file_exists)
        return already_exists;
    if (error == std::errc::is_a_directory)
        return is_directory;
    return io_error;
}

uint32_t write_stat(guest_image *memory, uint64_t out, const fs::path &host)
{
    if (!guest_span(memory, out, stat_size, true))
        return bad_address;
    std::error_code error;
    const auto status = fs::status(host, error);
    if (error)
        return file_error(error);

    uint32_t mode = 0777;
    uint64_t size = 0;
    if (fs::is_directory(status)) {
        mode |= 0040000;
    } else if (fs::is_regular_file(status)) {
        mode |= 0100000;
        size = fs::file_size(host, error);
        if (error)
            return file_error(error);
    } else if (fs::is_symlink(status)) {
        mode |= 0120000;
    }

    guest_write(memory, out + 0x00, 4, mode);
    guest_write(memory, out + 0x04, 4, 0);
    guest_write(memory, out + 0x08, 4, 0);
    guest_write(memory, out + 0x0c, 8, 0);
    guest_write(memory, out + 0x14, 8, 0);
    guest_write(memory, out + 0x1c, 8, 0);
    guest_write(memory, out + 0x24, 8, size);
    guest_write(memory, out + 0x2c, 8, 4096);
    return 0;
}
}

VshFs::~VshFs()
{
    for (auto &item : files_)
        if (item.handle)
            std::fclose(item.handle);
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
    if (device == "CELL_FS_IOS:BUILTIN_FLASH" && type == "CELL_FS_FAT") {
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
        if (path == "/dev_flash" && !flash_root_.empty()) {
            std::puts("  /dev_flash is already mounted");
            return busy;
        }
    }
    if (path == "/dev_hdd0" && !hdd0_root_.empty()) {
        if (hdd0_mounted_)
            return busy;
        hdd0_mounted_ = true;
        std::puts("  Mounted /dev_hdd0");
        return 0;
    }
    if (path == "/dev_hdd1" && !hdd0_root_.empty()) {
        std::error_code ec;
        fs::create_directories(hdd0_root_ / "_hdd1", ec);
        std::puts("  Mounted /dev_hdd1");
        return 0;
    }
    if (path == "/dev_usb000" && !usb0_root_.empty()) {
        std::puts("  Mounted /dev_usb000");
        return 0;
    }
    if (path == "/dev_bdvd" && !bdvd_root_.empty()) {
        std::puts("  Mounted /dev_bdvd");
        return 0;
    }
    return not_implemented;
}

/* cellFsGetFreeSize: path at 0xc, then a result code, block size and 64-bit block count from 0x18. */
uint32_t VshFs::free_size(guest_image *memory, uint64_t argument, uint64_t size) const
try {
    constexpr uint32_t block = 4096;
    if (size < 0x28)
        return invalid_argument;
    if (!guest_span(memory, argument, size, true))
        return bad_address;
    std::string path;
    if (const auto result = read_guest_string(memory, guest_read(memory, argument + 0xc, 4), path))
        return result;
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;
    guest_write(memory, argument + 0x18, 4, 0);
    guest_write(memory, argument + 0x1c, 4, block);
    guest_write(memory, argument + 0x20, 8, fs::space(resolved.host).available / block);
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

/* cellFsAllocateFileAreaWithoutZeroFill: header {0x28, 0x10, 0x20}, path size and address,
 * 64-bit file size at 0x18, then a result code. */
uint32_t VshFs::allocate_area(guest_image *memory, uint64_t argument, uint64_t size) const
try {
    if (size != 0x28)
        return invalid_argument;
    if (!guest_span(memory, argument, size, true))
        return bad_address;
    if (guest_read(memory, argument, 4) != size || guest_read(memory, argument + 4, 4) != 0x10
        || guest_read(memory, argument + 8, 4) != 0x20)
        return invalid_argument;
    std::string path;
    if (const auto result = read_guest_string(memory, guest_read(memory, argument + 0x10, 4), path))
        return result;
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;
    if (!resolved.writable)
        return access_denied;
    const uint64_t wanted = guest_read(memory, argument + 0x18, 8);
    std::printf("  Allocate %llu bytes for %s\n", static_cast<unsigned long long>(wanted), path.c_str());
    if (fs::file_size(resolved.host) < wanted)
        fs::resize_file(resolved.host, wanted);
    guest_write(memory, argument + 0x20, 4, 0);
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

/* Reads or writes at an offset, and leaves the position of the file alone. The request is {u32 class, u32 operation,
 * u32 0, u32 0, u32 file, u32 buffer, u64 offset, u64 size}, and the answer {u32 result, u32 0, u64 bytes}. */
uint32_t VshFs::transfer_at(guest_image *memory, uint32_t fd, bool write, uint64_t argument, uint64_t size)
{
    if (size != 0x38)
        return invalid_argument;
    if (!guest_span(memory, argument, size, true))
        return bad_address;
    auto *item = file(fd);
    if (!item)
        return bad_fd;
    const int64_t position = host_tell(item->handle);
    const uint64_t offset = guest_read(memory, argument + 0x18, 8);
    if (position < 0 || offset > static_cast<uint64_t>(INT64_MAX))
        return invalid_argument;
    guest_write(memory, argument + 0x30, 8, 0);
    uint32_t result = io_error;
    if (!host_seek(item->handle, static_cast<int64_t>(offset), SEEK_SET)) {
        const auto buffer = guest_read(memory, argument + 0x14, 4), bytes = guest_read(memory, argument + 0x20, 8);
        result = write ? write_file(memory, fd, buffer, bytes, argument + 0x30) : read_file(memory, fd, buffer, bytes, argument + 0x30);
    }
    host_seek(item->handle, position, SEEK_SET);
    guest_write(memory, argument + 0x28, 4, result);
    return 0;
}

uint32_t VshFs::control(guest_image *memory, uint32_t fd, uint32_t operation, uint64_t argument,
                        uint64_t size)
{
    std::printf("LV2 817 sys_fs_fcntl op 0x%08x\n", static_cast<unsigned>(operation));
    if (operation == 0x8000000a || operation == 0x8000000b)
        return transfer_at(memory, fd, operation == 0x8000000b, argument, size);
    if (operation >= 0x80000006 && operation <= 0x80000008) {
        /* The file gets this size. The first two also reserve the disk space, and never make a file smaller. */
        if (!guest_span(memory, argument, 8, false))
            return bad_address;
        const uint64_t wanted = guest_read(memory, argument, 8);
        auto *item = file(fd);
        if (!item)
            return bad_fd;
        std::error_code error;
        if (operation != 0x80000008 && fs::file_size(item->host_path, error) >= wanted && !error)
            return 0;
        return truncate_file(fd, wanted);
    }
    if (operation == 0x80000004) /* once per boot, for no file */
        return 0;
    if ((operation & 0xffffff00u) == 0x80000000u) {
        std::printf("  This operation is not supported\n");
        return not_supported;
    }
    if (operation == 0xc0000002)
        return free_size(memory, argument, size);
    if (operation == 0xe0000017)
        return allocate_area(memory, argument, size);
    if (operation != 0xc0000006 && (operation & 0xffffff00u) == 0xc0000000u)
        return 0;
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

bool VshFs::configure(const char *flash_root, const char *flash2_root, const char *flash3_root,
                      const char *hdd0_root, const char *usb0_root, const char *bdvd_root)
try {
    const auto resolve = [](const char *root, fs::path &destination) {
        if (!root)
            return true;
        std::error_code error;
        destination = fs::canonical(fs::path(std::u8string(root, root + std::strlen(root))), error);
        return !error && fs::is_directory(destination, error);
    };
    return resolve(flash_root, flash_root_) && resolve(flash2_root, flash2_root_)
        && resolve(flash3_root, flash3_root_) && resolve(hdd0_root, hdd0_root_)
        && resolve(usb0_root, usb0_root_) && resolve(bdvd_root, bdvd_root_);
} catch (const fs::filesystem_error &) {
    return false;
}

uint32_t VshFs::resolve_path(const std::string &path, bool allow_missing_leaf,
                             ResolvedPath &resolved) const
{
    if (path.empty() || path[0] != '/')
        return invalid_argument;
    if (path.find_first_of("\\:") != std::string::npos)
        return invalid_argument;

    const auto slash = path.find('/', 1);
    const std::string_view mount(path.data(), slash == std::string::npos ? path.size() : slash);
    const fs::path *root = nullptr;
    bool writable = false;
    fs::path hdd1_tmp;
    if (mount == "/dev_flash" && !flash_root_.empty()) {
        root = &flash_root_;
        writable = false;
    } else if (mount == "/dev_flash2" && !flash2_root_.empty()) {
        root = &flash2_root_;
        writable = true;
    } else if (mount == "/dev_flash3" && flash3_mounted_) {
        root = &flash3_root_;
        writable = true;
    } else if (mount == "/dev_hdd0" && !hdd0_root_.empty()) {
        root = &hdd0_root_;
        writable = true;
    } else if (mount == "/dev_hdd1" && !hdd0_root_.empty()) {
        hdd1_tmp = hdd0_root_ / "_hdd1";
        root = &hdd1_tmp;
        writable = true;
    } else if (mount == "/dev_usb000" && !usb0_root_.empty()) {
        root = &usb0_root_;
        writable = true;
    } else if (mount == "/dev_bdvd" && !bdvd_root_.empty()) {
        root = &bdvd_root_;
        writable = false;
    } else if (mount == "/Silk" && !hdd0_root_.empty()) {
        hdd1_tmp = hdd0_root_ / "_silk";
        std::error_code ec;
        fs::create_directories(hdd1_tmp, ec);
        root = &hdd1_tmp;
        writable = true;
    }
    if (!root)
        return not_implemented;

    /* VSH trusts the project's own PlayStation Network service, services/psn, through this root certificate. The one
     * that it takes the place of is only of use with Sony's servers, which cannot be reached. */
    if (path == "/dev_flash/data/cert/CA05.cer" && !service_root_.empty()) {
        resolved = {service_root_, false};
        return 0;
    }

    fs::path host = *root;
    std::string_view remaining(path);
    remaining.remove_prefix(mount.size());
    while (!remaining.empty()) {
        remaining.remove_prefix(1);
        const auto separator = remaining.find('/');
        const auto part = remaining.substr(0, separator);
        if (part == "..")
            return access_denied;
        if (!part.empty() && part != ".")
            host /= fs::path(std::u8string(part.begin(), part.end()));
        remaining.remove_prefix(part.size());
    }

    std::error_code error;
    if (allow_missing_leaf) {
        const auto parent = fs::canonical(host.parent_path(), error);
        if (error)
            return file_error(error);
        if (std::mismatch(root->begin(), root->end(), parent.begin(), parent.end()).first != root->end())
            return access_denied;
        resolved = {parent / host.filename(), writable};
        return 0;
    }

    host = fs::canonical(host, error);
    if (error)
        return file_error(error);
    if (std::mismatch(root->begin(), root->end(), host.begin(), host.end()).first != root->end())
        return access_denied;
    resolved = {std::move(host), writable};
    return 0;
}

VshFs::Directory *VshFs::directory(uint32_t fd)
{
    const auto index = fd - first_dir_fd;
    if (index >= directories_.size() || directories_[index].entries.empty())
        return nullptr;
    return &directories_[index];
}

VshFs::OpenFile *VshFs::file(uint32_t fd)
{
    const auto index = fd - first_file_fd;
    if (index >= files_.size() || !files_[index].handle)
        return nullptr;
    return &files_[index];
}

uint32_t VshFs::open_file(guest_image *memory, const uint64_t args[6])
try {
    if (!guest_span(memory, args[2], 4, true))
        return bad_address;
    std::string path;
    if (const auto result = read_guest_string(memory, args[0], path))
        return result;
    const uint64_t flags = args[1];
    std::printf("LV2 801 sys_fs_open %s (flags 0x%08x)\n", path.c_str(),
                static_cast<unsigned>(flags));

    const uint64_t access = flags & fs_o_accmode;
    const bool write_access = access == fs_o_wronly || access == fs_o_rdwr;
    const bool create = (flags & fs_o_creat) != 0;
    const bool exclusive = (flags & fs_o_excl) != 0;
    const bool truncate = (flags & fs_o_trunc) != 0;
    const bool append = (flags & fs_o_append) != 0;

    ResolvedPath resolved;
    if (const auto result = resolve_path(path, create, resolved))
        return result;
    if ((write_access || create || truncate || append) && !resolved.writable)
        return access_denied;

    std::error_code error;
    const bool exists = fs::exists(resolved.host, error);
    if (error)
        return file_error(error);
    if (exists && fs::is_directory(resolved.host, error))
        return is_directory;
    if (create && exclusive && exists)
        return already_exists;
    if (!create && !exists)
        return no_entry;

    const auto slot = std::find_if(files_.begin(), files_.end(),
                                   [](const OpenFile &item) { return !item.handle; });
    if (slot == files_.end())
        return too_many_files;

    const char *mode = "rb";
    if (access == fs_o_rdonly) {
        mode = "rb";
    } else if (access == fs_o_wronly) {
        if (append)
            mode = "ab";
        else if (truncate || !exists)
            mode = "wb";
        else
            mode = "r+b";
    } else if (access == fs_o_rdwr) {
        if (append)
            mode = "a+b";
        else if (truncate || !exists)
            mode = "w+b";
        else
            mode = "r+b";
    } else {
        return invalid_argument;
    }

    std::FILE *handle = std::fopen(resolved.host.string().c_str(), mode);
    if (!handle) {
        if (errno == ENOENT)
            return no_entry;
        if (errno == EACCES)
            return access_denied;
        return io_error;
    }

    /* No buffer: VSH's database opens a file more than once, and each has to see what the other wrote. */
    std::setvbuf(handle, nullptr, _IONBF, 0);
    *slot = {handle, std::move(resolved.host), write_access};
    const auto fd = first_file_fd + static_cast<uint32_t>(slot - files_.begin());
    guest_write(memory, args[2], 4, fd);
    std::printf("  Opened file as fd %u\n", fd);
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::read_file(guest_image *memory, uint32_t fd, uint64_t buffer, uint64_t size,
                          uint64_t out)
{
    auto *item = file(fd);
    if (!item)
        return bad_fd;
    if (!guest_span(memory, out, 8, true))
        return bad_address;
    if (!size) {
        guest_write(memory, out, 8, 0);
        return 0;
    }
    auto *dest = guest_span(memory, buffer, static_cast<size_t>(size), true);
    if (!dest)
        return bad_address;
    if (std::exchange(item->wrote, false))
        host_seek(item->handle, 0, SEEK_CUR);
    /* Not straight into guest memory: the host's kernel can't write pages that guest_watch protects. */
    thread_local std::vector<uint8_t> block(256 * 1024);
    size_t read = 0;
    while (read < size) {
        const size_t want = std::min(block.size(), static_cast<size_t>(size) - read);
        const size_t got = std::fread(block.data(), 1, want, item->handle);
        std::memcpy(dest + read, block.data(), got);
        read += got;
        if (got < want)
            break;
    }
    if (read < size && std::ferror(item->handle)) {
        std::clearerr(item->handle);
        return io_error;
    }
    guest_write(memory, out, 8, read);
    return 0;
}

uint32_t VshFs::write_file(guest_image *memory, uint32_t fd, uint64_t buffer, uint64_t size,
                           uint64_t out)
{
    auto *item = file(fd);
    if (!item)
        return bad_fd;
    if (!item->writable)
        return access_denied;
    if (!guest_span(memory, out, 8, true))
        return bad_address;
    if (!size) {
        guest_write(memory, out, 8, 0);
        return 0;
    }
    const auto *src = guest_span(memory, buffer, static_cast<size_t>(size), false);
    if (!src)
        return bad_address;
    if (!std::exchange(item->wrote, true))
        host_seek(item->handle, 0, SEEK_CUR);
    const size_t written = std::fwrite(src, 1, static_cast<size_t>(size), item->handle);
    if (written < size && std::ferror(item->handle)) {
        std::clearerr(item->handle);
        return io_error;
    }
    std::fflush(item->handle);
    guest_write(memory, out, 8, written);
    return 0;
}

uint32_t VshFs::close_file(uint32_t fd)
{
    auto *item = file(fd);
    if (!item)
        return bad_fd;
    std::fclose(item->handle);
    *item = {};
    return 0;
}

uint32_t VshFs::stat_path(guest_image *memory, uint64_t address, uint64_t out)
try {
    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    std::printf("LV2 808 sys_fs_stat %s\n", path.c_str());
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;
    return write_stat(memory, out, resolved.host);
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

/* Lets VSH use the service's root certificate. It checks the SHA-1 of every root certificate's file against a table
 * (0x7023c0, read by 0x588fe0), and finds an issuer by a hash of its name. The service leaves both next to the
 * certificate. Only the running copy of the table changes. */
bool VshFs::trust_service(guest_image *memory)
{
    const char *own = std::getenv("PS3_VSH_PSN_CA");
    std::error_code missing;
    fs::path file = fs::canonical(own ? own : "work/psn/ca.pem", missing);
    if (missing)
        return false;
    fs::path pin = file;
    char digest[41]{}, name[18]{}, key[41]{};
    unsigned subject = 0;
    if (std::FILE *text = std::fopen(pin.replace_extension(".pin").string().c_str(), "r")) {
        const int found = std::fscanf(text, "%40[0-9a-f] %8x\n%17[^\n] %40[0-9a-f]", digest, &subject, name, key);
        std::fclose(text);
        if (found != 4 || std::strlen(digest) != 40 || std::strlen(name) != 17 || std::strlen(key) != 40)
            return false;
    } else {
        return false;
    }
    constexpr uint32_t entry = 0x7023c0 + 4 * 0x30; /* CA05: flag, path, offset, size, digest, subject */
    if (guest_read(memory, entry, 8) != 0x10)
        return false;
    /* The keys of eight kinds of signed document, 24 bytes apart. VSH keeps them XORed (0x22c698). */
    constexpr uint32_t document_keys = 0x683fa0;
    uint8_t *keys = guest_span(memory, document_keys, 8 * 24, false);
    if (!keys)
        return false;
    for (uint32_t i = 0; i < 20; ++i) {
        unsigned byte = 0;
        std::sscanf(digest + i * 2, "%2x", &byte);
        guest_write(memory, entry + 0x14 + i, 1, byte);
        std::sscanf(key + i * 2, "%2x", &byte);
        for (uint32_t kind = 0; kind < 8; ++kind)
            keys[kind * 24 + i] = static_cast<uint8_t>(byte ^ 0x7f);
    }
    guest_write(memory, entry + 0x28, 4, subject);
    service_root_ = std::move(file);
    service_name_ = name;
    for (size_t i = 0; i < memory->count; ++i)
        rename_roots(memory, memory->regions[i].base, memory->regions[i].size);
    return true;
}

void VshFs::rename_roots(guest_image *memory, uint32_t address, uint32_t size) const
{
    uint8_t *data = service_name_.empty() ? nullptr : guest_span(memory, address, size, false);
    if (!data)
        return;
    constexpr std::string_view sony = "SCEI DNAS Root 0"; /* and a digit */
    for (uint8_t *at = data;; at += service_name_.size()) {
        at = std::search(at, data + size, sony.begin(), sony.end());
        if (static_cast<size_t>(data + size - at) < service_name_.size())
            return;
        std::memcpy(at, service_name_.data(), service_name_.size());
    }
}

/* Free bytes in total, and free bytes a process may use. */
void VshFs::power_off() const
{
    /* VSH makes this file when it starts and removes it when it shuts down. */
    std::error_code error;
    if (!hdd0_root_.empty())
        fs::remove(hdd0_root_ / "tmp" / "turnoff", error);
}

uint64_t VshFs::disk_size() const
{
    std::error_code error;
    const fs::space_info space = hdd0_root_.empty() ? fs::space_info{} : fs::space(hdd0_root_, error);
    return error ? 0 : space.capacity;
}

uint32_t VshFs::disk_free(guest_image *memory, uint64_t address, uint64_t total, uint64_t available)
try {
    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;
    if (!guest_span(memory, total, 8, true) || !guest_span(memory, available, 8, true))
        return bad_address;
    const fs::space_info space = fs::space(resolved.host);
    std::printf("LV2 840 sys_fs_disk_free %s: %llu bytes\n", path.c_str(),
                static_cast<unsigned long long>(space.available));
    guest_write(memory, total, 8, space.free);
    guest_write(memory, available, 8, space.available);
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::fstat_file(guest_image *memory, uint32_t fd, uint64_t out)
try {
    auto *item = file(fd);
    if (!item)
        return bad_fd;
    std::fflush(item->handle);
    return write_stat(memory, out, item->host_path);
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::make_directory(guest_image *memory, uint64_t address, uint32_t mode)
try {
    (void)mode;
    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    std::printf("LV2 811 sys_fs_mkdir %s\n", path.c_str());
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, true, resolved))
        return result;
    if (!resolved.writable)
        return access_denied;
    std::error_code error;
    if (fs::exists(resolved.host, error))
        return already_exists;
    if (!fs::create_directory(resolved.host, error))
        return error ? file_error(error) : already_exists;
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::rename_path(guest_image *memory, uint64_t from_addr, uint64_t to_addr)
try {
    std::string from_path, to_path;
    if (const auto result = read_guest_string(memory, from_addr, from_path))
        return result;
    if (const auto result = read_guest_string(memory, to_addr, to_path))
        return result;
    std::printf("LV2 812 sys_fs_rename %s -> %s\n", from_path.c_str(), to_path.c_str());
    ResolvedPath from_res, to_res;
    if (const auto result = resolve_path(from_path, false, from_res))
        return result;
    if (const auto result = resolve_path(to_path, true, to_res))
        return result;
    if (!from_res.writable || !to_res.writable)
        return access_denied;
    std::error_code error;
    fs::rename(from_res.host, to_res.host, error);
    return error ? file_error(error) : 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::remove_directory(guest_image *memory, uint64_t address)
try {
    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    std::printf("LV2 813 sys_fs_rmdir %s\n", path.c_str());
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;
    if (!resolved.writable)
        return access_denied;
    std::error_code error;
    if (!fs::exists(resolved.host, error))
        return no_entry;
    if (!fs::is_directory(resolved.host, error))
        return not_directory;
    if (!fs::remove(resolved.host, error))
        return error ? file_error(error) : no_entry;
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::unlink_path(guest_image *memory, uint64_t address)
try {
    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    std::printf("LV2 814 sys_fs_unlink %s\n", path.c_str());
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;
    if (!resolved.writable)
        return access_denied;
    std::error_code error;
    if (fs::is_directory(resolved.host, error))
        return is_directory;
    if (!fs::remove(resolved.host, error))
        return error ? file_error(error) : no_entry;
    return 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::lseek_file(guest_image *memory, uint32_t fd, int64_t offset, uint32_t whence,
                           uint64_t out)
{
    auto *item = file(fd);
    if (!item)
        return bad_fd;
    if (!guest_span(memory, out, 8, true))
        return bad_address;
    int origin = SEEK_SET;
    if (whence == 0)
        origin = SEEK_SET;
    else if (whence == 1)
        origin = SEEK_CUR;
    else if (whence == 2)
        origin = SEEK_END;
    else
        return invalid_argument;
    if (host_seek(item->handle, offset, origin) != 0)
        return invalid_argument;
    const int64_t pos = host_tell(item->handle);
    if (pos < 0)
        return io_error;
    guest_write(memory, out, 8, static_cast<uint64_t>(pos));
    return 0;
}

uint32_t VshFs::truncate_file(uint32_t fd, uint64_t size)
{
    auto *item = file(fd);
    if (!item)
        return bad_fd;
    if (!item->writable)
        return invalid_argument;
    std::error_code error;
    fs::resize_file(item->host_path, size, error);
    return error ? file_error(error) : 0;
}

uint32_t VshFs::host_file(const std::string &path, fs::path &host, bool &writable) const
{
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, true, resolved))
        return result;
    host = std::move(resolved.host);
    writable = resolved.writable;
    return 0;
}

uint32_t VshFs::truncate_path(guest_image *memory, uint64_t address, uint64_t size, bool only_grow)
try {
    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;
    if (!resolved.writable)
        return access_denied;
    std::error_code error;
    if (only_grow && fs::file_size(resolved.host, error) >= size && !error)
        return 0;
    if (!error)
        fs::resize_file(resolved.host, size, error);
    return error ? file_error(error) : 0;
} catch (const fs::filesystem_error &error) {
    return file_error(error.code());
}

uint32_t VshFs::open_directory(guest_image *memory, uint64_t address, uint64_t out)
try {
    if (!guest_span(memory, out, 4, true))
        return bad_address;

    std::string path;
    if (const auto result = read_guest_string(memory, address, path))
        return result;
    std::printf("LV2 805 sys_fs_opendir %s\n", path.c_str());

    ResolvedPath resolved;
    if (const auto result = resolve_path(path, false, resolved))
        return result;

    std::error_code error;
    if (!fs::is_directory(resolved.host, error))
        return error ? file_error(error) : not_directory;
    const auto slot = std::find_if(directories_.begin(), directories_.end(),
                                   [](const Directory &item) { return item.entries.empty(); });
    if (slot == directories_.end())
        return too_many_files;

    Directory result{{{".", 1}, {"..", 1}}};
    for (fs::directory_iterator it(resolved.host, error), end; !error && it != end; it.increment(error)) {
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
    const auto fd = first_dir_fd + static_cast<uint32_t>(slot - directories_.begin());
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
