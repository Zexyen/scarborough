// Stand-in for the lifted game code (generated/func_table.cpp and iat_table.cpp). The release workflow compiles it into
// a game.so the same way a player's PC compiles the real one, to link the prebuilt runtime against it. Not shipped.
#include "scarborough/dispatch.h"
#include "scarborough/iat.h"

namespace scarborough {

void register_all_guest_functions() {}

const IatSlotInfo* get_iat_slots(size_t* out_count) {
    if (out_count) *out_count = 0;
    return nullptr;
}

} // namespace scarborough
