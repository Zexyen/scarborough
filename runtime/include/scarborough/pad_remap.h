#pragma once
// Controller button remapping applied to the XInput state the game reads.
#include <cstdint>

namespace scarborough {

// Remappable pad inputs, in Button Mapping row order. The D-pad and Start are never remapped.
enum PadInput : int8_t {
    PadA, PadB, PadX, PadY, PadLB, PadRB, PadLT, PadRT, PadL3, PadR3, PadBack,
    kPadInputCount,
    PadNone = -1, // map value: the button does nothing
};

// XInput wButtons bit per input; the triggers are analog bytes, not bits.
constexpr uint16_t kPadInputBits[kPadInputCount] = {
    0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0, 0, 0x0040, 0x0080, 0x0020,
};
constexpr uint16_t kPadRemappableBits = 0xF3E0; // A B X Y LB RB L3 R3 Back
constexpr uint8_t  kPadTriggerThreshold = 30;   // XINPUT_GAMEPAD_TRIGGER_THRESHOLD

using PadMap = int8_t[kPadInputCount]; // physical input -> input the game sees (or PadNone)

// Rewrites btns/lt/rt so each physical input acts as the input map[] assigns to it.
// If no input is mapped to A (confirm) or B (cancel), the physical A or B keeps sending it as well,
// so the pad can never lose its way through the game's menus.
constexpr void remap_pad(const PadMap& map, uint16_t& btns, uint8_t& lt, uint8_t& rt) {
    uint16_t out = btns & static_cast<uint16_t>(~kPadRemappableBits);
    uint8_t  out_lt = 0, out_rt = 0;
    bool a_mapped = false, b_mapped = false;
    for (int i = 0; i < kPadInputCount; ++i) {
        a_mapped = a_mapped || map[i] == PadA;
        b_mapped = b_mapped || map[i] == PadB;
    }
    if (!a_mapped) out |= btns & kPadInputBits[PadA];
    if (!b_mapped) out |= btns & kPadInputBits[PadB];
    for (int i = 0; i < kPadInputCount; ++i) {
        uint8_t level = (i == PadLT) ? lt : (i == PadRT) ? rt : ((btns & kPadInputBits[i]) ? 255 : 0);
        int8_t  to    = map[i];
        if (level == 0 || to < 0 || to >= kPadInputCount) continue;
        if (to == PadLT)      { if (level > out_lt) out_lt = level; }
        else if (to == PadRT) { if (level > out_rt) out_rt = level; }
        else if (level > kPadTriggerThreshold) out |= kPadInputBits[to];
    }
    btns = out;
    lt   = out_lt;
    rt   = out_rt;
}

// Taunt on D-Pad Down: D-pad Down (0x0002) is taken from the game and sent as its taunt input, LB (0x0100).
constexpr uint16_t dpad_down_as_taunt(bool on, uint16_t btns) {
    return (on && (btns & 0x0002)) ? static_cast<uint16_t>((btns & ~0x0002) | kPadInputBits[PadLB]) : btns;
}
static_assert(dpad_down_as_taunt(true, 0x100B) == 0x1109);  // Down becomes LB, the rest stays
static_assert(dpad_down_as_taunt(true, 0x100D) == 0x100D);  // no Down, no change
static_assert(dpad_down_as_taunt(false, 0x0002) == 0x0002); // off (setting or outside gameplay): menus keep Down

namespace pad_remap_check {
constexpr bool run(const PadMap& map, uint16_t b, uint8_t l, uint8_t r, uint16_t eb, uint8_t el, uint8_t er) {
    remap_pad(map, b, l, r);
    return b == eb && l == el && r == er;
}
constexpr PadMap kIdentity = { PadA, PadB, PadX, PadY, PadLB, PadRB, PadLT, PadRT, PadL3, PadR3, PadBack };
constexpr PadMap kSwapped  = { PadB, PadA, PadX, PadRT, PadLB, PadRB, PadLT, PadY, PadNone, PadR3, PadBack };
static_assert(run(kIdentity, 0xF3FF, 77, 200, 0xF3FF, 77, 200));       // identity keeps every bit and trigger level
static_assert(run(kSwapped, 0x1000, 0, 0, 0x2000, 0, 0));              // A acts as B
static_assert(run(kSwapped, 0x3000, 0, 0, 0x3000, 0, 0));              // A+B swapped still both pressed
static_assert(run(kSwapped, 0x8000, 0, 0, 0x0000, 0, 255));            // Y acts as a fully pulled RT
static_assert(run(kSwapped, 0x0000, 0, 200, 0x8000, 0, 0));            // RT acts as Y once past the threshold
static_assert(run(kSwapped, 0x0000, 0, 20, 0x0000, 0, 0));             // ...and not below it
static_assert(run(kSwapped, 0x0040, 0, 0, 0x0000, 0, 0));              // L3 disabled
static_assert(run(kSwapped, 0x001F, 0, 0, 0x001F, 0, 0));              // D-pad and Start pass through
constexpr PadMap kNoConfirm = { PadX, PadNone, PadX, PadY, PadLB, PadRB, PadLT, PadRT, PadL3, PadR3, PadBack };
static_assert(run(kNoConfirm, 0x1000, 0, 0, 0x5000, 0, 0));            // nothing maps to A: physical A still confirms
static_assert(run(kNoConfirm, 0x2000, 0, 0, 0x2000, 0, 0));            // nothing maps to B: physical B still cancels
} // namespace pad_remap_check

} // namespace scarborough
