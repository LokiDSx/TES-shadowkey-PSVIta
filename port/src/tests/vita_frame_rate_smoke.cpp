#include "engine/pc_settings.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

bool CheckRate(const sk::PcSettingsStore& store) {
    if (store.settings().frameRate() == 25 && store.settings().originalFrameRate()) {
        return true;
    }
    std::fprintf(stderr, "Expected 25 FPS, got %d\n", store.settings().frameRate());
    return false;
}

}  // namespace

int main() {
    sk::PcSettingsStore store;
    if (!CheckRate(store)) return 1;
    const char* const rows[] = {"Resolution: ", "Aspect Ratio: ", "Minimap: ",
                                "Auto Center: ", "Look Speed: ", "God Mode: ",
                                "Invisibility: "};
    if (store.RowCount() != 7) return 1;
    for (int row = 0; row < store.RowCount(); ++row) {
        if (store.RowText(row, 0).find(rows[row]) != 0) {
            std::fprintf(stderr, "Unexpected Vita setting: %s\n", store.RowText(row, 0).c_str());
            return 1;
        }
    }

    const auto runId = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::temp_directory_path() /
                           ("vita_frame_rate_smoke_" + std::to_string(runId));
    if (!std::filesystem::create_directory(directory)) return 1;
    const auto path = directory / "settings.cfg";
    bool passed = true;
    for (int saved : {17, 20, 25, 22, -1, 0}) {
        {
            std::ofstream cfg(path);
            cfg << "framerate=" << saved << '\n';
        }
        sk::PcSettingsStore reader(path.string());
        if (!reader.Load() || !CheckRate(reader)) {
            passed = false;
        }
    }
    std::filesystem::remove(path);
    std::filesystem::remove(directory);
    return passed ? 0 : 1;
}
