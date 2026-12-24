#include "vsh_prx.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <utility>

namespace {
constexpr uint32_t invalid_argument = 0x80010002;
constexpr uint32_t not_implemented = 0x80010003;
constexpr uint32_t no_entry = 0x80010006;
constexpr uint32_t no_memory = 0x80010004;
constexpr uint32_t unknown_id = 0x80010005;
constexpr uint32_t first_module_id = 0x23000000;
constexpr uint32_t prx_already_loaded = 0x80011910;
constexpr uint32_t prx_unknown_module = 0x8001112e;
constexpr uint32_t prx_cannot_stop = 0x80011136;
constexpr uint32_t prx_not_removable = 0x80011138;
constexpr uint32_t bad_address = 0x8001000d;
constexpr uint32_t export_size = 0x1c;
constexpr uint32_t import_size = 0x2c;
constexpr uint32_t library_export = 1;
constexpr uint32_t import_weak = 0x0008;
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
        if (guest_read(memory, record + 10, 2))
            return not_implemented;
        if (!imports && !(attributes & library_export))
            return not_implemented;

        std::string name;
        if (!read_name(memory, guest_read(memory, record + 16, 4), name))
            return bad_address;
        const auto nids = guest_read(memory, record + 20, 4);
        const auto addresses = guest_read(memory, record + 24, 4);
        const bool weak = (attributes & import_weak) != 0;
        if (imports) {
            if (functions && (!nids || !addresses || !guest_span(memory, nids, functions * 4, false)
                              || !guest_span(memory, addresses, functions * 4, true)))
                return bad_address;
            for (uint32_t index = 0; index < functions; ++index) {
                const auto nid = static_cast<uint32_t>(guest_read(memory, nids + 4 * index, 4));
                const auto slot = static_cast<uint32_t>(addresses + 4 * index);
                Symbol symbol{name, nid, SymbolKind::function};
                imports->push_back({std::move(symbol), slot,
                                    static_cast<uint32_t>(guest_read(memory, slot, 4)), weak});
            }
            // Variable imports (record + 28/+32) use vstub relocation chains patched
            // statically across .text/.data by tools/vsh_lift.py.
            (void)variables;
            continue;
        }
        const uint32_t count = functions + variables;
        if (count && (!nids || !addresses || !guest_span(memory, nids, count * 4, false)
                      || !guest_span(memory, addresses, count * 4, false)))
            return bad_address;
        for (uint32_t index = 0; index < count; ++index) {
            const auto nid = static_cast<uint32_t>(guest_read(memory, nids + 4 * index, 4));
            const auto slot = static_cast<uint32_t>(addresses + 4 * index);
            Symbol symbol{name, nid, index < functions ? SymbolKind::function : SymbolKind::data};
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
                                 LoadedModule *owner)
{
    for (const auto &[symbol, value] : exports) {
        const auto found = exports_.find(symbol);
        if (found != exports_.end() && (owner || found->second != value))
            return invalid_argument;
    }
    if (owner)
        owner->exports = exports;
    exports_.merge(exports);
    for (auto &request : pending_)
        imports.push_back(std::move(request));
    pending_.clear();

    for (auto &request : imports) {
        if (!guest_span(memory, request.slot, 4, true))
            continue;
        const auto found = exports_.find(request.symbol);
        if (found == exports_.end()) {
            pending_.push_back(std::move(request));
        } else {
            guest_write(memory, request.slot, 4, found->second);
            if (owner && owner->exports.contains(request.symbol))
                owner->bindings.push_back(std::move(request));
        }
    }
    return 0;
}

void VshPrxRegistry::unpublish(guest_image *memory, LoadedModule &module)
{
    for (const auto &[symbol, address] : module.exports)
        exports_.erase(symbol);
    module.exports.clear();
    for (auto &request : module.bindings) {
        if (!guest_span(memory, request.slot, 4, true))
            continue;
        guest_write(memory, request.slot, 4, request.original);
        pending_.push_back(std::move(request));
    }
    module.bindings.clear();
}

VshPrxRegistry::LoadedModule *VshPrxRegistry::find_module(uint64_t id)
{
    for (auto &module : modules_)
        if (module.id == id && module.state != ModuleState::absent)
            return &module;
    return nullptr;
}

uint32_t VshPrxRegistry::load_module(guest_image *memory, lv2_boot *lv2, uint64_t path_address,
                                     uint32_t container_id, uint64_t flags, uint64_t options,
                                     bool use_container)
{
    std::string path;
    if (!read_name(memory, path_address, path, 1024))
        return bad_address;
    if (use_container)
        std::printf("LV2 497 load PRX %s (container 0x%08" PRIx32 ", flags 0x%" PRIx64 ")\n",
                    path.c_str(), container_id, flags);
    else
        std::printf("LV2 480 load PRX %s (flags 0x%" PRIx64 ")\n", path.c_str(), flags);

    size_t count = 0;
    const auto *catalog = vsh_aot_prx_modules(&count);
    const PrxModuleImage *image = nullptr;
    size_t catalog_index = 0;
    for (size_t i = 0; i < count; ++i) {
        if (path == catalog[i].guest_path) {
            image = &catalog[i];
            catalog_index = i;
            break;
        }
    }
    if (!image) {
        /* VSH handles this like a missing file, so the rest of the XMB goes on. */
        std::printf("[PRX] %s is not part of this build\n", path.c_str());
        return no_entry;
    }
    if (flags)
        return not_implemented;

    if (modules_.size() < count)
        modules_.resize(count);
    auto &slot = modules_[catalog_index];
    if (slot.state != ModuleState::absent)
        return prx_already_loaded;
    if (options && !guest_span(memory, options, 8, false))
        return bad_address;

    lv2_memory_container *container = nullptr;
    if (use_container) {
        container = lv2_boot_get_container(lv2, container_id);
        if (!container)
            return unknown_id;
    }

    const auto &[text, data] = image->segments;
    const uint32_t text_size = (data.address > text.address && text.address + text.size > data.address)
                                   ? (data.address - text.address)
                                   : text.size;
    const auto size = (data.address + data.size - image->base + 0xffffu) & ~0xffffu;
    if (container && size > container->size - container->allocated)
        return no_memory;
    if (!guest_map(memory, text.address, text_size, false))
        return no_memory;
    if (!guest_map(memory, data.address, data.size, true)) {
        guest_unmap(memory, text.address);
        return no_memory;
    }
    std::memcpy(guest_span(memory, text.address, text_size, false),
                image->bytes + (text.address - image->base), text_size);
    std::memcpy(guest_span(memory, data.address, data.size, false),
                image->bytes + (data.address - image->base), data.size);
    if (loaded) {
        loaded(memory, text.address, text_size);
        loaded(memory, data.address, data.size);
    }
    guest_protect(memory, text.address);

    Exports unused;
    std::vector<Import> imports;
    auto result = read_table(memory, image->imports, image->import_size, unused, &imports);
    size_t linked = 0;
    size_t weak_unresolved = 0;
    if (!result) {
        for (const auto &request : imports) {
            if (!exports_.contains(request.symbol)) {
                if (request.weak) {
                    ++weak_unresolved;
                    continue;
                }
                const auto &[library, nid, kind] = request.symbol;
                std::printf("Missing %s import %s NID 0x%08" PRIx32 "\n",
                            image->name, library.c_str(), nid);
                result = not_implemented;
                break;
            }
        }
    }
    if (result) {
        guest_unmap(memory, data.address);
        guest_unmap(memory, text.address);
        return result;
    }
    for (const auto &request : imports) {
        const auto found = exports_.find(request.symbol);
        if (found != exports_.end()) {
            guest_write(memory, request.slot, 4, found->second);
            ++linked;
        } else if (request.weak) {
            pending_.push_back(request);
        }
    }

    if (container)
        container->allocated += size;
    slot.image = image;
    slot.id = first_module_id + static_cast<uint32_t>(catalog_index);
    slot.container = container;
    slot.allocation = size;
    slot.state = ModuleState::loaded;
    std::printf("Mapped %s, id 0x%08" PRIx32 ", linked %zu function imports",
                image->name, slot.id, linked);
    if (weak_unresolved)
        std::printf(" (%zu weak unresolved)", weak_unresolved);
    std::putchar('\n');
    return slot.id;
}

uint32_t VshPrxRegistry::module_lifecycle(guest_image *memory, uint64_t id, uint64_t options,
                                          bool start)
{
    auto *module = find_module(id);
    if (!module)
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
        const auto required = start ? ModuleState::loaded : ModuleState::started;
        if (module->state != required)
            return invalid_argument;
        const auto *image = module->image;
        if (start) {
            Exports exports;
            if (const auto status = read_table(memory, image->exports, image->export_size, exports, nullptr))
                return status;
            if (const auto status = publish(memory, std::move(exports), {}, module))
                return status;
        }
        const auto descriptor = start ? image->start_descriptor : image->stop_descriptor;
        guest_write(memory, options + 0x10, 8, descriptor ? static_cast<uint64_t>(descriptor) : UINT64_MAX);
        if (size == 0x28)
            guest_write(memory, options + 0x20, 8, UINT64_MAX);
        module->state = start ? ModuleState::starting : ModuleState::stopping;
        std::printf("LV2 %u supplied %s %s descriptor 0x%08" PRIx32 "\n",
                    start ? 481u : 482u, image->name, start ? "start" : "stop", descriptor);
        return 0;
    }
    case 2: {
        const auto required = start ? ModuleState::starting : ModuleState::stopping;
        if (module->state != required)
            return invalid_argument;
        const auto result = guest_read(memory, options + 0x18, 8);
        if (!start && result) {
            module->state = ModuleState::started;
            return prx_cannot_stop;
        }
        if (!start || result) {
            unpublish(memory, *module);
            module->state = ModuleState::stopped;
            if (start) {
                unload_module(memory, id, 0);
                return static_cast<uint32_t>(result);
            }
            std::printf("LV2 482 %s module_stop completed\n", module->image->name);
        } else {
            module->state = ModuleState::started;
            std::printf("LV2 481 %s module_start returned resident\n", module->image->name);
        }
        return 0;
    }
    default:
        return not_implemented;
    }
}

uint32_t VshPrxRegistry::unload_module(guest_image *memory, uint64_t id, uint64_t flags)
{
    auto *module = find_module(id);
    if (!module)
        return prx_unknown_module;
    if (flags)
        return not_implemented;
    if (module->state != ModuleState::loaded && module->state != ModuleState::stopped)
        return prx_not_removable;

    const auto *image = module->image;
    for (const auto &segment : image->segments)
        guest_unmap(memory, segment.address);
    if (module->container)
        module->container->allocated -= module->allocation;
    std::printf("LV2 483 unloaded %s\n", image->name);
    *module = {};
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

uint32_t VshPrxRegistry::get_module_id_by_name(guest_image *memory, uint64_t name_address)
{
    std::string name;
    if (!read_name(memory, name_address, name))
        return bad_address;
    for (const auto &module : modules_) {
        if (module.state != ModuleState::absent && module.image && name == module.image->name) {
            std::printf("LV2 496 get_module_id_by_name(%s) -> 0x%08" PRIx32 "\n", name.c_str(), module.id);
            return module.id;
        }
    }
    std::printf("LV2 496 get_module_id_by_name(%s) -> UNKNOWN_MODULE\n", name.c_str());
    return UINT32_C(0x8001112e);
}

/* {u64 size, u32, u32 room, u32 count, u32 identifiers, u32 levels, u32} */
uint32_t VshPrxRegistry::get_module_list(guest_image *memory, uint64_t flags, uint64_t options)
{
    if (!(flags & 2))
        return 0;
    if (!guest_span(memory, options, 0x18, true))
        return bad_address;
    const auto size = guest_read(memory, options, 8);
    if ((size != 0x18 && size != 0x20) || !guest_span(memory, options, size, true))
        return invalid_argument;
    const auto room = static_cast<uint32_t>(guest_read(memory, options + 12, 4));
    const auto list = guest_read(memory, options + 20, 4);
    const auto levels = size == 0x20 ? guest_read(memory, options + 24, 4) : 0;
    uint32_t count = 0;
    for (const auto &module : modules_) {
        if (module.state == ModuleState::absent || !module.image || count == room)
            continue;
        for (const auto target : {list, levels}) {
            if (!target)
                continue;
            if (!guest_span(memory, target + 4ull * count, 4, true))
                return bad_address;
            guest_write(memory, target + 4ull * count, 4, target == list ? module.id : 0);
        }
        ++count;
    }
    guest_write(memory, options + 16, 4, count);
    return 0;
}

/* {u64 0x10, u32 information}. The information is {u64 size, char name[30], u8 version[2], u32 attribute, u32 start,
 * u32 stop, u32 all segments, u32 path, u32 path room, u32 segments, u32 segment room}, and in the long form the
 * addresses and sizes of the exports and imports. A segment is five 64-bit words: address, size in the file, size in
 * memory, index, type. */
uint32_t VshPrxRegistry::get_module_info(guest_image *memory, uint64_t id, uint64_t options)
{
    if (!guest_span(memory, options, 0x10, false))
        return bad_address;
    if (guest_read(memory, options, 8) != 0x10)
        return invalid_argument;
    const auto info = guest_read(memory, options + 8, 4);
    if (!guest_span(memory, info, 0x48, true))
        return bad_address;
    const auto size = guest_read(memory, info, 8);
    if ((size != 0x48 && size != 0x58) || !guest_span(memory, info, size, true))
        return invalid_argument;
    const auto *module = find_module(id);
    if (!module || !module->image)
        return UINT32_C(0x8001112e);
    const auto &image = *module->image;

    const auto path = guest_read(memory, info + 0x38, 4), path_room = guest_read(memory, info + 0x3c, 4);
    const auto segments = guest_read(memory, info + 0x40, 4), segment_room = guest_read(memory, info + 0x44, 4);
    const std::string name = image.name, file = image.guest_path;
    char title[30]{};
    name.copy(title, sizeof(title) - 1);
    std::memcpy(guest_span(memory, info + 8, 30, true), title, sizeof(title));
    guest_write(memory, info + 0x26, 2, 0x0101);
    guest_write(memory, info + 0x28, 4, 0);
    guest_write(memory, info + 0x2c, 4, image.start_descriptor ? image.start_descriptor : UINT32_MAX);
    guest_write(memory, info + 0x30, 4, image.stop_descriptor ? image.stop_descriptor : UINT32_MAX);
    guest_write(memory, info + 0x34, 4, 2);
    if (path && path_room) {
        auto *target = guest_span(memory, path, path_room, true);
        if (!target)
            return bad_address;
        std::memset(target, 0, path_room);
        file.copy(reinterpret_cast<char *>(target), path_room - 1);
    }
    uint32_t count = 0;
    for (; segments && count < 2 && count < segment_room; ++count) {
        const auto at = segments + 40ull * count;
        if (!guest_span(memory, at, 40, true))
            return bad_address;
        const uint64_t words[5] = {image.segments[count].address, image.segments[count].size, image.segments[count].size,
                                   count, 1};
        for (unsigned word = 0; word < 5; ++word)
            guest_write(memory, at + 8 * word, 8, words[word]);
    }
    guest_write(memory, info + 0x44, 4, count);
    if (size == 0x58) {
        guest_write(memory, info + 0x48, 4, image.exports);
        guest_write(memory, info + 0x4c, 4, image.export_size);
        guest_write(memory, info + 0x50, 4, image.imports);
        guest_write(memory, info + 0x54, 4, image.import_size);
    }
    return 0;
}
