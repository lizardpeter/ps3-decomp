#ifndef PS3_VSH_PRX_H
#define PS3_VSH_PRX_H

#include "lv2_boot.h"

#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <vector>

struct PrxModuleImage {
    struct Segment {
        uint32_t address;
        uint32_t size;
    };

    const char *name;
    const char *guest_path;
    const uint8_t *bytes;
    uint32_t base;
    Segment segments[2];
    uint32_t exports;
    uint32_t export_size;
    uint32_t imports;
    uint32_t import_size;
    uint32_t start_descriptor;
    uint32_t stop_descriptor;
};

#ifdef __cplusplus
extern "C" {
#endif

const PrxModuleImage *vsh_aot_prx_modules(size_t *count);

#ifdef __cplusplus
}
#endif

class VshPrxRegistry {
public:
    uint32_t load_module(guest_image *memory, lv2_boot *lv2, uint64_t path_address,
                         uint32_t container_id, uint64_t flags, uint64_t options,
                         bool use_container);
    uint32_t module_lifecycle(guest_image *memory, uint64_t id, uint64_t options, bool start);
    uint32_t unload_module(guest_image *memory, uint64_t id, uint64_t flags);
    uint32_t register_module(guest_image *memory, uint64_t name, uint64_t options);
    uint32_t register_library(guest_image *memory, uint64_t address);
    uint32_t get_module_id_by_name(guest_image *memory, uint64_t name_address);
    uint32_t get_module_list(guest_image *memory, uint64_t flags, uint64_t options);
    uint32_t get_module_info(guest_image *memory, uint64_t id, uint64_t options);

    /* Called for each segment of a module that was just put into memory. */
    std::function<void(guest_image *memory, uint32_t address, uint32_t size)> loaded;

private:
    enum class SymbolKind { function, data };
    using Symbol = std::tuple<std::string, uint32_t, SymbolKind>;

    struct Import {
        Symbol symbol;
        uint32_t slot;
        uint32_t original;
        bool weak{};
    };

    using Exports = std::map<Symbol, uint32_t>;

    enum class ModuleState { absent, loaded, starting, started, stopping, stopped };

    struct LoadedModule {
        const PrxModuleImage *image{};
        uint32_t id{};
        ModuleState state{ModuleState::absent};
        lv2_memory_container *container{};
        uint32_t allocation{};
        Exports exports;
        std::vector<Import> bindings;
    };

    static uint32_t read_table(guest_image *memory, uint64_t address, uint32_t size,
                               Exports &exports, std::vector<Import> *imports);
    uint32_t publish(guest_image *memory, Exports exports, std::vector<Import> imports,
                     LoadedModule *owner = nullptr);
    void unpublish(guest_image *memory, LoadedModule &module);
    LoadedModule *find_module(uint64_t id);

    std::vector<LoadedModule> modules_;
    Exports exports_;
    std::vector<Import> pending_;
};

#endif
