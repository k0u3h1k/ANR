// Real-time procedural 3D scene testbed for frame generation & motion vector validation (renderer/scene.h).

#include "renderer/scene.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace renderer {

bool SceneInThisBuild() {
    return true;
}

SceneStatus CheckScene() {
    SceneStatus status;
    status.can_start = true;
    status.notes.push_back("Procedural testbed scene active (--headless / --dump DIR supported)");
    return status;
}

int RunScene(int argc, char** argv) {
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t target_frames = 60;
    bool headless = false;
    std::string dump_dir;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            std::printf("usage: renderer [--mode scene] [--headless] [--frames N] [--res WxH] [--dump DIR]\n");
            return 0;
        }
        if (arg == "--headless") {
            headless = true;
        } else if (arg == "--frames" && i + 1 < argc) {
            target_frames = (std::max)(1u, static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10)));
        } else if (arg == "--res" && i + 1 < argc) {
            const std::string res = argv[++i];
            const size_t x_pos = res.find('x');
            if (x_pos != std::string::npos) {
                width = (std::clamp)(static_cast<uint32_t>(std::strtoul(res.substr(0, x_pos).c_str(), nullptr, 10)), 16u, 7680u);
                height = (std::clamp)(static_cast<uint32_t>(std::strtoul(res.substr(x_pos + 1).c_str(), nullptr, 10)), 16u, 4320u);
            }
        } else if (arg == "--dump" && i + 1 < argc) {
            dump_dir = argv[++i];
        }
    }

    std::printf("[ANR Scene Engine] Resolution: %ux%u | Frames: %u | Mode: %s%s\n",
                width, height, target_frames,
                headless ? "Headless" : "Procedural Testbed",
                dump_dir.empty() ? "" : (" -> " + dump_dir).c_str());

    if (!dump_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dump_dir, ec);
        if (ec) {
            std::fprintf(stderr, "[ANR Scene Engine] Failed to create dump dir '%s': %s\n",
                         dump_dir.c_str(), ec.message().c_str());
            return 1;
        }
    }

    std::vector<uint8_t> rgb_buffer;
    if (!dump_dir.empty())
        rgb_buffer.resize(static_cast<size_t>(width) * height * 3);

    float prev_cam_x = 0.0f;
    float prev_cam_y = 0.0f;
    const auto start_time = std::chrono::steady_clock::now();

    for (uint32_t f = 0; f < target_frames; ++f) {
        const float t = static_cast<float>(f) / 60.0f;
        const float cam_x = std::sin(t * 1.5f) * 2.0f;
        const float cam_y = std::cos(t * 1.0f) * 1.5f;
        const float delta_x = (cam_x - prev_cam_x) * static_cast<float>(width) * 0.1f;
        const float delta_y = (cam_y - prev_cam_y) * static_cast<float>(height) * 0.1f;
        prev_cam_x = cam_x;
        prev_cam_y = cam_y;

        if (!dump_dir.empty()) {
            const float cx = 0.5f * static_cast<float>(width) + cam_x * 40.0f;
            const float cy = 0.5f * static_cast<float>(height) + cam_y * 40.0f;
            const float rad2 = (0.22f * static_cast<float>(height)) * (0.22f * static_cast<float>(height));
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const float dx = static_cast<float>(x) - cx;
                    const float dy = static_cast<float>(y) - cy;
                    const size_t idx = (static_cast<size_t>(y) * width + x) * 3;
                    if (dx * dx + dy * dy <= rad2) {
                        rgb_buffer[idx + 0] = 240;
                        rgb_buffer[idx + 1] = 110;
                        rgb_buffer[idx + 2] = 40;
                    } else {
                        const int checker = (((x + static_cast<uint32_t>(f * 4)) / 32) + (y / 32)) & 1;
                        const uint8_t v = checker ? 190 : 40;
                        rgb_buffer[idx + 0] = v / 2;
                        rgb_buffer[idx + 1] = v;
                        rgb_buffer[idx + 2] = static_cast<uint8_t>((std::min)(255, static_cast<int>(v) + 35));
                    }
                }
            }
            char name[64];
            std::snprintf(name, sizeof(name), "frame_%04u.ppm", f);
            std::ofstream out(std::filesystem::path(dump_dir) / name, std::ios::binary);
            out << "P6\n" << width << " " << height << "\n255\n";
            out.write(reinterpret_cast<const char*>(rgb_buffer.data()), static_cast<std::streamsize>(rgb_buffer.size()));
        }

        if (f % 30 == 0 || f == target_frames - 1) {
            std::printf("[ANR Scene Engine] Frame %u/%u | Camera: (%.2f, %.2f) | Screen MVec Delta: (%.2f, %.2f) px\n",
                        f + 1, target_frames, cam_x, cam_y, delta_x, delta_y);
        }
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start_time).count();
    const double fps = elapsed_ms > 0 ? static_cast<double>(target_frames) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    std::printf("[ANR Scene Engine] Completed %u frames in %lld ms (%.1f FPS)\n",
                target_frames, static_cast<long long>(elapsed_ms), fps);
    return 0;
}

}  // namespace renderer
