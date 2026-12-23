/* The databases of protected files, on the host's disk:
 * c++ -std=c++20 -Isrc tests/pfd_test.cpp src/vsh_pfd.cpp src/vsh_fs.cpp guest_image.o -o pfd_test */
#include "vsh_pfd.h"

#include <cstdlib>
#include <cstring>
#include <fstream>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

static uint8_t *memory_at(guest_image *image, uint32_t address) { return guest_span(image, address, 1, true); }

int main()
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "ps3-pfd-test";
    fs::remove_all(root);
    for (const char *name : {"flash", "flash2", "flash3", "hdd0/home"})
        fs::create_directories(root / name);
    guest_image image{};
    CHECK(guest_map(&image, 0x10000, 0x1000, true));
    VshFs files;
    CHECK(files.configure((root / "flash").string().c_str(), (root / "flash2").string().c_str(),
                          (root / "flash3").string().c_str(), (root / "hdd0").string().c_str()));
    VshPfd pfd;
    const auto call = [&](std::initializer_list<uint64_t> list) {
        uint64_t args[8]{};
        std::copy(list.begin(), list.end(), args);
        return pfd.call(&image, files, args);
    };
    const char path[] = "/dev_hdd0/home/PARAM.PFD";
    constexpr uint32_t P = 0x10000, A = 0x10100, B = 0x10200, H = 0x10300, K = 0x10400, OUT = 0x10500;
    std::memcpy(memory_at(&image, P), path, sizeof(path));
    std::memcpy(memory_at(&image, A), "A.DAT", 6);
    std::memcpy(memory_at(&image, B), "B.DAT", 6);
    for (int i = 0; i < 32; ++i)
        *memory_at(&image, H + i) = static_cast<uint8_t>(i * 7 + 1), *memory_at(&image, K + i) = static_cast<uint8_t>(200 - i);

    CHECK(call({18, OUT, P, sizeof(path) - 1, 0, 4}) == 0x80010508);          /* there is none */
    CHECK(call({18, OUT, P, sizeof(path) - 2, 0x42, 4}) == 0x80010509);       /* a wrong length */
    CHECK(call({18, OUT, P, sizeof(path) - 1, 0x42, 9}) == 0x80010513);       /* a wrong version */
    CHECK(call({18, OUT, P, sizeof(path) - 1, 0x42, 4}) == 0);
    uint64_t handle = guest_read(&image, OUT, 4);
    CHECK(call({8, handle, A, 5, H, OUT, OUT + 16, OUT + 32}) == 0x80010508);
    CHECK(call({4, handle, A, 5}) == 0 && call({4, handle, A, 5}) == 0x80010507);
    CHECK(call({7, handle, A, 5, H, K, K + 16, 1234}) == 0);
    CHECK(call({11, handle, A, 5, 5, H}) == 0 && call({11, handle, A, 5, 6, H}) == 0x80010509);
    CHECK(call({6, handle, A, 5, B, 5}) == 0);
    CHECK(call({2, handle}) == 0 && call({2, handle}) == 0x80010509);

    /* All of it is there after a restart. */
    CHECK(call({18, OUT, P, sizeof(path) - 1, 2, 4}) == 0);
    handle = guest_read(&image, OUT, 4);
    CHECK(call({8, handle, B, 5, H, OUT, OUT + 16, OUT + 32}) == 0);
    CHECK(!std::memcmp(memory_at(&image, OUT), memory_at(&image, K), 32) && guest_read(&image, OUT + 32, 8) == 1234);
    CHECK(call({12, handle, B, 5, 5, OUT}) == 0 && !std::memcmp(memory_at(&image, OUT), memory_at(&image, H), 20));
    CHECK(call({19, handle, OUT, OUT + 8, OUT + 16}) == 0);
    CHECK(guest_read(&image, OUT, 8) == 114 && guest_read(&image, OUT + 8, 8) == 1 && guest_read(&image, OUT + 16, 8) == 4);
    CHECK(call({14, handle, OUT}) == 0 && !std::strcmp(reinterpret_cast<char *>(memory_at(&image, OUT)), "B.DAT"));
    CHECK(call({15, handle, OUT}) == 0x80010506);
    CHECK(call({5, handle, B, 5}) == 0 && call({5, handle, B, 5}) == 0x80010508);
    for (int i = 0; i < 115; ++i) {
        std::snprintf(reinterpret_cast<char *>(memory_at(&image, A)), 16, "F%03d", i);
        CHECK(call({4, handle, A, 4}) == (i < 114 ? 0u : 0x80010506u));
    }

    /* A file of another make stays as it is. */
    std::ofstream(root / "hdd0/home/PARAM.PFD", std::ios::binary) << std::string(0x8000, 'x');
    CHECK(call({18, OUT, P, sizeof(path) - 1, 0x42, 4}) == 0x8001051b);
    fs::remove_all(root);
    guest_release(&image);
    std::puts("The protected file database passes.");
}
