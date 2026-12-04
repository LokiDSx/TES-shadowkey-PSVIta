#include "simkin_bindings/language.h"

#include <cctype>
#include <filesystem>
#include <string>
#include <system_error>

#include "assets/cyrillic_bytes.h"

namespace sk_bindings {

namespace {

// "Russkiy" (U+0420 U+0443 U+0441 U+0441 U+043A U+0438 U+0439) as
// codepoints, so this file stays ASCII: the build reads source in the
// system codepage, and a Cyrillic literal would come out as something
// else entirely. The bytes the menu draws it with are
// assets/cyrillic_bytes.h's free-byte map.
constexpr char16_t kRussianName[] = {0x0420, 0x0443, 0x0441, 0x0441, 0x043A,
                                     0x0438, 0x0439, 0};

std::string CyrillicLiteral(const char16_t* utf16) {
    std::string out;
    for (const char16_t* p = utf16; *p != 0; ++p) {
        if (*p < 0x80) {
            out.push_back(static_cast<char>(*p));
        } else if (const unsigned char byte = sk::CyrillicByteFor(*p)) {
            out.push_back(static_cast<char>(byte));
        }
    }
    return out;
}

std::string LowerBaseName(const std::string& path) {
    const size_t cut = path.find_last_of("/\\");
    std::string base = cut == std::string::npos ? path : path.substr(cut + 1);
    for (char& c : base) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return base;
}

// Whether `dir` holds the English string table. The file on disk is
// "StringTable.eng" and the loader asks for the lowercase spelling, so
// this lists the directory rather than stat-ing one name -- the reason
// main.cpp's VitaScriptRoot checks presence the same way.
bool HasEnglishStringTable(const std::string& dir) {
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(dir, error)) {
        if (error) break;
        if (!entry.is_regular_file()) continue;
        std::string name = entry.path().filename().string();
        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (name == "stringtable.eng") return true;
    }
    return false;
}

}  // namespace

const char* LanguageFileSuffix(int language) {
    switch (language) {
        case 1: return "spa";
        case 2: return "ger";
        case 3: return "fre";
        case 4: return "ita";
        case 5: return "euk";
        default: return "eng";
    }
}

std::string LanguageName(int language) {
    switch (language) {
        case 1: return "Espa\xF1ol";
        case 2: return "Deutsch";
        case 3: return "Fran\xE7" "ais";
        case 4: return "Italiano";
        case 5: return "UK English";
        case 6: return CyrillicLiteral(kRussianName);
        default: return "English";
    }
}

std::string LanguageDisplayString(int language) {
    const char* prefix = "";
    switch (language) {
        case 0:
        case 5:
        case 6: prefix = "Language: "; break;
        case 1: prefix = "Idioma: "; break;
        case 2: prefix = "Sprache: "; break;
        case 3: prefix = "Langue: "; break;
        case 4: prefix = "Lingua: "; break;
        default: break;
    }
    return std::string(prefix) + LanguageName(language);
}

LanguageTrees DetectLanguageTrees(const std::string& scriptRoot) {
    LanguageTrees trees;
    const size_t cut = scriptRoot.find_last_of("/\\");
    if (cut == std::string::npos) return trees;
    const std::string base = LowerBaseName(scriptRoot);
    // Anything else (a dev tree named after the ROM, argv[1] pointing at
    // one directory of files) has no sibling to switch to, so there is
    // nothing here to detect and no language row to offer.
    if (base != "game" && base != "game-rus") return trees;
    const std::string parent = scriptRoot.substr(0, cut);
    trees.usingRussian = base == "game-rus";
    // The booted tree is what this run reads, so it is taken on trust;
    // only the sibling has to be proved installed before a switch to it
    // can be offered.
    if (trees.usingRussian) {
        trees.russian = scriptRoot;
        trees.english = parent + "/game";
        if (!HasEnglishStringTable(trees.english)) trees.english.clear();
    } else {
        trees.english = scriptRoot;
        trees.russian = parent + "/game-rus";
        if (!HasEnglishStringTable(trees.russian)) trees.russian.clear();
    }
    return trees;
}

}  // namespace sk_bindings
