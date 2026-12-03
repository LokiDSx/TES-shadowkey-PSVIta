#pragma once
#include <array>
#include <optional>

#include "engine/input_state.h"

namespace sk {

// M119: controller support -- which N-Gage key each pad control presses.
//
// A pad is a *second keyboard*, in the only sense the engine has: it presses
// and releases the same 21 InputState slots engine/pc_key_map.h maps PC keys
// onto. Nothing downstream learns a pad exists, so every screen, every
// script and the key-configuration menu behave exactly as they do from the
// keyboard.
//
// The layout is a modern first-person one, not a copy of the N-Gage keypad:
//
//     control          in the 3D view                 in a menu
//     ---------------  -----------------------------  -----------------
//     left stick       walk forward/back, sidestep    move the selection
//     right stick      turn left/right, look up/down  move the selection
//     d-pad            the N-Gage d-pad: walk / turn  move the selection
//     A                Use (doors, people, pickups)   confirm
//     B                open the menu                  back
//     Start            open the menu                  back
//     X                character manager              character manager
//     Y                jump                           jump
//     RT / LT          right / left hand              right / left hand
//     RB / LB          cycle right / left hand queue  (same)
//     Back (View)      map                            map
//
// Everything that is an *action* (walk, turn, use, jump, the hands, the
// queues, the map, the character manager) goes through the action table,
// so it follows the player's own bindings: rebind Use to Key 6 in Customize
// Controls and A still uses. The d-pad and the menu directions are the
// N-Gage's own d-pad slots, which is what the menus read. A and B/Start in
// a menu are the two softkeys, which are not rebindable in the engine
// either.
//
// **A held control keeps the key it pressed.** The slot is chosen on the
// press and released on the release, never re-chosen in between. Without
// that, holding A to open a door that starts a conversation would, the
// moment the conversation opened, turn into a held *confirm* -- and pick
// the first dialogue row before the player had read it (the sister port hit
// exactly this: tes-travels-decomp's "a held button closing the screen it
// just opened").
enum class PadControl : int {
    DpadUp, DpadDown, DpadLeft, DpadRight,
    A, B, X, Y,
    LB, RB, LT, RT,
    Back, Start, L3, R3,
    LStickUp, LStickDown, LStickLeft, LStickRight,
    RStickUp, RStickDown, RStickLeft, RStickRight,
    kCount,
};
constexpr int kPadControlCount = static_cast<int>(PadControl::kCount);

// One poll of a pad: which controls are held (sticks and triggers already
// folded to digital by the reader).
struct PadFrame {
    std::array<bool, kPadControlCount> held{};
    bool connected = false;
};

// The slot `control` presses right now. `gameplay` is true while the 3D view
// owns the input, false while any screen is up.
inline std::optional<ButtonSlot> PadControlSlot(PadControl control, bool gameplay,
                                                const InputState& input) {
    auto bound = [&](Action action) -> std::optional<ButtonSlot> {
        const int slot = input.binding(action);
        if (slot < 0 || slot >= static_cast<int>(ButtonSlot::kCount)) return std::nullopt;
        return static_cast<ButtonSlot>(slot);
    };
    switch (control) {
        // SK_VITA: the d-pad's vertical half switches a hand's action queue
        // in the 3D view (up = the right hand's, down = the left's). A Vita
        // has no button left for it -- L/R are the two hands, the face
        // buttons are Use/Jump/Character/Menu, Select is the map -- and
        // walking forward/back is the left stick's own job, so up/down is
        // the only free direction. The horizontal half keeps its N-Gage
        // turn (the right stick turns too). Menus do not see any of this:
        // main.cpp clears `inGame` on every OpenMenu, so `gameplay` is
        // false while a screen is up and navigation still reads the d-pad
        // slots. Windows keeps the old mapping -- m119 asserts it.
#ifdef SK_VITA
        case PadControl::DpadUp:
            return gameplay ? bound(Action::CycleRightQueue) : ButtonSlot::Up;
        case PadControl::DpadDown:
            return gameplay ? bound(Action::CycleLeftQueue) : ButtonSlot::Down;
#else
        case PadControl::DpadUp: return ButtonSlot::Up;
        case PadControl::DpadDown: return ButtonSlot::Down;
#endif
        case PadControl::DpadLeft: return ButtonSlot::Left;
        case PadControl::DpadRight: return ButtonSlot::Right;

        case PadControl::LStickUp: return gameplay ? bound(Action::MoveForward) : ButtonSlot::Up;
        case PadControl::LStickDown:
            return gameplay ? bound(Action::MoveBackward) : ButtonSlot::Down;
        case PadControl::LStickLeft:
            return gameplay ? bound(Action::SideStepLeft) : ButtonSlot::Left;
        case PadControl::LStickRight:
            return gameplay ? bound(Action::SideStepRight) : ButtonSlot::Right;
        case PadControl::RStickUp: return gameplay ? bound(Action::LookUp) : ButtonSlot::Up;
        case PadControl::RStickDown: return gameplay ? bound(Action::LookDown) : ButtonSlot::Down;
        case PadControl::RStickLeft: return gameplay ? bound(Action::TurnLeft) : ButtonSlot::Left;
        case PadControl::RStickRight:
            return gameplay ? bound(Action::TurnRight) : ButtonSlot::Right;

        case PadControl::A: return gameplay ? bound(Action::Use) : ButtonSlot::LeftSelectionKey;
        case PadControl::B:
        case PadControl::Start: return ButtonSlot::RightSelectionKey;
        case PadControl::X: return bound(Action::CharacterManager);
        case PadControl::Y: return bound(Action::Jump);
        case PadControl::RT: return bound(Action::UseRightAction);
        case PadControl::LT: return bound(Action::UseLeftAction);
        case PadControl::RB: return bound(Action::CycleRightQueue);
        case PadControl::LB: return bound(Action::CycleLeftQueue);
        case PadControl::Back: return bound(Action::MapToggle);

        case PadControl::L3:
        case PadControl::R3:
        case PadControl::kCount: break;
    }
    return std::nullopt;
}

// The physical control `action` comes out of, spelled for text that has to
// name a button rather than a key: the hint strings' `[KD_*]` substitution
// (simkin_bindings/action_text.cpp), the Configure Keys screen's "current
// definition" row (simkin_bindings/menu_executable.cpp), and the prose
// hints StringTable rewrites at load (assets/string_table.cpp). All three
// call sites are `#ifdef SK_VITA` too -- the labels describe the Vita's
// layout (including the d-pad queue switch above), which a PC pad does not
// have, and a PC player reads the keyboard name anyway.
//
// This is `PadControlSlot` read backwards, and unlike the engine's slot
// label ("Key 5") it deliberately does *not* follow a rebind: a pad
// control presses whichever slot the action is bound to, so the button
// that performs Use is Cross before and after the player moves Use's slot
// in Customize Controls. nullptr for an action no control maps to.
//
// The names are ASCII on purpose -- the text renderer folds everything
// past Latin-1 to '?', so a symbol glyph or a localized name would not
// survive the string table in either language.
#ifdef SK_VITA
inline const char* PadControlLabel(Action action) {
    switch (action) {
        case Action::MoveForward: return "left stick up";
        case Action::MoveBackward: return "left stick down";
        case Action::TurnLeft: return "right stick left";
        case Action::TurnRight: return "right stick right";
        case Action::SideStepLeft: return "left stick left";
        case Action::SideStepRight: return "left stick right";
        case Action::LookUp: return "right stick up";
        case Action::LookDown: return "right stick down";
        case Action::Jump: return "Triangle";
        case Action::Use: return "Cross";
        case Action::UseRightAction: return "R";
        case Action::UseLeftAction: return "L";
        case Action::CycleRightQueue: return "d-pad up";
        case Action::CycleLeftQueue: return "d-pad down";
        case Action::MapToggle: return "Select";
        case Action::CharacterManager: return "Square";
        default: return nullptr;
    }
}
#endif  // SK_VITA

// Turns successive PadFrames into slot presses and releases.
class GamepadMapper {
public:
    // Applies one poll. `setSlot(slot, padHeld)` is called for each slot
    // whose pad-held state changes -- the caller ORs that with whatever the
    // keyboard is holding on the same slot, so a key and a button on one
    // slot never release each other.
    template <typename SetSlot>
    void Update(const PadFrame& frame, bool gameplay, const InputState& input, SetSlot&& setSlot) {
        for (int c = 0; c < kPadControlCount; ++c) {
            const bool held = frame.connected && frame.held[static_cast<size_t>(c)];
            const bool was = latched_[static_cast<size_t>(c)] >= 0;
            if (held == was) continue;
            if (held) {
                const auto slot = PadControlSlot(static_cast<PadControl>(c), gameplay, input);
                if (!slot) continue;  // an unmapped control stays unlatched
                const int s = static_cast<int>(*slot);
                latched_[static_cast<size_t>(c)] = s;
                if (count_[static_cast<size_t>(s)]++ == 0) setSlot(*slot, true);
            } else {
                Release(c, setSlot);
            }
        }
    }

    // Lets go of everything (the window lost focus, or the pad vanished).
    template <typename SetSlot>
    void ReleaseAll(SetSlot&& setSlot) {
        for (int c = 0; c < kPadControlCount; ++c) {
            if (latched_[static_cast<size_t>(c)] >= 0) Release(c, setSlot);
        }
    }

    bool SlotHeld(ButtonSlot slot) const { return count_[static_cast<size_t>(slot)] > 0; }

private:
    template <typename SetSlot>
    void Release(int c, SetSlot& setSlot) {
        const int s = latched_[static_cast<size_t>(c)];
        latched_[static_cast<size_t>(c)] = -1;
        if (--count_[static_cast<size_t>(s)] == 0) setSlot(static_cast<ButtonSlot>(s), false);
    }

    std::array<int, kPadControlCount> latched_ = MakeUnlatched();
    std::array<int, static_cast<size_t>(ButtonSlot::kCount)> count_{};

    static std::array<int, kPadControlCount> MakeUnlatched() {
        std::array<int, kPadControlCount> a{};
        a.fill(-1);
        return a;
    }
};

}  // namespace sk
