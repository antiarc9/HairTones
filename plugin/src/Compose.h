#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The colour work of Hair Tones, without any game code (the offline tool uses it too).
// A hair diffuse texture is read into RGBA8 mip levels. Compose() multiplies each pixel by a colour that depends on the place in the
// texture: a fade from the root colour to the tip colour along the strands, plus streaks across the strands.
// The result is divided by Tint (the brightest value of the colours in use, per channel); the game multiplies by Tint again in the hair
// shader, so dark colours keep the full 8 bits of the texture.
namespace HairTones
{
    struct Rgb
    {
        float r = 1.0f, g = 1.0f, b = 1.0f;
        bool operator==(const Rgb&) const = default;
    };

    struct Params
    {
        Rgb root{ 0.20f, 0.13f, 0.08f };
        Rgb tip{ 0.80f, 0.62f, 0.38f };
        Rgb mid{ 0.50f, 0.25f, 0.12f };
        Rgb streak{ 0.90f, 0.80f, 0.60f };
        bool midOn = false;
        float fadeStart = 0.30f;  // 0..1 along the strand: the root colour ends here
        float fadeEnd = 0.80f;    // the tip colour starts here
        int direction = 0;        // where the root is in the texture: 0 top, 1 bottom, 2 left, 3 right
        bool perGroup = true;     // the fade runs inside each strand group of the texture (off: over the whole texture)
        bool streaksOn = false;
        float streakAmount = 0.20f;    // share of the bands that are streaks
        int streakCount = 48;          // bands across the texture
        float streakSoft = 0.5f;       // 0 = hard band edges, 1 = soft
        float streakStrength = 1.0f;   // 0..1 mix of the streak colour
        float streakStart = 0.10f;     // 0..1 along the strand: streaks start here (the roots stay natural)
        int seed = 1;
        bool operator==(const Params&) const = default;
    };

    struct Mip
    {
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> rgba;  // w * h * 4
    };

    struct Source
    {
        std::vector<Mip> mips;  // level 0 first; each level is half the one before
        bool srgb = false;      // the file has an sRGB format (the result must have one too)
        std::string info;
    };

    // Reads a DDS file (every format DirectXTex reads). Levels larger than maxSize are left out when the file has smaller ones.
    // A file with one level gets its other levels from a box filter.
    bool Decode(const std::vector<std::uint8_t>& file, std::uint32_t maxSize, Source& out, std::string& error);

    // The tint colour that goes into the hair material together with the composed texture.
    Rgb TintFor(const Params& p);

    void Compose(const Source& source, const Params& p, std::vector<Mip>& out);
}
