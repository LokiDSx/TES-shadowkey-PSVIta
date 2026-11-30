#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>

namespace sk {

// Zone-local snapshots of the immediate directories used by placement scripts.
class PlacementScriptIndex {
public:
    template<class Measure>
    std::optional<bool> probe(const std::string& root, const std::string& relative,
                              Measure measure) {
        if (!simpleRelativePath(relative)) return std::nullopt;
        const auto slash = relative.rfind('/');
        const auto name = slash == std::string::npos ? relative : relative.substr(slash + 1);
        auto directory = slash == std::string::npos ? root : root + "/" + relative.substr(0, slash);
        auto [it, inserted] = directories_.try_emplace(std::move(directory));
        if (inserted) measure([&] { scan(it->first, it->second); });
        const auto& listing = it->second;
        if (!listing.complete) return std::nullopt;
        const auto entry = listing.names.find(foldAscii(name));
        if (entry != listing.names.end()) {
            if (entry->second.readable && entry->second.name == name) return true;
            // The legacy file open resolves case aliases and unusual entry types.
            return std::nullopt;
        }
        if (listing.ascii) return false;
        return std::nullopt;
    }

private:
    struct Entry {
        std::string name;
        bool readable;
    };
    struct Listing {
        std::unordered_map<std::string, Entry> names;
        bool complete = false;
        bool ascii = true;
    };

    static bool simpleRelativePath(const std::string& path) {
        std::size_t start = 0;
        for (std::size_t i = 0; i <= path.size(); ++i) {
            if (i == path.size() || path[i] == '/') {
                if (i == start || path[start] == '.' || path[i - 1] == '.') return false;
                start = i + 1;
            } else {
                const unsigned char c = path[i];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
                    return false;
                }
            }
        }
        return true;
    }

    static std::string foldAscii(std::string name) {
        for (char& c : name) {
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
        return name;
    }

    void scan(const std::string& path, Listing& listing) {
        constexpr unsigned maxDirectoryEntries = 1024;
        if (directories_.size() > 16 || remainingEntries_ == 0) return;
        const auto fd = sceIoDopen(path.c_str());
        if (fd < 0) return;
        for (unsigned i = 0; i < maxDirectoryEntries && remainingEntries_ > 0; ++i) {
            SceIoDirent entry{};
            const int result = sceIoDread(fd, &entry);
            if (result <= 0) {
                listing.complete = result == 0;
                break;
            }
            --remainingEntries_;
            const std::string name(entry.d_name);
            for (const unsigned char c : name) {
                if (c >= 128) listing.ascii = false;
            }
            const auto mode = entry.d_stat.st_mode;
            const bool readable = SCE_S_ISREG(mode) && (mode & SCE_S_IRUSR);
            auto [it, inserted] = listing.names.try_emplace(foldAscii(name), Entry{name, readable});
            if (!inserted) it->second.readable = false;
        }
        if (sceIoDclose(fd) < 0) listing.complete = false;
    }

    std::unordered_map<std::string, Listing> directories_;
    unsigned remainingEntries_ = 2048;
};

} // namespace sk
