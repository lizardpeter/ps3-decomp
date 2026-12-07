#ifndef PS3_VSH_PRX_H
#define PS3_VSH_PRX_H

#include "lv2_boot.h"

#include <map>
#include <string>
#include <tuple>
#include <vector>

struct BootUtilityImage {
    struct Segment {
        uint32_t address;
        uint32_t size;
    };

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

const BootUtilityImage *vsh_aot_boot_utility();

class VshPrxRegistry {
public:
    uint32_t load_boot_utility(guest_image *memory, lv2_boot *lv2, const uint64_t args[4]);
    uint32_t boot_utility_lifecycle(guest_image *memory, uint64_t id, uint64_t options, bool start);
    uint32_t unload_boot_utility(guest_image *memory, uint64_t id, uint64_t flags);
    uint32_t register_module(guest_image *memory, uint64_t name, uint64_t options);
    uint32_t register_library(guest_image *memory, uint64_t address);

private:
    enum class SymbolKind { function, data };
    using Symbol = std::tuple<std::string, uint32_t, SymbolKind>;

    struct Import {
        Symbol symbol;
        uint32_t slot;
        uint32_t original;
    };

    using Exports = std::map<Symbol, uint32_t>;

    static uint32_t read_table(guest_image *memory, uint64_t address, uint32_t size,
                               Exports &exports, std::vector<Import> *imports);
    uint32_t publish(guest_image *memory, Exports exports, std::vector<Import> imports,
                     bool utility = false);
    void unpublish_boot_utility(guest_image *memory);

    enum class BootUtilityState { absent, loaded, starting, started, stopping, stopped };
    BootUtilityState utility_state_{};

    lv2_memory_container *utility_container_{};
    uint32_t utility_allocation_{};
    Exports utility_exports_;
    std::vector<Import> utility_bindings_;
    Exports exports_;
    std::vector<Import> pending_;
};

#endif
