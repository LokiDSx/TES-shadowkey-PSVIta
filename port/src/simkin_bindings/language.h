#pragma once

// M99: the six languages, `engine+0x14a4c`.
//
// The shipped game carries six string tables and picks one by an integer
// index. Three functions decode that index, each a six-arm switch on the same
// field:
//
//   FUN_1001b708  the file suffix, formatted into
//                 `z:\system\apps\6R51\StringTable.%s`
//   FUN_1001b680  the language's own name, as the language popup shows it
//   case 6 of the GameEngine dispatcher, `GetLanguageStr`: a per-language
//                 "Language: " prefix, then that name
//
// | n | suffix | name        | prefix      |
// |---|--------|-------------|-------------|
// | 0 | eng    | English     | Language:   |
// | 1 | spa    | Español     | Idioma:     |
// | 2 | ger    | Deutsch     | Sprache:    |
// | 3 | fre    | Français    | Langue:     |
// | 4 | ita    | Italiano    | Lingua:     |
// | 5 | euk    | UK English  | Language:   |
//
// Out of range, the suffix and name switches fall to their `default` (eng,
// English) and the prefix switch to its empty initial value. options.s's
// popup lists them in exactly this order, so `SetEnglish` is `SetLanguage(0)`
// through `SetEnglishUK`'s `SetLanguage(5)`.
//
// `stringtable.euk` is byte-identical to `stringtable.eng` in this build.
//
// Russian is **not** a seventh table: the shipped Russian build carries its
// text in the English stringtable slot, on top of a different set of files
// (`game-rus` -- MenuStack::UseLanguageTree). So index 6 exists for the two
// display functions only -- the suffix switch keeps falling through to
// "eng", and nothing ever calls SetLanguage(6). LanguageName(6) is
// "Russkiy" spelled out in U+0420..U+0439 codepoints, drawn with
// assets/cyrillic_bytes.h's free-byte encoding (this file stays ASCII --
// see language.cpp's kRussianName).

#include <string>

namespace sk_bindings {

constexpr int kLanguageCount = 6;

// FUN_1001b708. Out of range is "eng".
const char* LanguageFileSuffix(int language);

// FUN_1001b680, Latin-1 (the string table's own encoding, see string_table.h)
// for 0..5; Russian (6) is assets/cyrillic_bytes.h's free bytes instead.
std::string LanguageName(int language);

// GetLanguageStr: prefix + name, e.g. "Language: English". **Not "ENGLISH".**
// options.s compares the result against "ENGLISH" to decide whether to offer
// its God Mode row, so in the shipped game that row never appears -- the
// comparison is a leftover from a build whose string differed.
std::string LanguageDisplayString(int language);

// The two installed language trees -- `game` and `game-rus` under one data
// root (main.cpp's VitaScriptRoot) -- as seen from the tree this run booted
// from. Both paths are empty unless scriptRoot's own last component *is*
// one of those two names; the one for the booted tree is then filled in
// unconditionally (it is what is being read), and the sibling only when it
// is installed and holds a string table, i.e. only when a switch can
// actually happen. `usingRussian` says which of the two scriptRoot is.
struct LanguageTrees {
    std::string russian;
    std::string english;
    bool usingRussian = false;
};

LanguageTrees DetectLanguageTrees(const std::string& scriptRoot);

}  // namespace sk_bindings
