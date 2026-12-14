#include "Compose.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace HairTones
{
    namespace
    {
        float Smooth(float x)
        {
            x = std::clamp(x, 0.0f, 1.0f);
            return x * x * (3.0f - 2.0f * x);
        }

        Rgb Lerp(const Rgb& a, const Rgb& b, float k) { return Rgb{ a.r + (b.r - a.r) * k, a.g + (b.g - a.g) * k, a.b + (b.b - a.b) * k }; }

        // 0..1 from a band number and a seed
        float Hash(std::uint32_t band, std::uint32_t seed, std::uint32_t salt)
        {
            std::uint32_t x = band * 0x9E3779B1u ^ (seed + 0x7F4A7C15u) * 0x85EBCA6Bu ^ salt * 0xC2B2AE35u;
            x ^= x >> 16;
            x *= 0x7FEB352Du;
            x ^= x >> 15;
            x *= 0x846CA68Bu;
            x ^= x >> 16;
            return static_cast<float>(x & 0xFFFFFF) / static_cast<float>(0x1000000);
        }

        // Colour of the fade at t (0 = root, 1 = tip)
        Rgb Fade(const Params& p, float t)
        {
            const float span = p.fadeEnd - p.fadeStart;
            const float g = span > 1e-4f ? std::clamp((t - p.fadeStart) / span, 0.0f, 1.0f) : (t >= p.fadeStart ? 1.0f : 0.0f);
            if (!p.midOn) return Lerp(p.root, p.tip, Smooth(g));
            return g < 0.5f ? Lerp(p.root, p.mid, Smooth(g * 2.0f)) : Lerp(p.mid, p.tip, Smooth((g - 0.5f) * 2.0f));
        }

        // How much of the streak colour is at s (0..1 across the strands)
        float StreakAt(const Params& p, float s)
        {
            const int count = std::max(1, p.streakCount);
            const float x = s * static_cast<float>(count);
            const int band = std::clamp(static_cast<int>(x), 0, count - 1);
            if (Hash(static_cast<std::uint32_t>(band), static_cast<std::uint32_t>(p.seed), 1) >= p.streakAmount) return 0.0f;
            const float f = x - static_cast<float>(band);
            const float edge = std::max(1e-3f, p.streakSoft * 0.5f);
            const float shape = Smooth(f / edge) * Smooth((1.0f - f) / edge);
            const float own = 0.6f + 0.4f * Hash(static_cast<std::uint32_t>(band), static_cast<std::uint32_t>(p.seed), 2);  // each streak has its own strength
            return shape * own * std::clamp(p.streakStrength, 0.0f, 1.0f);
        }

        bool StreaksUsed(const Params& p) { return p.streaksOn && p.streakAmount > 0.0f && p.streakStrength > 0.0f; }

        // Strand groups: a hair texture holds many groups of strands side by side and in rows. Each group is one connected area of the
        // alpha channel. The fade runs from the start to the end of each group, not of the whole texture.
        struct Groups
        {
            std::uint32_t w = 0, h = 0;
            std::vector<std::uint16_t> id;  // per pixel of the small level; every pixel belongs to a group (empty pixels: the nearest one)
            std::vector<float> lo, inv;     // per group: start along the strand (0..1 of the texture) and 1 / length
        };

        bool FindGroups(const Source& source, bool vertical, Groups& g)
        {
            const Mip* level = &source.mips.back();
            for (const Mip& m : source.mips)
                if (m.w <= 512 && m.h <= 512) {
                    level = &m;
                    break;
                }
            const std::uint32_t w = level->w, h = level->h;
            if (w < 8 || h < 8) return false;
            const std::size_t n = static_cast<std::size_t>(w) * h;
            g.w = w;
            g.h = h;
            g.id.assign(n, 0);  // 0 = none yet
            std::vector<std::uint32_t> lo, hi, stack, members;
            const std::size_t minArea = std::max<std::size_t>(16, n / 2000);
            auto solid = [&](std::size_t i) { return level->rgba[i * 4 + 3] > 32; };
            std::vector<std::uint8_t> seen(n, 0);
            for (std::size_t start = 0; start < n; ++start) {
                if (seen[start] || !solid(start)) continue;
                stack.assign(1, static_cast<std::uint32_t>(start));
                members.clear();
                seen[start] = 1;
                std::uint32_t a0 = UINT32_MAX, a1 = 0;
                while (!stack.empty()) {
                    const std::uint32_t i = stack.back();
                    stack.pop_back();
                    members.push_back(i);
                    const std::uint32_t x = i % w, y = i / w, a = vertical ? y : x;
                    a0 = std::min(a0, a);
                    a1 = std::max(a1, a);
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int nx = static_cast<int>(x) + dx, ny = static_cast<int>(y) + dy;
                            if (nx < 0 || ny < 0 || nx >= static_cast<int>(w) || ny >= static_cast<int>(h)) continue;
                            const std::size_t j = static_cast<std::size_t>(ny) * w + static_cast<std::size_t>(nx);
                            if (seen[j] || !solid(j)) continue;
                            seen[j] = 1;
                            stack.push_back(static_cast<std::uint32_t>(j));
                        }
                }
                if (members.size() < minArea || lo.size() >= 65000) continue;  // specks join the nearest group below
                lo.push_back(a0);
                hi.push_back(a1 + 1);
                const std::uint16_t label = static_cast<std::uint16_t>(lo.size());
                for (std::uint32_t i : members) g.id[i] = label;
            }
            if (lo.empty()) return false;
            // every other pixel gets the nearest group (breadth-first from all groups at once)
            std::vector<std::uint32_t> front, next;
            for (std::size_t i = 0; i < n; ++i)
                if (g.id[i]) front.push_back(static_cast<std::uint32_t>(i));
            while (!front.empty()) {
                next.clear();
                for (std::uint32_t i : front) {
                    const std::uint32_t x = i % w, y = i / w;
                    const std::uint16_t label = g.id[i];
                    auto visit = [&](std::uint32_t j) {
                        if (g.id[j]) return;
                        g.id[j] = label;
                        next.push_back(j);
                    };
                    if (x > 0) visit(i - 1);
                    if (x + 1 < w) visit(i + 1);
                    if (y > 0) visit(i - w);
                    if (y + 1 < h) visit(i + w);
                }
                front.swap(next);
            }
            const float size = static_cast<float>(vertical ? h : w);
            g.lo.assign(lo.size() + 1, 0.0f);
            g.inv.assign(lo.size() + 1, 1.0f);
            for (std::size_t k = 0; k < lo.size(); ++k) {
                g.lo[k + 1] = static_cast<float>(lo[k]) / size;
                g.inv[k + 1] = size / static_cast<float>(std::max(1u, hi[k] - lo[k]));
            }
            return true;
        }

        void BoxHalf(const Mip& in, Mip& out)
        {
            out.w = std::max(1u, in.w / 2);
            out.h = std::max(1u, in.h / 2);
            out.rgba.resize(static_cast<std::size_t>(out.w) * out.h * 4);
            for (std::uint32_t y = 0; y < out.h; ++y) {
                const std::uint32_t y0 = std::min(in.h - 1, y * 2), y1 = std::min(in.h - 1, y * 2 + 1);
                for (std::uint32_t x = 0; x < out.w; ++x) {
                    const std::uint32_t x0 = std::min(in.w - 1, x * 2), x1 = std::min(in.w - 1, x * 2 + 1);
                    const std::uint8_t* a = &in.rgba[(static_cast<std::size_t>(y0) * in.w + x0) * 4];
                    const std::uint8_t* b = &in.rgba[(static_cast<std::size_t>(y0) * in.w + x1) * 4];
                    const std::uint8_t* c = &in.rgba[(static_cast<std::size_t>(y1) * in.w + x0) * 4];
                    const std::uint8_t* d = &in.rgba[(static_cast<std::size_t>(y1) * in.w + x1) * 4];
                    std::uint8_t* o = &out.rgba[(static_cast<std::size_t>(y) * out.w + x) * 4];
                    for (int k = 0; k < 4; ++k) o[k] = static_cast<std::uint8_t>((a[k] + b[k] + c[k] + d[k] + 2) / 4);
                }
            }
        }
    }

    bool Decode(const std::vector<std::uint8_t>& file, std::uint32_t maxSize, Source& out, std::string& error)
    {
        out = Source{};
        DirectX::TexMetadata meta{};
        DirectX::ScratchImage loaded;
        HRESULT hr = DirectX::LoadFromDDSMemory(file.data(), file.size(), DirectX::DDS_FLAGS_NONE, &meta, loaded);
        if (FAILED(hr)) {
            error = std::format("not a DDS file that DirectXTex reads (0x{:08X})", static_cast<std::uint32_t>(hr));
            return false;
        }
        const DXGI_FORMAT fileFormat = meta.format;
        out.srgb = DirectX::IsSRGB(fileFormat);
        if (out.srgb) loaded.OverrideFormat(DirectX::MakeLinear(fileFormat));  // keep the stored values; the result gets an sRGB format again

        const std::size_t levels = std::max<std::size_t>(1, meta.mipLevels);
        std::size_t first = 0;
        while (first + 1 < levels) {
            const DirectX::Image* img = loaded.GetImage(first, 0, 0);
            if (!img || (img->width <= maxSize && img->height <= maxSize)) break;
            ++first;
        }
        for (std::size_t level = first; level < levels; ++level) {
            const DirectX::Image* img = loaded.GetImage(level, 0, 0);
            if (!img) break;
            DirectX::ScratchImage rgba;
            if (DirectX::IsCompressed(img->format)) hr = DirectX::Decompress(*img, DXGI_FORMAT_R8G8B8A8_UNORM, rgba);
            else if (img->format == DXGI_FORMAT_R8G8B8A8_UNORM) hr = rgba.InitializeFromImage(*img);
            else hr = DirectX::Convert(*img, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_FORCE_NON_WIC, DirectX::TEX_THRESHOLD_DEFAULT, rgba);
            const DirectX::Image* px = SUCCEEDED(hr) ? rgba.GetImage(0, 0, 0) : nullptr;
            if (!px || px->width == 0 || px->height == 0) {
                if (out.mips.empty()) {
                    error = std::format("DXGI format {} could not be converted (0x{:08X})", static_cast<int>(fileFormat), static_cast<std::uint32_t>(hr));
                    return false;
                }
                break;  // the levels read so far are enough
            }
            Mip mip;
            mip.w = static_cast<std::uint32_t>(px->width);
            mip.h = static_cast<std::uint32_t>(px->height);
            if (!out.mips.empty()) {
                const Mip& prev = out.mips.back();
                if (mip.w != std::max(1u, prev.w / 2) || mip.h != std::max(1u, prev.h / 2)) break;  // not a regular chain: stop here
            }
            mip.rgba.resize(static_cast<std::size_t>(mip.w) * mip.h * 4);
            for (std::uint32_t y = 0; y < mip.h; ++y) std::memcpy(&mip.rgba[static_cast<std::size_t>(y) * mip.w * 4], px->pixels + y * px->rowPitch, static_cast<std::size_t>(mip.w) * 4);
            out.mips.push_back(std::move(mip));
        }
        if (out.mips.empty()) {
            error = "the file has no picture";
            return false;
        }
        const std::size_t fromFile = out.mips.size();
        if (fromFile == 1) {
            while (out.mips.back().w > 1 || out.mips.back().h > 1) {
                Mip next;
                BoxHalf(out.mips.back(), next);
                out.mips.push_back(std::move(next));
            }
        }
        out.info = std::format("DXGI {}{} {}x{}, {} levels ({} from the file, {} left out)", static_cast<int>(fileFormat), out.srgb ? " sRGB" : "", out.mips[0].w, out.mips[0].h,
            out.mips.size(), fromFile, first);
        return true;
    }

    Rgb TintFor(const Params& p)
    {
        Rgb t = p.root;
        auto take = [&](const Rgb& c) {
            t.r = std::max(t.r, c.r);
            t.g = std::max(t.g, c.g);
            t.b = std::max(t.b, c.b);
        };
        take(p.tip);
        if (p.midOn) take(p.mid);
        if (StreaksUsed(p)) take(p.streak);
        t.r = std::clamp(t.r, 0.004f, 1.0f);
        t.g = std::clamp(t.g, 0.004f, 1.0f);
        t.b = std::clamp(t.b, 0.004f, 1.0f);
        return t;
    }

    void Compose(const Source& source, const Params& p, std::vector<Mip>& out)
    {
        const Rgb tint = TintFor(p);
        const bool streaks = StreaksUsed(p);
        const bool vertical = p.direction == 0 || p.direction == 1;  // the strands run top-bottom in the texture
        const bool flip = p.direction == 1 || p.direction == 3;
        out.clear();
        out.reserve(source.mips.size());
        if (source.mips.empty()) return;

        Groups groups;
        const bool grouped = p.perGroup && FindGroups(source, vertical, groups);

        // colour of the fade and start of the streaks, by the place along the strand (0 = root, 1 = tip)
        constexpr int kLut = 1024;
        std::vector<Rgb> fade(kLut + 1);
        std::vector<float> streakFade(kLut + 1);
        for (int i = 0; i <= kLut; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kLut);
            fade[i] = Fade(p, t);
            streakFade[i] = p.streakStart <= 0.0f ? 1.0f : Smooth((t - (p.streakStart - 0.08f)) / 0.16f);
        }
        const float kr = 1.0f / tint.r, kg = 1.0f / tint.g, kb = 1.0f / tint.b;

        std::vector<float> streakAt;  // per step across the strands
        for (const Mip& in : source.mips) {
            const std::uint32_t along = vertical ? in.h : in.w, across = vertical ? in.w : in.h;
            streakAt.assign(across, 0.0f);
            if (streaks)
                for (std::uint32_t i = 0; i < across; ++i) streakAt[i] = StreakAt(p, (static_cast<float>(i) + 0.5f) / static_cast<float>(across));

            Mip mip;
            mip.w = in.w;
            mip.h = in.h;
            mip.rgba.resize(in.rgba.size());
            for (std::uint32_t y = 0; y < in.h; ++y) {
                const std::uint8_t* src = &in.rgba[static_cast<std::size_t>(y) * in.w * 4];
                std::uint8_t* dst = &mip.rgba[static_cast<std::size_t>(y) * in.w * 4];
                const std::size_t gy = grouped ? std::min<std::size_t>(groups.h - 1, static_cast<std::size_t>(y) * groups.h / in.h) : 0;
                for (std::uint32_t x = 0; x < in.w; ++x, src += 4, dst += 4) {
                    const std::uint32_t a = vertical ? y : x, s = vertical ? x : y;
                    float t = (static_cast<float>(a) + 0.5f) / static_cast<float>(along);
                    if (grouped) {
                        const std::size_t gx = std::min<std::size_t>(groups.w - 1, static_cast<std::size_t>(x) * groups.w / in.w);
                        const std::uint16_t id = groups.id[gy * groups.w + gx];
                        t = (t - groups.lo[id]) * groups.inv[id];
                    }
                    t = std::clamp(t, 0.0f, 1.0f);
                    if (flip) t = 1.0f - t;
                    const int li = static_cast<int>(t * static_cast<float>(kLut) + 0.5f);
                    Rgb c = fade[li];
                    if (streaks) {
                        const float k = streakAt[s] * streakFade[li];
                        if (k > 0.0f) c = Lerp(c, p.streak, k);
                    }
                    dst[0] = static_cast<std::uint8_t>(std::min(255.0f, static_cast<float>(src[0]) * c.r * kr + 0.5f));
                    dst[1] = static_cast<std::uint8_t>(std::min(255.0f, static_cast<float>(src[1]) * c.g * kg + 0.5f));
                    dst[2] = static_cast<std::uint8_t>(std::min(255.0f, static_cast<float>(src[2]) * c.b * kb + 0.5f));
                    dst[3] = src[3];
                }
            }
            out.push_back(std::move(mip));
        }
    }
}
