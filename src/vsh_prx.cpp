#include "vsh_prx.h"

#include <cinttypes>
#include <cstdio>
#include <utility>

namespace {
constexpr uint32_t invalid_argument = 0x80010002;
constexpr uint32_t not_implemented = 0x80010003;
constexpr uint32_t bad_address = 0x8001000d;
constexpr uint32_t export_size = 0x1c;
constexpr uint32_t import_size = 0x2c;
constexpr uint32_t library_export = 1;
constexpr uint32_t import_function_references = 0x2000;

bool read_name(guest_image *memory, uint64_t address, std::string &name)
{
    if (!address || address > UINT32_MAX)
        return false;
    for (size_t i = 0; i < 128; ++i) {
        const auto *byte = guest_span(memory, address + i, 1, false);
        if (!byte)
            return false;
        if (!*byte)
            return !name.empty();
        name += static_cast<char>(*byte);
    }
    return false;
}
}

uint32_t VshPrxRegistry::read_table(guest_image *memory, uint64_t address, uint32_t size,
                                    Exports &exports, std::vector<Import> *imports)
{
    if (!size)
        return 0;
    if (!address || !guest_span(memory, address, size, false))
        return bad_address;

    const uint32_t descriptor_size = imports ? import_size : export_size;
    for (uint32_t offset = 0; offset < size;) {
        const uint64_t record = address + offset;
        const auto stride = static_cast<uint32_t>(guest_read(memory, record, 1));
        if (stride != descriptor_size || stride > size - offset)
            return invalid_argument;
        offset += stride;

        const auto functions = static_cast<uint32_t>(guest_read(memory, record + 6, 2));
        const auto variables = static_cast<uint32_t>(guest_read(memory, record + 8, 2));
        const auto attributes = guest_read(memory, record + 4, 2);
        if (guest_read(memory, record + 10, 2) || (imports && (variables || (attributes & import_function_references))))
            return not_implemented;
        if (!imports && !(attributes & library_export))
            return not_implemented;

        std::string name;
        if (!read_name(memory, guest_read(memory, record + 16, 4), name))
            return bad_address;
        const auto nids = guest_read(memory, record + 20, 4);
        const auto addresses = guest_read(memory, record + 24, 4);
        const uint32_t count = functions + variables;
        if (count && (!nids || !addresses || !guest_span(memory, nids, count * 4, false)
                      || !guest_span(memory, addresses, count * 4, imports != nullptr)))
            return bad_address;

        for (uint32_t index = 0; index < count; ++index) {
            const auto nid = static_cast<uint32_t>(guest_read(memory, nids + 4 * index, 4));
            const auto slot = static_cast<uint32_t>(addresses + 4 * index);
            Symbol symbol{name, nid, index < functions ? SymbolKind::function : SymbolKind::data};
            if (imports) {
                imports->push_back({std::move(symbol), slot});
                continue;
            }
            const auto value = static_cast<uint32_t>(guest_read(memory, slot, 4));
            // Function values are PPU descriptors. Data values can be absolute symbols.
            if (index < functions && (!value || !guest_span(memory, value, 8, false)))
                return bad_address;
            const auto [entry, inserted] = exports.emplace(std::move(symbol), value);
            if (!inserted && entry->second != value)
                return invalid_argument;
        }
    }
    return 0;
}

uint32_t VshPrxRegistry::publish(guest_image *memory, Exports exports, std::vector<Import> imports)
{
    for (const auto &[symbol, value] : exports) {
        const auto found = exports_.find(symbol);
        if (found != exports_.end() && found->second != value)
            return invalid_argument;
    }
    exports_.merge(exports);
    for (auto &request : pending_)
        imports.push_back(std::move(request));
    pending_.clear();

    for (auto &request : imports) {
        const auto found = exports_.find(request.symbol);
        if (found == exports_.end())
            pending_.push_back(std::move(request));
        else
            guest_write(memory, request.slot, 4, found->second);
    }
    return 0;
}

uint32_t VshPrxRegistry::register_module(guest_image *memory, uint64_t name_address, uint64_t options)
{
    if (!options || !guest_span(memory, options, 8, false))
        return bad_address;
    if (guest_read(memory, options, 8) != 0x30)
        return not_implemented;
    if (!guest_span(memory, options, 0x30, false))
        return bad_address;

    std::string name;
    if (!read_name(memory, name_address, name))
        return bad_address;
    const auto type = guest_read(memory, options + 8, 8);
    const auto exports_address = guest_read(memory, options + 0x18, 4);
    const auto exports_size = static_cast<uint32_t>(guest_read(memory, options + 0x1c, 4));
    const auto imports_address = guest_read(memory, options + 0x20, 4);
    const auto imports_size = static_cast<uint32_t>(guest_read(memory, options + 0x24, 4));
    if (type == 2 && !exports_size && !imports_size) {
        const auto handler = static_cast<uint32_t>(guest_read(memory, options + 0x28, 4));
        std::printf("LV2 484 registered %s handler 0x%08" PRIx32 "\n", name.c_str(), handler);
        return 0;
    }
    if (type != 1)
        return not_implemented;

    Exports exports;
    std::vector<Import> imports;
    if (const auto result = read_table(memory, exports_address, exports_size, exports, nullptr))
        return result;
    if (const auto result = read_table(memory, imports_address, imports_size, exports, &imports))
        return result;
    const auto export_count = exports.size();
    const auto import_count = imports.size();
    if (const auto result = publish(memory, std::move(exports), std::move(imports)))
        return result;
    std::printf("LV2 484 registered %s with %zu exports and %zu function imports (%zu pending)\n",
                name.c_str(), export_count, import_count, pending_.size());
    return 0;
}

uint32_t VshPrxRegistry::register_library(guest_image *memory, uint64_t address)
{
    Exports exports;
    if (const auto result = read_table(memory, address, export_size, exports, nullptr))
        return result;
    const auto export_count = exports.size();
    if (const auto result = publish(memory, std::move(exports), {}))
        return result;
    std::printf("LV2 486 registered library 0x%08" PRIx64 " with %zu exports (%zu pending)\n",
                address, export_count, pending_.size());
    return 0;
}
