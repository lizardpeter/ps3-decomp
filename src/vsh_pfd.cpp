#include "vsh_pfd.h"

#include <algorithm>
#include <cinttypes>
#include <cstring>

namespace {
/* The kernel's own results. It adds 0x80010500 to all but 0. */
constexpr unsigned bad_state = 5, full = 6, exists = 7, missing = 8, invalid = 9, damaged = 0xf, other_version = 0x13,
                  not_a_database = 0x1b, no_operation = 0x1d;
constexpr size_t name_room = 65, room = 114, header_size = 0x78, record_size = 0x110, file_size = 0x8000;
constexpr char mark[16] = "ps3-decomp pfd1";

void store(uint8_t *out, uint64_t value)
{
    for (int i = 7; i >= 0; --i, value >>= 8)
        out[i] = static_cast<uint8_t>(value);
}

uint64_t load_word(const uint8_t *in)
{
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value = value << 8 | in[i];
    return value;
}

/* The length comes with each string, and the byte behind it is 0. */
unsigned read_name(guest_image *memory, uint64_t address, uint64_t length, size_t limit, std::string &out)
{
    if (!address || length >= limit)
        return invalid;
    const uint8_t *text = guest_span(memory, address, length + 1, false);
    if (!text || text[length])
        return invalid;
    out.assign(reinterpret_cast<const char *>(text));
    return 0;
}
}

VshPfd::Record *VshPfd::Database::find(const std::string &name)
{
    const auto found = std::find_if(records.begin(), records.end(), [&](const Record &r) { return r.name == name; });
    return found == records.end() ? nullptr : &*found;
}

bool VshPfd::Database::load()
{
    std::vector<uint8_t> data(file_size);
    std::FILE *in = std::fopen(host.string().c_str(), "rb");
    if (!in)
        return false;
    const bool whole = std::fread(data.data(), 1, data.size(), in) == data.size();
    std::fclose(in);
    const uint64_t count = load_word(&data[0x70]);
    if (!whole || load_word(&data[0]) != 0x50464442 || std::memcmp(&data[0x10], mark, sizeof(mark)) || count > room)
        return false;
    version = load_word(&data[8]);
    records.clear();
    for (uint64_t i = 0; i < count; ++i) {
        const uint8_t *at = &data[header_size + i * record_size];
        Record record;
        record.name.assign(reinterpret_cast<const char *>(at + 8), strnlen(reinterpret_cast<const char *>(at + 8), name_room - 1));
        std::copy_n(at + 0x50, record.keys.size(), record.keys.begin());
        std::copy_n(at + 0x90, record.hashes.size(), record.hashes.begin());
        record.size = load_word(at + 0x108);
        records.push_back(std::move(record));
    }
    return true;
}

bool VshPfd::Database::save() const
{
    std::vector<uint8_t> data(file_size);
    store(&data[0], 0x50464442); /* "PFDB" */
    store(&data[8], version);
    std::memcpy(&data[0x10], mark, sizeof(mark));
    store(&data[0x60], room / 2);
    store(&data[0x68], room);
    store(&data[0x70], records.size());
    for (size_t i = 0; i < records.size(); ++i) {
        uint8_t *at = &data[header_size + i * record_size];
        std::memcpy(at + 8, records[i].name.data(), records[i].name.size());
        std::copy(records[i].keys.begin(), records[i].keys.end(), at + 0x50);
        std::copy(records[i].hashes.begin(), records[i].hashes.end(), at + 0x90);
        store(at + 0x108, records[i].size);
    }
    /* A new file takes the place of the old one, so that a crash leaves one of the two. */
    std::filesystem::path fresh = host;
    fresh += ".new";
    std::FILE *out = std::fopen(fresh.string().c_str(), "wb");
    if (!out)
        return false;
    const bool written = std::fwrite(data.data(), 1, data.size(), out) == data.size();
    if (std::fclose(out) || !written)
        return false;
    std::error_code error;
    std::filesystem::rename(fresh, host, error);
    return !error;
}

/* (18, out handle, path, length, open flags, version) */
unsigned VshPfd::open(guest_image *memory, const VshFs &fs, const uint64_t args[8])
{
    std::string path;
    if (!args[1] || !guest_span(memory, args[1], 4, true))
        return invalid;
    if (const unsigned result = read_name(memory, args[2], args[3], 0x101, path))
        return result;
    const uint32_t flags = args[0] == 1 ? 0x42 : static_cast<uint32_t>(args[4]);
    const uint64_t version = args[0] == 18 ? args[5] : 3;
    Database database;
    bool writable = false;
    if (fs.host_file(path, database.host, writable) || (!writable && (flags & 3)))
        return bad_state;
    std::error_code error;
    const bool there = std::filesystem::exists(database.host, error) && !error;
    if (!there && !(flags & 0x40))
        return missing;
    if (!there || flags & 0x200) {
        if (version != 3 && version != 4)
            return other_version;
        database.version = version;
        if (!database.save())
            return bad_state;
    } else {
        if (!database.load())
            return not_a_database;
        if ((version || flags & 3) && version != database.version)
            return other_version;
    }
    const uint32_t handle = next_handle_;
    next_handle_ += 0x100;
    guest_write(memory, args[1], 4, handle);
    databases_.emplace(handle, std::move(database));
    std::printf("  Protected files of %s: handle 0x%08x\n", path.c_str(), handle);
    return 0;
}

uint32_t VshPfd::call(guest_image *memory, const VshFs &fs, const uint64_t args[8])
{
    std::printf("LV2 861 protected files (%" PRIu64 ")\n", args[0]);
    const unsigned result = run(memory, fs, args);
    return result ? UINT32_C(0x80010500) | result : 0;
}

unsigned VshPfd::run(guest_image *memory, const VshFs &fs, const uint64_t args[8])
{
    if (args[0] == 1 || args[0] == 17 || args[0] == 18)
        return open(memory, fs, args);
    const auto found = databases_.find(static_cast<uint32_t>(args[1]));
    if (found == databases_.end())
        return invalid;
    Database &database = found->second;
    const auto give = [memory](uint64_t address, const uint8_t *data, size_t size) {
        uint8_t *out = guest_span(memory, address, size, true);
        if (out)
            std::copy_n(data, size, out);
        return out ? 0u : static_cast<unsigned>(invalid);
    };

    /* These are about the whole database. */
    switch (args[0]) {
    case 2:
        databases_.erase(found);
        return 0;
    case 3:
    case 19: { /* room, used, version */
        const uint64_t values[3] = {room, database.records.size(), database.version};
        for (int i = 0; i < (args[0] == 3 ? 2 : 3); ++i) {
            if (!args[2 + i])
                continue;
            if (!guest_span(memory, args[2 + i], 8, true))
                return invalid;
            guest_write(memory, args[2 + i], 8, values[i]);
        }
        return 0;
    }
    case 14: /* the first name, and 15: the next one */
        database.next = 0;
        [[fallthrough]];
    case 15: {
        if (database.next >= database.records.size())
            return full;
        const std::string &name = database.records[database.next].name;
        const unsigned result = give(args[2], reinterpret_cast<const uint8_t *>(name.c_str()), name.size() + 1);
        if (!result)
            ++database.next;
        return result;
    }
    case 4: case 5: case 6: case 7: case 8: case 11: case 12:
        break;
    default:
        std::printf("  This operation is not supported\n");
        return no_operation;
    }

    std::string name;
    if (const unsigned result = read_name(memory, args[2], args[3], name_room, name))
        return result;
    Record *record = database.find(name);
    if (args[0] == 4) { /* add */
        if (database.records.size() >= room)
            return full;
        if (record)
            return exists;
        database.records.emplace_back().name = name;
        return database.save() ? 0 : bad_state;
    }
    if (!record)
        return missing;
    switch (args[0]) {
    case 5: /* remove */
        database.records.erase(database.records.begin() + (record - database.records.data()));
        break;
    case 6: { /* rename */
        std::string fresh;
        if (const unsigned result = read_name(memory, args[4], args[5], name_room, fresh))
            return result;
        if (database.find(fresh))
            return exists;
        record->name = fresh;
        break;
    }
    case 7:   /* set the two keys and the size, and 8: get them. A wrong hash gives wrong keys, as on a console. */
    case 8: {
        const uint8_t *hash = guest_span(memory, args[4], 20, false);
        const bool set = args[0] == 7;
        uint8_t *keys[2] = {guest_span(memory, args[5], 16, !set), guest_span(memory, args[6], 16, !set)};
        if (!hash || !keys[0] || !keys[1] || (!set && !guest_span(memory, args[7], 8, true)))
            return invalid;
        for (size_t i = 0; i < 32; ++i) {
            if (set)
                record->keys[i] = keys[i / 16][i % 16] ^ hash[i % 16];
            else
                keys[i / 16][i % 16] = record->keys[i] ^ hash[i % 16];
        }
        if (!set) {
            guest_write(memory, args[7], 8, record->size);
            return 0;
        }
        record->size = args[7];
        break;
    }
    case 11: /* set one of six hashes, and 12: get it */
    case 12: {
        if (args[4] > 5)
            return invalid;
        uint8_t *hash = &record->hashes[args[4] * 20];
        if (args[0] == 12)
            return give(args[5], hash, 20);
        const uint8_t *in = guest_span(memory, args[5], 20, false);
        if (!in)
            return invalid;
        std::copy_n(in, 20, hash);
        break;
    }
    }
    return database.save() ? 0 : bad_state;
}
