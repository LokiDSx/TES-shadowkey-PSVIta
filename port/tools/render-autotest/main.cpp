#include "render3d/gpu_frame.h"
#include "render3d/zone_renderer.h"
#include "world/entity_types.h"
#include "world/model_archive.h"
#include "world/zone.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <set>
#include <tuple>
#include <thread>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr float kTurn = 6.28318530718f;
constexpr int kWidth = 460, kHeight = 544, kGridStep = 16, kHeadings = 8;

float Radians(uint16_t angle) { return angle * (kTurn / 65536.0f); }
float Yaw(uint16_t angle) { return kTurn * .25f - Radians(angle); }

struct Anchor {
    sk::Camera camera;
    std::string label;
};

using Tile = std::pair<int, int>;

bool Open(const sk::Zone& zone, Tile tile) {
    return zone.InBounds(tile.first, tile.second) &&
           !zone.CellAt(tile.first, tile.second).IsWall() &&
           !zone.CellAt(tile.first, tile.second).IsBlocked();
}

Tile FindTile(const sk::Zone& zone, int x0, int y0, int x1, int y1) {
    Tile best{-1, -1};
    int bestDistance = 0;
    for (int y = std::max(0, y0); y < std::min(y1, zone.height()); ++y) {
        for (int x = std::max(0, x0); x < std::min(x1, zone.width()); ++x) {
            if (!Open(zone, {x, y})) continue;
            const int dx = 2 * x + 1 - x0 - x1;
            const int dy = 2 * y + 1 - y0 - y1;
            const int distance = dx * dx + dy * dy;
            if (best.first < 0 || distance < bestDistance) {
                best = {x, y};
                bestDistance = distance;
            }
        }
    }
    return best;
}

float Eye(const sk::Zone& zone, float x, float y, float feet) {
    return std::min(feet + sk::kEyeHeightOffset,
                    std::max(feet + 1.0f, zone.CeilingHeightAt(x, y) - 32.0f));
}

std::string Clean(std::string value) {
    for (char& c : value)
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    return value;
}

std::vector<Anchor> Route(const sk::Zone& zone, std::ostream& out) {
    std::vector<Anchor> anchors;
    std::set<Tile> visited;
    auto append = [&](Tile tile, const std::string& label) {
        if (tile.first < 0) {
            out << "SKIP_ANCHOR\t" << zone.name() << '\t' << Clean(label) << "\tno_open_tile\n";
            return;
        }
        if (!visited.insert(tile).second) return;
        sk::Camera camera;
        camera.x = (tile.first + .5f) * sk::kTileScale;
        camera.y = (tile.second + .5f) * sk::kTileScale;
        camera.z = Eye(zone, camera.x, camera.y, zone.FloorHeightAt(camera.x, camera.y));
        anchors.push_back({camera, label});
    };

    sk::Camera start;
    start.x = static_cast<float>(zone.playerStartX);
    start.y = static_cast<float>(zone.playerStartY);
    const Tile tile{static_cast<int>(std::floor(start.x / sk::kTileScale)),
                    static_cast<int>(std::floor(start.y / sk::kTileScale))};
    if (zone.InBounds(tile.first, tile.second) && !zone.CellAt(tile.first, tile.second).IsWall()) {
        start.z = Eye(zone, start.x, start.y, static_cast<float>(zone.playerStartZ));
        start.yaw = Yaw(zone.playerStartYawRaw);
        start.pitch = Radians(zone.playerStartPitchRaw);
        anchors.push_back({start, "spawn"});
        visited.insert(tile);
    } else {
        out << "SKIP_ANCHOR\t" << zone.name() << "\tspawn\tinvalid_tile\n";
    }
    for (const auto& region : zone.regions()) {
        append(FindTile(zone, region.x0, region.y0, region.x1, region.y1),
               "region:" + region.name);
    }
    for (int y = 0; y < zone.height(); y += kGridStep) {
        for (int x = 0; x < zone.width(); x += kGridStep) {
            const Tile grid = FindTile(zone, x, y, x + kGridStep, y + kGridStep);
            if (grid.first >= 0) append(grid, "grid");
        }
    }
    return anchors;
}

enum class RouteMode { Standard, Game01, Sweep, DoorClosed, DoorOpen };

std::vector<Anchor> TwiliteRoute(const sk::Zone& zone, RouteMode mode) {
    std::vector<Anchor> anchors;
    auto append = [&](float x, const char* label, float y = 15940.0f) {
        sk::Camera camera{};
        camera.x = x;
        camera.y = y;
        camera.z = zone.FloorHeightAt(camera.x, camera.y) + sk::kEyeHeightOffset;
        anchors.push_back({camera, label});
    };
    if (mode == RouteMode::DoorClosed || mode == RouteMode::DoorOpen) {
        const char* label = mode == RouteMode::DoorClosed ? "closed" : "open";
        append(38.0f * sk::kTileScale, label, 62.27f * sk::kTileScale);
        append(38.0f * sk::kTileScale, label, 63.98f * sk::kTileScale);
        append(34.0f * sk::kTileScale, label, 61.2f * sk::kTileScale);
        append(40.0f * sk::kTileScale, label, 62.27f * sk::kTileScale);
        append(41.0f * sk::kTileScale, label, 62.27f * sk::kTileScale);
        append(44.5f * sk::kTileScale, label, 62.27f * sk::kTileScale);
        anchors.back().camera.yaw = kTurn * 0.5f;
        return anchors;
    }
    append(810.0f, "game01");
    if (mode == RouteMode::Sweep) {
        for (float x = 810.0f + sk::kTileScale; x < 44 * sk::kTileScale; x += sk::kTileScale)
            append(x, "sweep");
        append(44 * sk::kTileScale, "sweep");
    }
    return anchors;
}

template <class Vertex>
auto Visibility(const Vertex& v, int) -> decltype(v.visibility) { return v.visibility; }

template <class Vertex>
float Visibility(const Vertex&, long) { return -1.0f; }

template <class Entity>
auto MarkDoor(Entity& entity, bool door, int) -> decltype(entity.isDoor = door, void()) {
    entity.isDoor = door;
}

template <class Entity>
void MarkDoor(Entity&, bool, long) {}

template <class Entity>
auto SetDoorClosed(Entity& entity, bool closed, int) -> decltype(entity.doorClosed = closed, void()) {
    entity.doorClosed = closed;
}

template <class Entity>
void SetDoorClosed(Entity&, bool, long) {}

struct Point { double x, y; };

double ProjectedArea(const sk::GpuVertex* vertices) {
    std::array<Point, 8> polygon{};
    for (int i = 0; i < 3; ++i) polygon[i] = {vertices[i].x, vertices[i].y};
    int count = 3;
    // Clip each projected triangle to the viewport before summing its area.
    for (int edge = 0; edge < 4 && count; ++edge) {
        const auto distance = [edge](Point p) {
            switch (edge) {
                case 0: return p.x;
                case 1: return kWidth - p.x;
                case 2: return p.y;
                default: return kHeight - p.y;
            }
        };
        std::array<Point, 8> clipped{};
        int next = 0;
        Point a = polygon[count - 1];
        double da = distance(a);
        for (int i = 0; i < count; ++i) {
            const Point b = polygon[i];
            const double db = distance(b);
            if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
                const double t = da / (da - db);
                clipped[next++] = {a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)};
            }
            if (db >= 0) clipped[next++] = b;
            a = b;
            da = db;
        }
        polygon = clipped;
        count = next;
    }
    double area = 0;
    for (int i = 0; i < count; ++i) {
        const Point a = polygon[i], b = polygon[(i + 1) % count];
        area += a.x * b.y - a.y * b.x;
    }
    return std::abs(area) * .5;
}

struct Stats {
    uint64_t triangles = 0;
    size_t frames = 0, peak = 0, peakPose = 0, peakAreaPose = 0;
    double area = 0, peakArea = 0, submitMs = 0;

    void Add(size_t pose, size_t count, double pixels, double ms) {
        triangles += count;
        area += pixels;
        submitMs += ms;
        if (count) ++frames;
        if (count > peak) {
            peak = count;
            peakPose = pose;
        }
        if (pixels > peakArea) {
            peakArea = pixels;
            peakAreaPose = pose;
        }
    }
};

struct Object {
    size_t placement;
    int type;
    std::string name;
    Stats stats;
};

struct Aggregate {
    std::set<std::string> names;
    size_t instances = 0, emittingInstances = 0, faces = 0;
    Stats stats;
};

void WriteStats(std::ostream& out, const Stats& stats) {
    out << '\t' << stats.frames << '\t' << stats.triangles << '\t' << stats.peak
        << '\t' << stats.peakPose << '\t' << stats.area << '\t' << stats.peakArea
        << '\t' << stats.peakAreaPose << '\t' << stats.submitMs;
}

bool Profile(const std::string& root, const std::string& name, sk::ModelArchive& models,
             const sk::EntityTypeTable& types, std::ostream& out, RouteMode mode) {
    sk::Zone zone;
    if (!zone.Load(root, name)) {
        out << "LEVEL\t" << name << "\terror\tzone_load\n";
        return false;
    }
    const bool diagnostic = mode != RouteMode::Standard;
    const auto anchors = diagnostic ? TwiliteRoute(zone, mode) : Route(zone, out);
    if (anchors.empty()) {
        out << "LEVEL\t" << name << "\terror\tno_camera_anchors\n";
        return false;
    }

    std::vector<sk::PlacedEntity> entities;
    std::vector<Object> objects;
    std::map<int, Aggregate> aggregate;
    size_t unresolved = 0;
    for (size_t i = 0; i < zone.entities().size(); ++i) {
        const auto& e = zone.entities()[i];
        const auto* type = types.Lookup(e.typeId);
        const auto* model = type ? models.GetModel(type->modelArchiveIndex) : nullptr;
        if (!model || model->faces.empty()) {
            ++unresolved;
            continue;
        }
        auto& entry = aggregate[type->modelArchiveIndex];
        ++entry.instances;
        entry.names.insert(Clean(type->name));
        entry.faces = model->faces.size();
        sk::PlacedEntity placed{static_cast<float>(e.x), static_cast<float>(e.y),
                                static_cast<float>(e.z), type->modelArchiveIndex};
        placed.yaw = Yaw(e.yawRaw);
        placed.rotA = Radians(e.rotARaw);
        placed.rotB = Radians(e.rotBRaw);
        placed.scale = e.scaleRaw ? e.scaleRaw / 256.0f : 1.0f;
        if (type->category == 11) {
            MarkDoor(placed, true, 0);
            const bool opened = mode == RouteMode::DoorOpen && e.name == "4a_left";
            SetDoorClosed(placed, !opened, 0);
            if (opened) placed.yaw = Yaw(static_cast<uint16_t>(e.yawRaw - 16384));
        }
        entities.push_back(placed);
        objects.push_back({i, e.typeId, Clean(type->name), {}});
    }

    sk::ZoneRenderer renderer;
    sk::GpuFrame frame;
    std::vector<sk::GpuModelSpan> spans;
    frame.modelSpans = &spans;
    struct Target {
        const char* label;
        float x, y;
        size_t index = 0;
        float error = 0.125f;
    };
    std::array<Target, 6> targets{{
        {"torch_south", 30.5f, 60.03f}, {"torch_north", 30.5f, 64.97f},
        {"torch_behind", 58.5f, 17656.0f / sk::kTileScale},
        {"torch_front_north", 10424.0f / sk::kTileScale, 16632.0f / sk::kTileScale},
        {"torch_front_south", 10554.0f / sk::kTileScale, 15368.0f / sk::kTileScale},
        {"4a_left", 0.0f, 0.0f},
    }};
    for (auto& target : targets) target.index = entities.size();
    if (diagnostic) {
        for (size_t i = 0; i < entities.size(); ++i) {
            const auto& placed = entities[i];
            const auto& source = zone.entities()[objects[i].placement];
            if (source.name == "4a_left") targets.back().index = i;
            for (size_t torch = 0; torch + 1 < targets.size(); ++torch) {
                auto& target = targets[torch];
                const float error = std::hypot(placed.x / sk::kTileScale - target.x,
                                               placed.y / sk::kTileScale - target.y);
                if (error < target.error) {
                    target.index = i;
                    target.error = error;
                }
            }
        }
        for (const auto& target : targets) {
            if (target.index == entities.size()) {
                out << "LEVEL\t" << name << "\terror\tmissing_target\t" << target.label << '\n';
                return false;
            }
        }
    }
#ifdef SK_VITA_GXM_OPAQUE_MODELS
    bool doorChecksPassed = true;
#endif
    size_t pose = 0;
    for (const auto& anchor : anchors) {
        for (int heading = 0; heading < (diagnostic ? 1 : kHeadings); ++heading) {
            auto camera = anchor.camera;
            camera.yaw += kTurn * heading / kHeadings;
            if (diagnostic) {
                for (int warmup = 0; warmup < 7; ++warmup) {
                    renderer.RenderGpu(frame, kWidth, kHeight, zone, camera, entities, &models);
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
            const auto start = Clock::now();
            renderer.RenderGpu(frame, kWidth, kHeight, zone, camera, entities, &models);
            const double frameMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            if (spans.size() != entities.size()) {
                out << "LEVEL\t" << name << "\terror\tmissing_model_spans\t" << pose << '\n';
                return false;
            }
            std::map<int, std::tuple<size_t, double, double>> perModel;
            size_t spanVertices = 0, modelVertices = 0, modelBatches = 0;
            for (const auto& batch : frame.batches) {
                if (batch.kind == sk::GpuBatch::Kind::Model) {
                    modelVertices += batch.vertexCount;
                    ++modelBatches;
                }
            }
            for (size_t i = 0; i < spans.size(); ++i) {
                const auto& span = spans[i];
                const size_t finish = size_t(span.firstVertex) + span.vertexCount;
                if (span.vertexCount % 3 || finish > frame.vertices.size()) {
                    out << "LEVEL\t" << name << "\terror\tbad_model_span\n";
                    return false;
                }
                spanVertices += span.vertexCount;
                const size_t count = span.vertexCount / 3;
                double area = 0;
                for (size_t v = span.firstVertex; v < finish; v += 3)
                    area += ProjectedArea(&frame.vertices[v]);
                objects[i].stats.Add(pose, count, area, span.hostSubmitModelMs);
                auto& [triangles, pixels, ms] = perModel[entities[i].modelArchiveIndex];
                triangles += count;
                pixels += area;
                ms += span.hostSubmitModelMs;
            }
            if (spanVertices != modelVertices || !frame.triangleCount()) {
                out << "LEVEL\t" << name << "\terror\tinvalid_frame\t" << pose << '\n';
                return false;
            }
            for (const auto& [id, totals] : perModel) {
                const auto& [triangles, pixels, ms] = totals;
                aggregate.at(id).stats.Add(pose, triangles, pixels, ms);
            }
            out << "POSE\t" << name << '\t' << pose << '\t' << Clean(anchor.label)
                << '\t' << camera.x << '\t' << camera.y << '\t' << camera.z
                << '\t' << camera.yaw << '\t' << camera.pitch << '\t' << frame.triangleCount()
                << '\t' << frame.batches.size() << '\t' << modelVertices / 3 << '\t' << modelBatches
                << '\t' << frameMs << '\n';
            if (diagnostic) {
                for (const auto& target : targets) {
                    const auto& entity = entities[target.index];
                    const auto& span = spans[target.index];
                    const float distance = std::hypot(entity.x - camera.x, entity.y - camera.y)
                                           / sk::kTileScale;
                    out << "TARGET\t" << name << '\t' << pose << '\t' << target.label
                        << '\t' << entity.modelArchiveIndex << '\t' << distance << '\t'
                        << span.vertexCount;
                    if (span.vertexCount && Visibility(frame.vertices[span.firstVertex], 0) >= 0.0f) {
                        float minVisibility = 1.0f, maxVisibility = 0.0f;
                        for (size_t i = span.firstVertex; i < size_t(span.firstVertex) + span.vertexCount; ++i) {
                            const float visibility = Visibility(frame.vertices[i], 0);
                            minVisibility = std::min(minVisibility, visibility);
                            maxVisibility = std::max(maxVisibility, visibility);
                        }
                        out << '\t' << minVisibility << '\t' << maxVisibility;
                    } else {
                        out << "\t-\t-";
                    }
                    out << '\n';
#ifdef SK_VITA_GXM_OPAQUE_MODELS
                    if (mode == RouteMode::DoorClosed || mode == RouteMode::DoorOpen) {
                        const std::string_view label = target.label;
                        const bool behind = (label == "torch_behind" &&
                                             (pose == 0 || pose == 3 || pose == 4)) ||
                                            (pose == 5 && (label == "torch_south" ||
                                                           label == "torch_north"));
                        const bool control = pose == 0 && (label == "torch_front_south" ||
                                                           label == "torch_front_north" ||
                                                           label == "4a_left");
                        if (behind || control) {
                            const bool expectHidden = behind && mode == RouteMode::DoorClosed;
                            double coverage = 0.0;
                            const size_t end = size_t(span.firstVertex) + span.vertexCount;
                            for (size_t v = span.firstVertex; v < end; v += 3)
                                coverage += ProjectedArea(&frame.vertices[v]);
                            const bool passed = expectHidden ? span.vertexCount == 0 : coverage > 0.0;
                            doorChecksPassed &= passed;
                            out << "DOOR_CHECK\t" << name << '\t' << pose << '\t' << label << '\t'
                                << (expectHidden ? "no_vertices" : "positive_coverage") << '\t'
                                << span.vertexCount << '\t' << coverage << '\t'
                                << (passed ? "pass" : "fail") << '\n';
                        }
                    }
#endif
                }
            }
            ++pose;
        }
    }
    std::vector<size_t> order(objects.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return objects[a].stats.triangles > objects[b].stats.triangles;
    });
    for (size_t i : order) {
        const auto& obj = objects[i];
        const auto& placed = entities[i];
        if (obj.stats.frames) ++aggregate.at(placed.modelArchiveIndex).emittingInstances;
        out << "OBJECT\t" << name << '\t' << obj.placement << '\t' << obj.type << '\t' << obj.name
            << '\t' << placed.modelArchiveIndex << '\t' << placed.x << '\t' << placed.y << '\t' << placed.z;
        WriteStats(out, obj.stats);
        out << '\n';
    }

    std::vector<int> ids;
    for (const auto& [id, entry] : aggregate) ids.push_back(id);
    std::stable_sort(ids.begin(), ids.end(), [&](int a, int b) {
        return aggregate.at(a).stats.triangles > aggregate.at(b).stats.triangles;
    });
    for (int id : ids) {
        const auto& entry = aggregate.at(id);
        std::string names;
        for (const auto& type : entry.names) {
            if (!names.empty()) names += ',';
            names += type;
        }
        out << "MODEL\t" << name << '\t' << id << '\t' << names << '\t' << entry.instances
            << '\t' << entry.emittingInstances << '\t' << entry.faces;
        WriteStats(out, entry.stats);
        out << '\n';
    }

#ifdef SK_VITA_GXM_OPAQUE_MODELS
    if (!doorChecksPassed) {
        out << "LEVEL\t" << name << "\terror\tdoor_occlusion\n";
        return false;
    }
#endif
    out << "LEVEL\t" << name << "\tok\t" << anchors.size() << '\t' << pose << '\t' << objects.size()
        << '\t' << unresolved << '\t' << aggregate.size() << '\n';
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3 || argc > 4) {
        std::cerr << "Usage: shadowkey_render_autotest GAME_ROOT REPORT.tsv [ZONE|--twilite-game01|--twilite-sweep|--twilite-door-closed|--twilite-door-open]\n";
        return 2;
    }
    try {
        const std::string_view option = argc == 4 ? argv[3] : "";
        RouteMode mode = RouteMode::Standard;
        if (option == "--twilite-game01") mode = RouteMode::Game01;
        if (option == "--twilite-sweep") mode = RouteMode::Sweep;
        if (option == "--twilite-door-closed") mode = RouteMode::DoorClosed;
        if (option == "--twilite-door-open") mode = RouteMode::DoorOpen;
        const std::string_view requestedZone = mode == RouteMode::Standard ? option : "twilite";
        std::vector<std::string> names;
        for (const auto& entry : fs::directory_iterator(argv[1])) {
            if (entry.is_regular_file() && entry.path().extension() == ".zmp") {
                const auto name = entry.path().stem().string();
                if (requestedZone.empty() || name == requestedZone) names.push_back(name);
            }
        }
        if (names.empty()) {
            std::cerr << "No matching .zmp files under " << argv[1] << '\n';
            return 2;
        }
        std::sort(names.begin(), names.end());
        sk::ModelArchive models;
        sk::EntityTypeTable types;
        if (!models.Load(argv[1]) || !types.Load(argv[1])) {
            std::cerr << "Could not load model archive or entity types\n";
            return 2;
        }
        std::ofstream out(argv[2]);
        if (!out) {
            std::cerr << "Could not open report " << argv[2] << '\n';
            return 2;
        }
        out << std::fixed << std::setprecision(6);
        const char* stats = "\temitting_poses\ttotal_triangles\tpeak_triangles\tpeak_triangle_pose"
                            "\ttotal_triangle_area_px2\tpeak_triangle_area_px2\tpeak_area_pose\thost_submit_model_sum_ms";
        out << "#HEADER\tLEVEL\tzone\tstatus\tanchors_or_error\tposes\tobjects\tunresolved\tmodels\n"
            << "#HEADER\tSKIP_ANCHOR\tzone\tanchor\treason\n"
            << "#HEADER\tPOSE\tzone\tpose\tanchor\tx\ty\tz\tyaw_rad\tpitch_rad\ttotal_triangles"
               "\ttotal_batches\tmodel_triangles\tmodel_batches\thost_render_gpu_ms\n"
            << "#HEADER\tOBJECT\tzone\tplacement\ttype\tname\tmodel\tx\ty\tz" << stats << '\n'
            << "#HEADER\tMODEL\tzone\tmodel\ttype_names\tinstances\temitting_instances\tsource_faces"
            << stats << '\n'
            << "#HEADER\tSUMMARY\tpassed\tdiscovered\n";
        if (mode != RouteMode::Standard)
            out << "#HEADER\tTARGET\tzone\tpose\ttarget\tmodel\tdistance_tiles\tmodel_vertices"
                   "\tmin_visibility\tmax_visibility\n";
#ifdef SK_VITA_GXM_OPAQUE_MODELS
        if (mode == RouteMode::DoorClosed || mode == RouteMode::DoorOpen)
            out << "#HEADER\tDOOR_CHECK\tzone\tpose\ttarget\texpected\tmodel_vertices"
                   "\ttriangle_coverage_px2\tstatus\n";
#endif
        size_t passed = 0;
        for (const auto& name : names) passed += Profile(argv[1], name, models, types, out, mode);
        out << "SUMMARY\t" << passed << '\t' << names.size() << '\n';
        out.close();
        std::cerr << "Levels complete: " << passed << '/' << names.size() << '\n';
        return passed == names.size() && out ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
