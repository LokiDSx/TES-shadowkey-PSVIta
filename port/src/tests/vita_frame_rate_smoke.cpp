// The Vita's Frame Rate row: four rates (15/17/20/25), 25 by default, a
// stale cfg value falling back on 25, and the row sitting in the port's
// own page. Built with SK_VITA on the host, so this is the device's view.
#include "engine/pc_settings.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

bool CheckRate(const sk::PcSettingsStore& store, int expected) {
    if (store.settings().frameRate() == expected) return true;
    std::fprintf(stderr, "Expected %d FPS, got %d\n", expected,
                 store.settings().frameRate());
    return false;
}

}  // namespace

int main() {
    const auto runId = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vita_frame_rate_smoke_" + std::to_string(runId));
    if (!std::filesystem::create_directory(directory)) return 1;
    const auto path = directory / "settings.cfg";

    sk::PcSettingsStore store(path.string());
    if (!CheckRate(store, 25)) return 1;  // a clean install keeps the tick rate
    const char* const rows[] = {"Resolution: ", "Aspect Ratio: ", "Frame Rate: ",
                                "Minimap: ",     "Auto Center: ",  "Look Speed: ",
                                "God Mode: ",    "Invisibility: "};
    if (store.RowCount() != 8) return 1;
    for (int row = 0; row < store.RowCount(); ++row) {
        if (store.RowText(row, 0).find(rows[row]) != 0) {
            std::fprintf(stderr, "Unexpected Vita setting: %s\n", store.RowText(row, 0).c_str());
            std::filesystem::remove(directory);
            return 1;
        }
    }
    if (store.RowText(2, 0) != "Frame Rate: 25") {
        std::fprintf(stderr, "Frame Rate row reads: %s\n", store.RowText(2, 0).c_str());
        std::filesystem::remove(directory);
        return 1;
    }

    // The row steps through the four rates in order and wraps: 25 -> 15.
    for (int expected : {15, 17, 20, 25}) {
        store.Cycle(sk::PcSettingsStore::kRowFrameRate, +1);
        if (!CheckRate(store, expected)) {
            std::filesystem::remove(directory);
            return 1;
        }
    }
    store.Cycle(sk::PcSettingsStore::kRowFrameRate, -1);
    if (!CheckRate(store, 20)) {
        std::filesystem::remove(directory);
        return 1;
    }

    // Stored as the option's value: the rates load back, anything else
    // written by an older build lands on the default 25.
    bool passed = true;
    for (const auto& entry : {std::pair<int, int>{17, 17}, {20, 20}, {25, 25},
                              {22, 25}, {-1, 25}, {0, 25}}) {
        {
            std::ofstream cfg(path);
            cfg << "framerate=" << entry.first << '\n';
        }
        sk::PcSettingsStore reader(path.string());
        if (!reader.Load() || !CheckRate(reader, entry.second)) {
            passed = false;
        }
    }
    std::filesystem::remove(path);
    std::filesystem::remove(directory);
    return passed ? 0 : 1;
}
