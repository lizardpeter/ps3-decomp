#include "vsh_prx.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <utility>

namespace {
constexpr uint32_t invalid_argument = 0x80010002;
constexpr uint32_t not_implemented = 0x80010003;
constexpr uint32_t no_memory = 0x80010004;
constexpr uint32_t unknown_id = 0x80010005;
constexpr uint32_t boot_utility_id = 0x23000000;
constexpr uint32_t prx_already_loaded = 0x80011910;
constexpr uint32_t prx_unknown_module = 0x8001112e;
constexpr uint32_t prx_cannot_stop = 0x80011136;
constexpr uint32_t prx_not_removable = 0x80011138;
constexpr uint32_t bad_address = 0x8001000d;
constexpr uint32_t export_size = 0x1c;
constexpr uint32_t import_size = 0x2c;
constexpr uint32_t library_export = 1;
constexpr uint32_t import_function_references = 0x2000;

bool read_name(guest_image *memory, uint64_t address, std::string &name, size_t limit = 128)
{
    if (!address || address > UINT32_MAX)
        return false;
    for (size_t i = 0; i < limit; ++i) {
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
                imports->push_back({std::move(symbol), slot, static_cast<uint32_t>(guest_read(memory, slot, 4))});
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

uint32_t VshPrxRegistry::publish(guest_image *memory, Exports exports, std::vector<Import> imports,
                                 bool utility)
{
    for (const auto &[symbol, value] : exports) {
        const auto found = exports_.find(symbol);
        if (found != exports_.end() && (utility || found->second != value))
            return invalid_argument;
    }
    if (utility)
        utility_exports_ = exports;
    exports_.merge(exports);
    for (auto &request : pending_)
        imports.push_back(std::move(request));
    pending_.clear();

    for (auto &request : imports) {
        const auto found = exports_.find(request.symbol);
        if (found == exports_.end()) {
            pending_.push_back(std::move(request));
        } else {
            guest_write(memory, request.slot, 4, found->second);
            if (utility_exports_.contains(request.symbol))
                utility_bindings_.push_back(std::move(request));
        }
    }
    return 0;
}

void VshPrxRegistry::unpublish_boot_utility(guest_image *memory)
{
    for (const auto &[symbol, address] : utility_exports_)
        exports_.erase(symbol);
    utility_exports_.clear();
    for (auto &request : utility_bindings_) {
        guest_write(memory, request.slot, 4, request.original);
        pending_.push_back(std::move(request));
    }
    utility_bindings_.clear();
}

uint32_t VshPrxRegistry::load_boot_utility(guest_image *memory, lv2_boot *lv2, const uint64_t args[4])
{
    std::string path;
    if (!read_name(memory, args[0], path, 1024))
        return bad_address;
    std::printf("LV2 497 load PRX %s (container 0x%08" PRIx64 ", flags 0x%" PRIx64 ")\n",
                path.c_str(), args[1], args[2]);
    const auto *utility = vsh_aot_boot_utility();
    if (!utility || path != "/dev_flash/sys/internal/libfs_utility2.sprx" || args[2])
        return not_implemented;
    if (utility_state_ != BootUtilityState::absent)
        return prx_already_loaded;
    if (args[3] && !guest_span(memory, args[3], 8, false))
        return bad_address;
    auto *container = lv2_boot_get_container(lv2, static_cast<uint32_t>(args[1]));
    if (!container)
        return unknown_id;
    const auto &[text, data] = utility->segments;
    const auto size = (data.address + data.size - utility->base + 0xffffu) & ~0xffffu;
    if (size > container->size - container->allocated)
        return no_memory;
    if (!guest_map(memory, text.address, text.size, false))
        return no_memory;
    if (!guest_map(memory, data.address, data.size, true)) {
        guest_unmap(memory, text.address);
        return no_memory;
    }
    for (const auto &segment : utility->segments)
        std::memcpy(guest_span(memory, segment.address, segment.size, false),
                    utility->bytes + (segment.address - utility->base), segment.size);

    Exports unused;
    std::vector<Import> imports;
    auto result = read_table(memory, utility->imports, utility->import_size, unused, &imports);
    if (!result) {
        for (const auto &request : imports)
            if (!exports_.contains(request.symbol)) {
                const auto &[library, nid, kind] = request.symbol;
                std::printf("Missing boot utility import %s NID 0x%08" PRIx32 "\n", library.c_str(), nid);
                result = not_implemented;
                break;
            }
    }
    if (result) {
        guest_unmap(memory, data.address);
        guest_unmap(memory, text.address);
        return result;
    }
    for (const auto &request : imports)
        guest_write(memory, request.slot, 4, exports_.at(request.symbol));

    container->allocated += size;
    utility_container_ = container;
    utility_allocation_ = size;
    utility_state_ = BootUtilityState::loaded;
    std::printf("Mapped libfs_utility2, id 0x%08" PRIx32 ", linked %zu function imports\n",
                boot_utility_id, imports.size());
    return boot_utility_id;
}

uint32_t VshPrxRegistry::boot_utility_lifecycle(guest_image *memory, uint64_t id, uint64_t options,
                                                bool start)
{
    if (id != boot_utility_id || utility_state_ == BootUtilityState::absent)
        return not_implemented;
    if (!guest_span(memory, options, 8, false))
        return bad_address;
    const auto size = guest_read(memory, options, 8);
    if (size != 0x20 && size != 0x28)
        return invalid_argument;
    if (!guest_span(memory, options, size, true))
        return bad_address;

    switch (guest_read(memory, options + 8, 8) & 0xf) {
    case 1: {
        const auto required = start ? BootUtilityState::loaded : BootUtilityState::started;
        if (utility_state_ != required)
            return invalid_argument;
        const auto *utility = vsh_aot_boot_utility();
        if (start) {
            Exports exports;
            if (const auto status = read_table(memory, utility->exports, utility->export_size, exports, nullptr))
                return status;
            if (const auto status = publish(memory, std::move(exports), {}, true))
                return status;
        }
        const auto descriptor = start ? utility->start_descriptor : utility->stop_descriptor;
        guest_write(memory, options + 0x10, 8, descriptor);
        if (size == 0x28)
            guest_write(memory, options + 0x20, 8, UINT64_MAX);
        utility_state_ = start ? BootUtilityState::starting : BootUtilityState::stopping;
        std::printf("LV2 %u supplied libfs_utility2 %s descriptor 0x%08" PRIx32 "\n",
                    start ? 481u : 482u, start ? "start" : "stop", descriptor);
        return 0;
    }
    case 2: {
        const auto required = start ? BootUtilityState::starting : BootUtilityState::stopping;
        if (utility_state_ != required)
            return invalid_argument;
        const auto result = guest_read(memory, options + 0x18, 8);
        if (!start && result) {
            utility_state_ = BootUtilityState::started;
            return prx_cannot_stop;
        }
        if (!start || result) {
            unpublish_boot_utility(memory);
            utility_state_ = BootUtilityState::stopped;
            if (start) {
                unload_boot_utility(memory, id, 0);
                return static_cast<uint32_t>(result);
            }
            std::puts("LV2 482 libfs_utility2 module_stop completed");
        } else {
            utility_state_ = BootUtilityState::started;
            std::puts("LV2 481 libfs_utility2 module_start returned resident");
        }
        return 0;
    }
    default:
        return not_implemented;
    }
}

uint32_t VshPrxRegistry::unload_boot_utility(guest_image *memory, uint64_t id, uint64_t flags)
{
    if (id != boot_utility_id || utility_state_ == BootUtilityState::absent)
        return prx_unknown_module;
    if (flags)
        return not_implemented;
    if (utility_state_ != BootUtilityState::loaded && utility_state_ != BootUtilityState::stopped)
        return prx_not_removable;

    const auto *utility = vsh_aot_boot_utility();
    for (const auto &segment : utility->segments)
        guest_unmap(memory, segment.address);
    utility_container_->allocated -= utility_allocation_;
    utility_container_ = nullptr;
    utility_allocation_ = 0;
    utility_state_ = BootUtilityState::absent;
    std::puts("LV2 483 unloaded libfs_utility2 and released its container allocation");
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
