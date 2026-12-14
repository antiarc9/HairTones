// Offline check of HairTones::Decode + Compose:
//   compose_test <in.dds> <out.ppm> [streaks] [middle] [root=top|bottom|left|right]
// Writes level 0 as the game shows it (texture x tint) over a grey background, as a binary PPM. Prints the timings.
#include "Compose.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

int main(int argc, char** argv)
{
    if (argc < 3) return 2;
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    HairTones::Params p;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "streaks")) p.streaksOn = true;
        else if (!std::strcmp(argv[i], "middle")) p.midOn = true;
        else if (!std::strcmp(argv[i], "whole")) p.perGroup = false;
        else if (!std::strcmp(argv[i], "root=bottom")) p.direction = 1;
        else if (!std::strcmp(argv[i], "root=left")) p.direction = 2;
        else if (!std::strcmp(argv[i], "root=right")) p.direction = 3;
    }
    if (file.empty()) {
        std::printf("FAILED: could not read '%s'\n", argv[1]);
        return 1;
    }
    HairTones::Source source;
    std::string error;
    auto t0 = std::chrono::steady_clock::now();
    if (!HairTones::Decode(file, 2048, source, error)) {
        std::printf("FAILED: %s\n", error.c_str());
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    std::vector<HairTones::Mip> out;
    HairTones::Compose(source, p, out);
    auto t2 = std::chrono::steady_clock::now();
    const auto tint = HairTones::TintFor(p);
    std::printf("%s\ndecode %.1f ms, compose %.1f ms, tint %.3f %.3f %.3f, %zu levels out\n", source.info.c_str(), std::chrono::duration<double, std::milli>(t1 - t0).count(),
        std::chrono::duration<double, std::milli>(t2 - t1).count(), tint.r, tint.g, tint.b, out.size());
    const auto& m = out[0];
    std::ofstream o(argv[2], std::ios::binary);
    o << "P6\n" << m.w << " " << m.h << "\n255\n";
    const float t[3]{ tint.r, tint.g, tint.b };
    for (std::size_t i = 0; i < static_cast<std::size_t>(m.w) * m.h; ++i) {
        const float a = m.rgba[i * 4 + 3] / 255.0f;
        for (int k = 0; k < 3; ++k) o.put(static_cast<char>(static_cast<unsigned char>(m.rgba[i * 4 + k] * t[k] * a + 90.0f * (1.0f - a) + 0.5f)));
    }
    return 0;
}
