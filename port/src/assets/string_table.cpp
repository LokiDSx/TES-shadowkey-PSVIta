#include "assets/string_table.h"

#include <cstdint>
#include <cstdio>
#include <fstream>

#include "assets/cyrillic_bytes.h"
#ifdef SK_VITA
#include <cctype>
#include <map>

#include "engine/gamepad_map.h"
#endif

namespace sk {

namespace {

// M99: Latin-1, not ASCII. The four other languages SetLanguage can load are
// full of accented letters (German's "Nächste Seite", French's "Français"),
// and every one of them is below U+0100. The text renderer already treats
// each byte as a codepoint into the real N-Gage font (bitmap_font.cpp), which
// carries the Latin-1 block, so keeping the byte is all it takes to draw them.
// Cyrillic (the Russian overlay) has no byte of its own below U+0100, so it
// travels in the free 0x80..0xFF bytes instead -- see assets/cyrillic_bytes.h.
std::string Utf16LeToLatin1(const std::vector<uint16_t>& units) {
    std::string out;
    out.reserve(units.size());
    for (uint16_t u : units) {
        if (u == 0) break;  // trailing NUL
        // M137: TM and the ellipsis travel as their Windows-1252 bytes --
        // see bitmap_font.cpp's GlyphFor.
        if (u == 0x2122) {
            out.push_back(static_cast<char>(0x99));
        } else if (u == 0x2026) {
            out.push_back(static_cast<char>(0x85));
        } else if (const unsigned char cyr = CyrillicByteFor(u)) {
            // The Russian overlay's letters, and the two punctuation
            // marks its prose uses above Latin-1, in their free bytes.
            out.push_back(static_cast<char>(cyr));
        } else {
            out.push_back(u < 0x100 ? static_cast<char>(static_cast<unsigned char>(u)) : '?');
        }
    }
    return out;
}

#ifdef SK_VITA
// The N-Gage keypad key a default-bound slot is *named* by in the shipped
// prose ("key 5", "key *"), or 0 for the four d-pad slots and the two
// softkeys -- no string names those with a digit, and the d-pad/slot words
// ("Up", "Left") are not keypad names in the first place.
char SlotProseChar(sk::ButtonSlot slot) {
    switch (slot) {
        case sk::ButtonSlot::Key1: return '1';
        case sk::ButtonSlot::Key2: return '2';
        case sk::ButtonSlot::Key3: return '3';
        case sk::ButtonSlot::Key4: return '4';
        case sk::ButtonSlot::Key5: return '5';
        case sk::ButtonSlot::Key6: return '6';
        case sk::ButtonSlot::Key7: return '7';
        case sk::ButtonSlot::Key8: return '8';
        case sk::ButtonSlot::Key9: return '9';
        case sk::ButtonSlot::Key0: return '0';
        case sk::ButtonSlot::KeyStar: return '*';
        case sk::ButtonSlot::KeyHash: return '#';
        default: return 0;
    }
}

// `key <slot>` -> the Vita control that performs the slot's default
// action. Built once, out of the default binding table itself
// (InputState::AssignDefaultBindings) rather than a second copy of it, so
// the prose and the scheme cannot drift apart.
const std::map<char, std::string>& VitaKeyProseLabels() {
    static const std::map<char, std::string> labels = [] {
        std::map<char, std::string> out;
        const sk::InputState defaults;
        for (int i = 0; i < static_cast<int>(sk::Action::kCount); ++i) {
            const sk::Action action = static_cast<sk::Action>(i);
            const char key = SlotProseChar(static_cast<sk::ButtonSlot>(defaults.binding(action)));
            if (key == 0) continue;
            if (const char* label = sk::PadControlLabel(action)) out.emplace(key, label);
        }
        return out;
    }();
    return labels;
}

// Rewrites every `key <slot>` mention in `text` to that slot's control:
// "Press key 5 to use equipped item." -> "Press R to use equipped item."
// The match starts on a word boundary, so item and quest names built from
// the same letters ("skey1", "Shadowkey 1") are left alone; the gap
// between the word and the key is optional, so "key5" goes too.
void RewriteVitaKeyProse(std::string* text) {
    const std::map<char, std::string>& labels = VitaKeyProseLabels();
    const std::string& in = *text;
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        const bool wordStart =
            i == 0 || std::isalpha(static_cast<unsigned char>(in[i - 1])) == 0;
        if (wordStart && i + 3 <= in.size() &&
            std::tolower(static_cast<unsigned char>(in[i])) == 'k' &&
            std::tolower(static_cast<unsigned char>(in[i + 1])) == 'e' &&
            std::tolower(static_cast<unsigned char>(in[i + 2])) == 'y') {
            size_t j = i + 3;
            while (j < in.size() && (in[j] == ' ' || in[j] == '\t')) ++j;
            if (j < in.size()) {
                const auto found = labels.find(in[j]);
                if (found != labels.end()) {
                    out += found->second;
                    i = j + 1;
                    continue;
                }
            }
        }
        out += in[i];
        ++i;
    }
    *text = std::move(out);
}
#endif  // SK_VITA

}  // namespace

bool StringTable::Load(const std::string& path) {
    entries_.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::printf("StringTable: could not open %s\n", path.c_str());
        return false;
    }

    uint32_t count = 0;
    f.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!f) {
        std::printf("StringTable: %s too short for header\n", path.c_str());
        return false;
    }

    entries_.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t charCount = 0;
        f.read(reinterpret_cast<char*>(&charCount), sizeof(charCount));
        if (!f) {
            std::printf("StringTable: %s truncated at entry %u\n", path.c_str(), i);
            return false;
        }
        std::vector<uint16_t> units(charCount);
        if (charCount > 0) {
            f.read(reinterpret_cast<char*>(units.data()),
                   static_cast<std::streamsize>(charCount) * 2);
            if (!f) {
                std::printf("StringTable: %s truncated in entry %u's text\n", path.c_str(), i);
                return false;
            }
        }
        std::string entry = Utf16LeToLatin1(units);
#ifdef SK_VITA
        // The shipped prose that names a keypad key outright -- "Press key
        // 5 to use equipped item." (2157, the dagger help), "Use 'key 5'
        // to exit" (3786, the quest log's title) -- carries no [KD_*]
        // token, so ParseActionText never sees it, and a Vita has no
        // keypad for it to name. Rewritten here, once, to the pad control
        // that key's default action comes out of; Get() stays a plain
        // lookup. The Russian overlay's own key phrasing is Cyrillic,
        // which travels in its free bytes (assets/cyrillic_bytes.h) and
        // draws through the placeholder font like any other text -- but
        // its untranslated English hints (2157 and friends) are
        // rewritten like any other.
        RewriteVitaKeyProse(&entry);
#endif
        entries_.push_back(std::move(entry));
    }
    return true;
}

std::string StringTable::Get(int id) const {
    if (id < 0 || static_cast<size_t>(id) >= entries_.size()) return "?";
    return entries_[static_cast<size_t>(id)];
}

}  // namespace sk
