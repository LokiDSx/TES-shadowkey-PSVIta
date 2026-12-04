#pragma once

// Cyrillic in an 8-bit string: how the Russian overlay's text survives a
// port whose strings are one byte per character.
//
// Utf16LeToLatin1 (string_table.cpp) folds everything past Latin-1 to
// '?', so without a home for them the overlay's ~122k Cyrillic units
// would draw as question marks. The home is the 0x80..0xFF bytes no
// shipped table speaks in: a scan of all twelve stringtable.* files
// found 38 of those bytes taken by Latin-1 letters the other five
// languages need, 0x85/0x99 are M137's Windows-1252 pair (and must stay
// unique), and the remaining 88 are free -- more than enough for the 68
// codepoints below (Russian's 66 letters plus U+2019 and U+2116).
//
// Encoding and decoding both read the same two lists -- free bytes in
// ascending order, codepoints in the order below -- so the encoder
// (string_table.cpp, menu_executable.cpp's Alpha.txt reader) and the
// decoder (bitmap_font.cpp's GlyphFor) cannot drift apart. Latin-1
// itself is untouched: a mapped byte is never one a table uses, so the
// four other languages' accents keep their bytes.

#include <cstdint>

namespace sk {

// CyrillicCodeAt(i) for i in [0, kCyrillicCodeCount): the codepoints
// that get a byte, in assignment order.
inline constexpr int kCyrillicCodeCount = 68;

namespace cyrillic_detail {

constexpr bool IsReservedByte(int b) {
    // The 38 Latin-1 bytes the shipped tables use (scanned across all
    // twelve stringtable.* files) plus M137's Windows-1252 pair.
    constexpr int kReserved[] = {
        0x85, 0x99, 0xA0, 0xA1, 0xA9, 0xBF, 0xC0, 0xC1, 0xC2, 0xC4, 0xC8, 0xC9,
        0xCA, 0xCD, 0xD6, 0xDA, 0xDC, 0xDF, 0xE0, 0xE1, 0xE2, 0xE4, 0xE7, 0xE8,
        0xE9, 0xEA, 0xEB, 0xEC, 0xED, 0xEE, 0xEF, 0xF1, 0xF2, 0xF3, 0xF4, 0xF6,
        0xF9, 0xFA, 0xFB, 0xFC,
    };
    for (int r : kReserved) {
        if (r == b) return true;
    }
    return false;
}

constexpr char32_t CodeAt(int i) {
    if (i == 0) return 0x0401;             // Ё
    if (i <= 32) return 0x040F + i;         // А..Я
    if (i <= 64) return 0x042F + (i - 32);  // а..я
    if (i == 65) return 0x0451;             // ё
    if (i == 66) return 0x2019;             // ’ (the overlay's apostrophe)
    return 0x2116;                          // №
}

// Both directions of the map, computed once at compile time from the
// two lists above. codeOfByte[] is indexed by the byte itself (0 where
// the byte is not a mapped one) so the per-character decode in
// bitmap_font.cpp is a single array read; encoding walks byteOfCode[],
// which only happens while loading text.
struct ByteMap {
    char32_t codeOfByte[256];
    unsigned char byteOfCode[kCyrillicCodeCount];
    char32_t codeOfIndex[kCyrillicCodeCount];

    constexpr ByteMap() : codeOfByte{}, byteOfCode{}, codeOfIndex{} {
        int freeBytes = 0;
        for (int b = 0x80; b <= 0xFF; ++b) {
            if (IsReservedByte(b)) continue;
            if (freeBytes < kCyrillicCodeCount) {
                byteOfCode[freeBytes] = static_cast<unsigned char>(b);
                codeOfByte[b] = CodeAt(freeBytes);
            }
            ++freeBytes;
        }
        for (int i = 0; i < kCyrillicCodeCount; ++i) codeOfIndex[i] = CodeAt(i);
    }
};

inline constexpr ByteMap kMap{};

}  // namespace cyrillic_detail

// The byte `cp` travels as, or 0 when `cp` is not one of the mapped
// codepoints (the caller keeps its own answer for those, '?' say).
inline unsigned char CyrillicByteFor(char32_t cp) {
    for (int i = 0; i < kCyrillicCodeCount; ++i) {
        if (cyrillic_detail::kMap.codeOfIndex[i] == cp)
            return cyrillic_detail::kMap.byteOfCode[i];
    }
    return 0;
}

// The codepoint byte `b` stands for, or 0 when `b` is not a mapped byte.
inline char32_t CyrillicCodeAtFor(unsigned char b) {
    return cyrillic_detail::kMap.codeOfByte[b];
}

}  // namespace sk
