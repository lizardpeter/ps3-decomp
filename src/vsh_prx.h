#ifndef PS3_VSH_PRX_H
#define PS3_VSH_PRX_H

#include "guest_image.h"

#include <map>
#include <string>
#include <tuple>
#include <vector>

class VshPrxRegistry {
public:
    uint32_t register_module(guest_image *memory, uint64_t name, uint64_t options);
    uint32_t register_library(guest_image *memory, uint64_t address);

private:
    enum class SymbolKind { function, data };
    using Symbol = std::tuple<std::string, uint32_t, SymbolKind>;

    struct Import {
        Symbol symbol;
        uint32_t slot;
    };

    using Exports = std::map<Symbol, uint32_t>;

    static uint32_t read_table(guest_image *memory, uint64_t address, uint32_t size,
                               Exports &exports, std::vector<Import> *imports);
    uint32_t publish(guest_image *memory, Exports exports, std::vector<Import> imports);

    Exports exports_;
    std::vector<Import> pending_;
};

#endif
