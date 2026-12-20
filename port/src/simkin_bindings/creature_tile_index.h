#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace sk_bindings {

// Index entity centres by tile. Keep vector order inside each tile because
// PushOut can change the motion before it encounters the next box.
class CreatureTileIndex {
public:
    void Add(std::size_t id, int x, int y) {
        auto& ids = m_Tiles[Key(x >> 8, y >> 8)];
        ids.insert(std::lower_bound(ids.begin(), ids.end(), id), id);
    }

    void Move(std::size_t id, int oldX, int oldY, int x, int y) {
        const auto oldKey = Key(oldX >> 8, oldY >> 8);
        if (oldKey == Key(x >> 8, y >> 8)) return;
        auto tile = m_Tiles.find(oldKey);
        if (tile != m_Tiles.end()) {
            auto& ids = tile->second;
            auto at = std::lower_bound(ids.begin(), ids.end(), id);
            if (at != ids.end() && *at == id) ids.erase(at);
            if (ids.empty()) m_Tiles.erase(tile);
        }
        Add(id, x, y);
    }

    const std::vector<std::size_t>& Find(int tileX, int tileY) const {
        auto tile = m_Tiles.find(Key(tileX, tileY));
        static const std::vector<std::size_t> empty;
        return tile == m_Tiles.end() ? empty : tile->second;
    }

private:
    static std::uint64_t Key(int tileX, int tileY) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(tileX)) << 32) |
               static_cast<std::uint32_t>(tileY);
    }

    std::unordered_map<std::uint64_t, std::vector<std::size_t>> m_Tiles;
};

}  // namespace sk_bindings
