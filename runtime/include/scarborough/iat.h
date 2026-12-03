#pragma once

// Apart from memory.h so that generated/iat_table.cpp compiles without the C++ standard library (runtime/freestanding).
#include <cstdint>
#include <cstddef>

namespace scarborough {

struct IatSlotInfo {
    uint32_t    iat_va;
    const char* dll;
    const char* name;     // nullptr if ordinal import
    uint16_t    ordinal;
};

// Generated table of all IAT slots from Bayonetta.exe
const IatSlotInfo* get_iat_slots(size_t* out_count);

} // namespace scarborough
