#include "engine/pc_settings.h"

#include <cstdio>
#include <cstring>
#include <filesystem>

#include "graphics/backbuffer.h"

namespace sk {

namespace {

// Per-language labels, indexed like the engine's language (0 eng, 1 spa,
// 2 ger, 3 fre, 4 ita, 5 euk). The game's own string table has no text for
// settings it never had, so these are the port's -- written in Latin-1 so
// they draw in the same LatinBold12 face as every row around them.
struct Labels {
    const char* resolution;
    const char* frameRate;
    const char* original;
    const char* unlimited;
    const char* aspect;  // M120
    const char* off;     // M125
    const char* mouseLook;  // M125
    const char* minimap;    // the Vita's corner minimap switch
    const char* autoCenter; // the pitch return-to-level switch
    const char* renderer;   // M129
    const char* lookSpeed;  // the Vita's vertical look rate
    const char* page;       // M133: the Options row and the page title
    const char* godMode;    // the cheat rows
    const char* invisible;
    const char* on;
};
constexpr Labels kLabels[] = {
    {"Resolution", "Frame Rate", "Original", "Unlimited", "Aspect Ratio", "Off", "Mouse Look",
     "Minimap", "Auto Center", "Renderer", "Look Speed", "Port Settings", "God Mode",
     "Invisibility", "On"},
    {"Resoluci\xf3n", "Fotogramas", "Original", "Ilimitado", "Formato", "No", "Vista rat\xf3n",
     "Minimapa", "Centrado auto", "Render", "Velocidad vista", "Ajustes de PC", "God Mode",
     "Invisibilidad", "S\xED"},
    {"Aufl\xf6sung", "Bildrate", "Original", "Unbegrenzt", "Format", "Aus", "Mausblick",
     "Minikarte", "Autozentrierung", "Renderer", "Blickrate", "PC-Einstellungen", "God Mode",
     "Unsichtbarkeit", "Ein"},
    {"R\xe9solution", "Images/s", "Originale", "Illimit\xe9", "Format", "Non", "Vue souris",
     "Minicarte", "Recentrage auto", "Rendu", "Vitesse vue", "Options PC", "God Mode",
     "Invisibilit\xE9", "Oui"},
    {"Risoluzione", "Fotogrammi", "Originale", "Illimitati", "Formato", "No", "Visuale mouse",
     "Minimappa", "Recentraggio auto", "Rendering", "Velocit\xe0 visuale", "Opzioni PC",
     "God Mode", "Invisibilit\xE0", "S\xEC"},
    {"Resolution", "Frame Rate", "Original", "Unlimited", "Aspect Ratio", "Off", "Mouse Look",
     "Minimap", "Auto Center", "Renderer", "Look Speed", "Port Settings", "God Mode",
     "Invisibility", "On"},
};

const Labels& LabelsFor(int language) {
    const int n = static_cast<int>(sizeof(kLabels) / sizeof(kLabels[0]));
    return kLabels[(language >= 0 && language < n) ? language : 0];
}

int Wrap(int value, int count) { return ((value % count) + count) % count; }

}  // namespace

int RenderScaleFor(const PcSettings& settings, int viewHeight) {
    const int scale = settings.resolutionScale();
    if (scale != kResolutionAuto) return scale;
    if (viewHeight <= 0) return 1;
    const int fit = (viewHeight + Backbuffer::kHeight - 1) / Backbuffer::kHeight;
    return fit < 1 ? 1 : (fit > kMaxRenderScale ? kMaxRenderScale : fit);
}

void GpuSceneSizeFor(const PcSettings& settings, int viewWidth, int viewportWidth,
                     int viewportHeight, int* width, int* height) {
    const int scale = settings.resolutionScale();
    int w = viewWidth, h = Backbuffer::kHeight;
    if (scale == kResolutionAuto) {
        if (viewportWidth > 0 && viewportHeight > 0) {
            w = viewportWidth;
            h = viewportHeight;
        }
    } else {
        w = viewWidth * scale;
        h = Backbuffer::kHeight * scale;
    }
    if (width) *width = w;
    if (height) *height = h;
}

int ViewWidthFor(const PcSettings& settings, int clientWidth, int clientHeight) {
    const int aspect = settings.aspect();
    if (aspect == kAspectOriginal) return Backbuffer::kWidth;
    double ratio = 0.0;
    if (aspect == kAspectAuto) {
        if (clientWidth <= 0 || clientHeight <= 0) return Backbuffer::kWidth;
        ratio = static_cast<double>(clientWidth) / clientHeight;
    } else {
        ratio = static_cast<double>(aspect / 100) / (aspect % 100);
    }
    const double wanted = Backbuffer::kHeight * ratio;
    if (wanted <= Backbuffer::kWidth) return Backbuffer::kWidth;
    // The extra width, split evenly between the two sides.
    int side = static_cast<int>((wanted - Backbuffer::kWidth) / 2.0 + 0.5);
    const int maxSide = (kMaxViewWidth - Backbuffer::kWidth) / 2;
    if (side > maxSide) side = maxSide;
    return Backbuffer::kWidth + 2 * side;
}

std::string AspectValueText(int aspect, int language) {
    if (aspect == kAspectOriginal) return LabelsFor(language).original;
    if (aspect == kAspectAuto) return "Auto";
    return std::to_string(aspect / 100) + ":" + std::to_string(aspect % 100);
}

std::string ResolutionValueText(int scale, int language) {
    if (scale == 1) return LabelsFor(language).original;
    if (scale == kResolutionAuto) return "Auto";
    return std::to_string(Backbuffer::kWidth * scale) + "x" +
           std::to_string(Backbuffer::kHeight * scale);
}

std::string FrameRateValueText(int fps, int language) {
#ifdef SK_VITA
    // The device's four rates read as the number itself: the original 25
    // is one option among them, not the "Original" label's special case.
    (void)language;
    return std::to_string(fps);
#else
    if (fps == kFrameRateOriginal) return LabelsFor(language).original;
    if (fps == kFrameRateVSync) return "V-Sync";
    if (fps == kFrameRateUnlimited) return LabelsFor(language).unlimited;
    return std::to_string(fps);
#endif
}

std::string MouseLookValueText(int percent, int language) {
    if (percent == kMouseLookOff) return LabelsFor(language).off;
    return std::to_string(percent) + "%";
}

std::string RendererValueText(int renderer, int language) {
    if (renderer == kRendererGpu) return "Direct3D";
    if (renderer == kRendererGpuSmooth) return "D3D Smooth";
    return LabelsFor(language).original;
}

std::string PcSettingsStore::PageTitle(int language) const { return LabelsFor(language).page; }

PcSettingsStore::PcSettingsStore(std::string path) : path_(std::move(path)) {}

void PcSettingsStore::Set(const PcSettings& settings) {
    settings_ = settings;
    settings_.resolutionIndex = Wrap(settings_.resolutionIndex, kResolutionOptionCount);
    settings_.frameRateIndex = Wrap(settings_.frameRateIndex, kFrameRateOptionCount);
    settings_.aspectIndex = Wrap(settings_.aspectIndex, kAspectOptionCount);
    settings_.fogIndex = Wrap(settings_.fogIndex, kFogOptionCount);
    settings_.mouseLookIndex = Wrap(settings_.mouseLookIndex, kMouseLookOptionCount);
    settings_.rendererIndex = Wrap(settings_.rendererIndex, kRendererOptionCount);
    settings_.lookSpeedIndex = Wrap(settings_.lookSpeedIndex, kLookSpeedOptionCount);
}

bool PcSettingsStore::Load() {
    if (path_.empty()) return false;
    FILE* f = nullptr;
#ifdef _WIN32
    if (fopen_s(&f, path_.c_str(), "r") != 0 || !f) return false;
#else
    f = std::fopen(path_.c_str(), "r");
    if (!f) return false;
#endif
    char line[128];
#ifdef SK_VITA
    // The Aspect Ratio lift's marker (see the end of Load): a file written
    // before the row defaulted to Auto has no such line in it.
    bool aspectDefaultSeen = false;
#endif
    while (std::fgets(line, sizeof(line), f)) {
        char key[64] = {};
        int value = 0;
        // MSVC's sscanf_s wants the string buffer's size after each %s-like
        // conversion; plain sscanf on POSIX does not take it.
#ifdef _WIN32
        const int scanned =
            sscanf_s(line, " %63[^= ] = %d", key, static_cast<unsigned>(sizeof(key)), &value);
#else
        const int scanned = std::sscanf(line, " %63[^= ] = %d", key, &value);
#endif
        if (scanned != 2) {
            continue;
        }
        // Stored as the option's *value* (a scale, a rate), not its index,
        // so reordering or extending the option lists never reinterprets an
        // existing file.
        if (std::strcmp(key, "resolution") == 0) {
            for (int i = 0; i < kResolutionOptionCount; ++i) {
                if (kResolutionScales[i] == value) settings_.resolutionIndex = i;
            }
        } else if (std::strcmp(key, "framerate") == 0) {
            for (int i = 0; i < kFrameRateOptionCount; ++i) {
                if (kFrameRates[i] == value) settings_.frameRateIndex = i;
            }
        } else if (std::strcmp(key, "aspect") == 0) {  // M120
            for (int i = 0; i < kAspectOptionCount; ++i) {
                if (kAspectRatios[i] == value) settings_.aspectIndex = i;
            }
        } else if (std::strcmp(key, "fog") == 0) {  // M123
            for (int i = 0; i < kFogOptionCount; ++i) {
                if (kFogDensities[i] == value) settings_.fogIndex = i;
            }
        } else if (std::strcmp(key, "mouselook") == 0) {  // M125
            for (int i = 0; i < kMouseLookOptionCount; ++i) {
                if (kMouseLookSensitivities[i] == value) settings_.mouseLookIndex = i;
            }
        } else if (std::strcmp(key, "renderer") == 0) {  // M129
            for (int i = 0; i < kRendererOptionCount; ++i) {
                if (kRenderers[i] == value) settings_.rendererIndex = i;
            }
        } else if (std::strcmp(key, "lookspeed") == 0) {
            for (int i = 0; i < kLookSpeedOptionCount; ++i) {
                if (kLookSpeeds[i] == value) settings_.lookSpeedIndex = i;
            }
        } else if (std::strcmp(key, "god") == 0) {
            settings_.godMode = value != 0;
        } else if (std::strcmp(key, "invisible") == 0) {
            settings_.invisible = value != 0;
        } else if (std::strcmp(key, "autocenter") == 0) {
            settings_.autoCenter = value != 0;
        } else if (std::strcmp(key, "minimap") == 0) {
            settings_.minimap = value != 0;
#ifdef SK_VITA
        } else if (std::strcmp(key, "aspectdefault") == 0) {
            aspectDefaultSeen = true;
#endif
        }
    }
    std::fclose(f);
#ifdef SK_VITA
    // A file from before the Aspect Ratio row defaulted to Auto (V1.3)
    // still holds the old default, 0 = Original, and it would read as a
    // choice the player never made. Lift it to Auto once; Save() writes
    // the marker from then on, so a value picked in the row afterwards is
    // left alone.
    if (!aspectDefaultSeen && settings_.aspectIndex == 0) settings_.aspectIndex = 1;
#endif
    return true;
}

bool PcSettingsStore::Save() const {
    if (path_.empty()) return false;
    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::path(path_).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    FILE* f = nullptr;
#ifdef _WIN32
    if (fopen_s(&f, path_.c_str(), "w") != 0 || !f) return false;
#else
    f = std::fopen(path_.c_str(), "w");
    if (!f) return false;
#endif
    std::fprintf(f,
                 "# Shadowkey PC port display settings (the Options screen's PC rows).\n"
                 "# resolution: 1 = original 176x208, 0 = auto (follow the window), 2..6 = "
                 "that multiple\n"
                 "# framerate: 25 = original, -1 = v-sync, 0 = unlimited, else frames a second\n"
                 "#      (the Vita build offers 15/17/20/25, 25 by default)\n"
                 "# aspect: 0 = original, -1 = auto (fill the window), else w*100+h "
                 "(1609 = 16:9)\n"
                 "# fog: density in percent of the original, 100 = original, 0 = off -- kept\n"
                 "#      as the player's own floor; no menu row edits it, the port's\n"
                 "#      adaptive fog steps it from here\n"
                 "# mouselook: mouse sensitivity in percent, 0 = off (the mouse only attacks)\n"
                 "# renderer: 0 = original (software), 1 = Direct3D 11, 2 = Direct3D 11 with "
                 "smooth textures\n"
                 "# lookspeed: percent of the engine's own up/down look rate (the Vita row "
                 "uses this)\n"
                 "# god / invisible: the port's cheat switches, 1 = on\n"
                 "# autocenter: 1 = the camera's pitch eases back to level on its own, 0 = it "
                 "holds\n"
                 "# minimap: 1 = the port's corner minimap shows, 0 = off (the Vita's row 4)\n"
                 "resolution=%d\nframerate=%d\naspect=%d\nfog=%d\nmouselook=%d\nrenderer=%d\n"
                 "lookspeed=%d\ngod=%d\ninvisible=%d\nautocenter=%d\nminimap=%d\n",
                 settings_.resolutionScale(), settings_.frameRate(), settings_.aspect(),
                 settings_.fogPercent(), settings_.mouseLookPercent(), settings_.renderer(),
                 settings_.lookSpeedPercent(), settings_.godMode ? 1 : 0,
                 settings_.invisible ? 1 : 0, settings_.autoCenter ? 1 : 0,
                 settings_.minimap ? 1 : 0);
#ifdef SK_VITA
    // Load's marker for the Aspect Ratio lift: from the first save on, the
    // file's aspect value is the player's own pick, never the old default.
    std::fprintf(f, "aspectdefault=1\n");
#endif
    std::fclose(f);
    return true;
}

std::string PcSettingsStore::RowText(int row, int language) const {
    const Labels& labels = LabelsFor(language);
    if (row == kRowResolution) {
        return std::string(labels.resolution) + ": " +
               ResolutionValueText(settings_.resolutionScale(), language);
    }
    if (row == kRowFrameRate) {
        return std::string(labels.frameRate) + ": " +
               FrameRateValueText(settings_.frameRate(), language);
    }
    if (row == kRowAspect) {
        return std::string(labels.aspect) + ": " + AspectValueText(settings_.aspect(), language);
    }
    if (row == kRowMouseLook) {
#ifdef SK_VITA
        // The device has no mouse: the slot carries the minimap switch.
        return std::string(labels.minimap) + ": " +
               (settings_.minimap ? labels.on : labels.off);
#else
        return std::string(labels.mouseLook) + ": " +
               MouseLookValueText(settings_.mouseLookPercent(), language);
#endif
    }
    if (row == kRowRenderer) {
#ifdef SK_VITA
        // No Direct3D to pick on the device: the slot carries the
        // vertical look's speed instead.
        return std::string(labels.lookSpeed) + ": " +
               std::to_string(settings_.lookSpeedPercent()) + "%";
#else
        // What is drawing, not only what was asked for: without Direct3D 11
        // the choice is kept in the file and the row says Original.
        const int shown = gpuUnavailable_ ? kRendererSoftware : settings_.renderer();
        return std::string(labels.renderer) + ": " + RendererValueText(shown, language);
#endif
    }
    if (row == kRowAutoCenter) {
        return std::string(labels.autoCenter) + ": " +
               (settings_.autoCenter ? labels.on : labels.off);
    }
    if (row == kRowGodMode || row == kRowInvisible) {
        const bool on = row == kRowGodMode ? settings_.godMode : settings_.invisible;
        const char* name = row == kRowGodMode ? labels.godMode : labels.invisible;
        return std::string(name) + ": " + (on ? labels.on : labels.off);
    }
    return std::string();
}

void PcSettingsStore::Cycle(int row, int delta) {
    if (row == kRowResolution) {
        settings_.resolutionIndex = Wrap(settings_.resolutionIndex + delta, kResolutionOptionCount);
    } else if (row == kRowFrameRate) {
        settings_.frameRateIndex = Wrap(settings_.frameRateIndex + delta, kFrameRateOptionCount);
    } else if (row == kRowAspect) {
        settings_.aspectIndex = Wrap(settings_.aspectIndex + delta, kAspectOptionCount);
    } else if (row == kRowMouseLook) {
#ifdef SK_VITA
        settings_.minimap = !settings_.minimap;
#else
        settings_.mouseLookIndex = Wrap(settings_.mouseLookIndex + delta, kMouseLookOptionCount);
#endif
    } else if (row == kRowRenderer) {
#ifdef SK_VITA
        settings_.lookSpeedIndex = Wrap(settings_.lookSpeedIndex + delta, kLookSpeedOptionCount);
#else
        settings_.rendererIndex = Wrap(settings_.rendererIndex + delta, kRendererOptionCount);
        gpuUnavailable_ = false;  // asked again: let the game try again
#endif
    } else if (row == kRowAutoCenter) {
        settings_.autoCenter = !settings_.autoCenter;
    } else if (row == kRowGodMode) {
        settings_.godMode = !settings_.godMode;
    } else if (row == kRowInvisible) {
        settings_.invisible = !settings_.invisible;
    } else {
        return;
    }
    Save();
}

}  // namespace sk
