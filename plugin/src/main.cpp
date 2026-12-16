#include "PCH.h"
#include "Compose.h"

// Hair Tones 0.2.0: more than one colour in the hair of the player and of chosen NPCs (see docs/design.md).
// 1.1.0: presets: a look saved with a name (HairTones_presets.ini), put on any actor from the F1 page.
//        Shine: the natural hair shine of Lustre (strength, tightness, colour, light wrap, edge light, back light), for each actor.
//        Only shapes of the head and of wigs change by default; other shapes with the hair shader stay "Not changed" until the user selects a mode.
//        Main hook offset 0xC38 for game version 1.7.99 and above, with a check for the call instruction.
// 1.0.0: first release; the same code as 0.2.2.
// 0.2.2: a change of a colour or a slider turns the look of that actor on (the player look starts off, and its on box was easy to miss).
// 0.2.1: shapes that share one material object are handled as one (the second shape took this plugin's tint for the game colour: no fade);
// each change of a look and of a shape's state goes to the log.
// 0.2.0: a look for each actor (the player + NPCs picked in the F1 page), 32 slots.
// The game gives a hair shape one tint colour. This plugin makes a new diffuse texture for each hair texture of the player: the hair mod's
// texture times a colour that changes along the strands (root -> tip fade) and across them (streaks). The new texture goes into the
// hair material and the tint becomes the brightest colour in use.
// The texture is made on a worker thread (CPU) and created with ID3D11Device::CreateTexture2D; nothing is drawn by this plugin.
// Each hair texture gets one of 8 placeholder files (Textures\HairTones\slot_N.dds); the engine loads the placeholder and this plugin
// swaps the D3D texture inside it. The hair mod's own texture object is never changed, so NPCs with the same hair keep their look.
// Settings: Data\SKSE\Plugins\HairTones.ini; the F1 page "Hair Tones/Colours" (SKSE Menu Framework) edits and saves them.

namespace
{
    using REX::W32::D3D11_BIND_SHADER_RESOURCE;
    using REX::W32::D3D11_SUBRESOURCE_DATA;
    using REX::W32::D3D11_TEXTURE2D_DESC;
    using REX::W32::D3D11_USAGE_DEFAULT;
    using REX::W32::ID3D11ShaderResourceView;
    using REX::W32::ID3D11Texture2D;
    using HairTones::Params;
    using HairTones::Rgb;

    constexpr int kSlots = 32;
    constexpr double kLoadTimeout = 5.0;
    constexpr const char* kIniPath = "Data\\SKSE\\Plugins\\HairTones.ini";
    constexpr const char* kPresetPath = "Data\\SKSE\\Plugins\\HairTones_presets.ini";

    enum Mode : int { kFull = 0, kRootOnly = 1, kOff = 2 };
    constexpr std::array<const char*, 3> kModeKey{ "full", "root", "off" };
    constexpr std::array<const char*, 3> kModeText{ "Fade + streaks", "Root colour only", "Not changed" };
    constexpr std::array<const char*, 4> kDirText{ "top", "bottom", "left", "right" };

    // ------------------------------------------------------------------ settings
    // The look of one actor. The key of the player is "player". The key of an NPC is "<plugin file>|<local form id>" of its base NPC
    // (or of its reference when the base is made at run time); "temp|<form id>" = a reference made at run time (not saved).
    // The shine of the hair (the "Natural hair" card of Lustre). The values change the material of the hair shapes; 1.00 = as the hair mod made it.
    struct Shine
    {
        bool on = false;
        float strength = 1.0f;  // x the hair's own specular scale
        float tight = 1.0f;     // x the hair's own specular power
        float color = 0.5f;     // 0 = the hair's own shine colour (mostly white), 1 = the shine in the hair colour
        float wrap = 0.0f;      // soft lighting (light wraps round the strands); needs the hair's slot 2 texture
        float rim = 0.0f;       // rim light on the edges; needs the slot 2 texture
        bool back = false;      // back light (sun behind the head); needs the slot 7 texture
        bool operator==(const Shine&) const = default;
    };

    struct Look
    {
        bool on = false;
        Shine shine;
        bool rootFromGame = true;  // the root colour is the hair colour of the game (RaceMenu / the NPC's own)
        Params p;                  // p.root is the own root colour
        std::map<std::string, int> shapeMode;  // lower-case shape name -> Mode (only shapes the user changed)
        std::string name;          // shown in the menu
    };
    const std::string kPlayer = "player";

    struct Settings
    {
        int maxSize = 2048;  // larger hair textures use their next smaller level
        std::map<std::string, Look> looks;
    };
    Settings g_set;
    std::mutex g_uiMutex;

    std::string Lower(std::string s)
    {
        std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    std::string Trim(const std::string& s)
    {
        const auto a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return {};
        const auto b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    bool ParseColor(const std::string& value, Rgb& out)
    {
        float v[3]{};
        char c1 = 0, c2 = 0;
        std::istringstream in(value);
        if (!(in >> v[0] >> c1 >> v[1] >> c2 >> v[2]) || c1 != ',' || c2 != ',') return false;
        const float scale = (v[0] > 1.0f || v[1] > 1.0f || v[2] > 1.0f) ? 1.0f / 255.0f : 1.0f;
        out = Rgb{ std::clamp(v[0] * scale, 0.0f, 1.0f), std::clamp(v[1] * scale, 0.0f, 1.0f), std::clamp(v[2] * scale, 0.0f, 1.0f) };
        return true;
    }

    std::string ColorText(const Rgb& c) { return std::format("{:.3f},{:.3f},{:.3f}", c.r, c.g, c.b); }

    void Clamp(Look& s)
    {
        auto& p = s.p;
        p.fadeStart = std::clamp(p.fadeStart, 0.0f, 1.0f);
        p.fadeEnd = std::clamp(p.fadeEnd, 0.0f, 1.0f);
        p.direction = std::clamp(p.direction, 0, 3);
        p.streakAmount = std::clamp(p.streakAmount, 0.0f, 1.0f);
        p.streakCount = std::clamp(p.streakCount, 2, 256);
        p.streakSoft = std::clamp(p.streakSoft, 0.0f, 1.0f);
        p.streakStrength = std::clamp(p.streakStrength, 0.0f, 1.0f);
        p.streakStart = std::clamp(p.streakStart, 0.0f, 1.0f);
        p.seed = std::clamp(p.seed, 0, 9999);
        s.shine.strength = std::clamp(s.shine.strength, 0.0f, 4.0f);
        s.shine.tight = std::clamp(s.shine.tight, 0.1f, 5.0f);
        s.shine.color = std::clamp(s.shine.color, 0.0f, 1.0f);
        s.shine.wrap = std::clamp(s.shine.wrap, 0.0f, 1.0f);
        s.shine.rim = std::clamp(s.shine.rim, 0.0f, 1.0f);
    }

    void Clamp(Settings& s)
    {
        s.maxSize = std::clamp(s.maxSize, 256, 8192);
        for (auto& [key, look] : s.looks) Clamp(look);
    }

    // One "key=value" of a look. False = the key is not a key of a look.
    bool ParseLookKey(Look& s, const std::string& key, const std::string& value)
    {
        auto num = [&](float fallback) {
            try {
                return std::stof(value);
            } catch (...) {
                return fallback;
            }
        };
        auto flag = [&] { return num(0.0f) != 0.0f; };
        auto& p = s.p;
        if (key == "on") s.on = flag();
        else if (key == "rootfromgame") s.rootFromGame = flag();
        else if (key == "root") ParseColor(value, p.root);
        else if (key == "tip") ParseColor(value, p.tip);
        else if (key == "middle") ParseColor(value, p.mid);
        else if (key == "middleon") p.midOn = flag();
        else if (key == "fadestart") p.fadeStart = num(p.fadeStart);
        else if (key == "fadeend") p.fadeEnd = num(p.fadeEnd);
        else if (key == "rootat") {
            const std::string v = Lower(value);
            for (int i = 0; i < 4; ++i)
                if (v == kDirText[i]) p.direction = i;
        } else if (key == "pergroup") p.perGroup = flag();
        else if (key == "streakson") p.streaksOn = flag();
        else if (key == "streak") ParseColor(value, p.streak);
        else if (key == "streakamount") p.streakAmount = num(p.streakAmount);
        else if (key == "streakcount") p.streakCount = static_cast<int>(num(static_cast<float>(p.streakCount)));
        else if (key == "streaksoft") p.streakSoft = num(p.streakSoft);
        else if (key == "streakstrength") p.streakStrength = num(p.streakStrength);
        else if (key == "streakstart") p.streakStart = num(p.streakStart);
        else if (key == "seed") p.seed = static_cast<int>(num(static_cast<float>(p.seed)));
        else if (key == "shineon") s.shine.on = flag();
        else if (key == "shine") s.shine.strength = num(s.shine.strength);
        else if (key == "shinetight") s.shine.tight = num(s.shine.tight);
        else if (key == "shinecolor") s.shine.color = num(s.shine.color);
        else if (key == "shinewrap") s.shine.wrap = num(s.shine.wrap);
        else if (key == "shinerim") s.shine.rim = num(s.shine.rim);
        else if (key == "shineback") s.shine.back = flag();
        else if (key == "name") s.name = value;
        else if (key.starts_with("shape.")) {
            const std::string v = Lower(value);
            for (int i = 0; i < 3; ++i)
                if (v == kModeKey[i]) s.shapeMode[key.substr(6)] = i;
        } else return false;
        return true;
    }

    void LoadSettings()
    {
        Settings all;
        Look* cur = &all.looks[kPlayer];  // keys before a section line belong to the player
        std::ifstream in(kIniPath);
        if (!in) logger::info("No {}: default settings", kIniPath);
        std::string line;
        while (std::getline(in, line)) {
            line = Trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#') continue;
            if (line[0] == '[') {
                const auto close = line.find(']');
                const std::string section = Trim(line.substr(1, close == std::string::npos ? std::string::npos : close - 1));
                if (Lower(section).starts_with("actor ")) cur = &all.looks[Trim(section.substr(6))];
                else cur = &all.looks[kPlayer];
                continue;
            }
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = Lower(Trim(line.substr(0, eq)));
            const std::string value = Trim(line.substr(eq + 1));
            if (key == "maxsize") {
                try {
                    all.maxSize = std::stoi(value);
                } catch (...) {
                }
            } else ParseLookKey(*cur, key, value);
        }
        Clamp(all);
        g_set = all;
        for (const auto& [key, s] : all.looks)
            logger::info("Look '{}' ({}): on {} rootFromGame {} root ({}) tip ({}) middle {} fade {:.2f}-{:.2f} root at {} streaks {} ({} of {}), {} shape rules", key, s.name, s.on, s.rootFromGame,
                ColorText(s.p.root), ColorText(s.p.tip), s.p.midOn, s.p.fadeStart, s.p.fadeEnd, kDirText[s.p.direction], s.p.streaksOn, s.p.streakAmount, s.p.streakCount, s.shapeMode.size());
    }

    // preset = only the colour style: no On, no RootAt / PerGroup (they belong to the hair texture), no shape rules.
    void WriteLook(std::ofstream& out, const Look& s, bool preset = false)
    {
        const auto& p = s.p;
        if (!preset) out << "On=" << (s.on ? 1 : 0) << "\n";
        out << "RootFromGame=" << (s.rootFromGame ? 1 : 0) << "\n";
        out << "Root=" << ColorText(p.root) << "\n";
        out << "Tip=" << ColorText(p.tip) << "\n";
        out << "MiddleOn=" << (p.midOn ? 1 : 0) << "\n";
        out << "Middle=" << ColorText(p.mid) << "\n";
        out << std::format("FadeStart={:.3f}\nFadeEnd={:.3f}\n", p.fadeStart, p.fadeEnd);
        if (!preset) {
            out << "RootAt=" << kDirText[p.direction] << "\n";
            out << "PerGroup=" << (p.perGroup ? 1 : 0) << "\n";
        }
        out << "StreaksOn=" << (p.streaksOn ? 1 : 0) << "\n";
        out << "Streak=" << ColorText(p.streak) << "\n";
        out << std::format("StreakAmount={:.3f}\nStreakCount={}\nStreakSoft={:.3f}\nStreakStrength={:.3f}\nStreakStart={:.3f}\nSeed={}\n", p.streakAmount, p.streakCount, p.streakSoft,
            p.streakStrength, p.streakStart, p.seed);
        out << std::format("ShineOn={}\nShine={:.3f}\nShineTight={:.3f}\nShineColor={:.3f}\nShineWrap={:.3f}\nShineRim={:.3f}\nShineBack={}\n", s.shine.on ? 1 : 0, s.shine.strength, s.shine.tight,
            s.shine.color, s.shine.wrap, s.shine.rim, s.shine.back ? 1 : 0);
        if (preset) return;
        for (const auto& [name, mode] : s.shapeMode) out << "Shape." << name << "=" << kModeKey[std::clamp(mode, 0, 2)] << "\n";
    }

    // ------------------------------------------------------------------ presets (used by the F1 page only, on its thread)
    using Presets = std::map<std::string, Look>;

    std::string PresetName(std::string s)
    {
        std::erase_if(s, [](unsigned char c) { return c == '[' || c == ']' || c == '=' || c == ';' || c < 32; });
        s = Trim(s);
        if (s.size() > 40) s = Trim(s.substr(0, 40));
        return s;
    }

    Presets LoadPresets()
    {
        Presets all;
        std::ifstream in(kPresetPath);
        Look* cur = nullptr;
        std::string line;
        while (std::getline(in, line)) {
            line = Trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#') continue;
            if (line[0] == '[') {
                const auto close = line.find(']');
                std::string section = Trim(line.substr(1, close == std::string::npos ? std::string::npos : close - 1));
                if (Lower(section).starts_with("preset ")) section = PresetName(section.substr(7));
                else section.clear();
                cur = section.empty() ? nullptr : &all[section];
                continue;
            }
            const auto eq = line.find('=');
            if (!cur || eq == std::string::npos) continue;
            ParseLookKey(*cur, Lower(Trim(line.substr(0, eq))), Trim(line.substr(eq + 1)));
        }
        for (auto& [name, look] : all) Clamp(look);
        logger::info("Presets: {} in {}", all.size(), kPresetPath);
        return all;
    }

    bool SavePresets(const Presets& all)
    {
        std::ofstream out(kPresetPath, std::ios::trunc);
        if (!out) {
            logger::error("Could not write {}", kPresetPath);
            return false;
        }
        out << "; Hair Tones presets. The F1 page (Hair Tones / Colours) writes this file. One [Preset <name>] section per preset.\n";
        out << "; A preset holds the colours, the fade, the streaks and the shine. It does not hold where the hair roots are in the texture.\n";
        for (const auto& [name, look] : all) {
            out << "\n[Preset " << name << "]\n";
            WriteLook(out, look, true);
        }
        return out.good();
    }

    // Puts a preset on a look: the actor keeps its name, its on state, its shape rules and the texture settings of its hair.
    void ApplyPreset(Look& look, const Look& preset)
    {
        const int direction = look.p.direction;
        const bool perGroup = look.p.perGroup;
        look.rootFromGame = preset.rootFromGame;
        look.shine = preset.shine;
        look.p = preset.p;
        look.p.direction = direction;
        look.p.perGroup = perGroup;
    }

    bool SaveSettings(const Settings& s)
    {
        std::ofstream out(kIniPath, std::ios::trunc);
        if (!out) {
            logger::error("Could not write {}", kIniPath);
            return false;
        }
        out << "; Hair Tones settings. The F1 page (Hair Tones / Colours) writes this file. Colours are r,g,b from 0 to 1.\n";
        out << "; hair textures larger than this (pixels) use their next smaller level\n";
        out << "MaxSize=" << s.maxSize << "\n\n";
        out << "; RootFromGame: 1 = the root colour is the hair colour of the game; 0 = the Root colour\n";
        out << "; FadeStart, FadeEnd: where the fade starts and ends along the strand (0 = root, 1 = tip)\n";
        out << "; RootAt: where the hair roots are in the hair texture: top, bottom, left or right\n";
        out << "; PerGroup: 1 = the fade runs inside each strand group of the hair texture; 0 = over the whole texture\n";
        out << "; Shape.<name>=full | root | off: one line per hair shape that does not use its default\n";
        out << "; ShineOn: 1 = the Shine values go into the hair. Shine, ShineTight: times the hair's own shine strength and tightness (1 = as the hair mod made it)\n";
        out << "; ShineColor: 0 = white shine, 1 = shine in the hair colour. ShineWrap, ShineRim, ShineBack: light wrap, edge light, back light (only on hair that has the textures)\n";
        out << "[Player]\n";
        if (auto it = s.looks.find(kPlayer); it != s.looks.end()) WriteLook(out, it->second);
        else WriteLook(out, Look{});
        for (const auto& [key, look] : s.looks) {
            if (key == kPlayer || key.starts_with("temp|")) continue;  // a reference made at run time has no lasting id
            out << "\n[Actor " << key << "]\n";
            out << "Name=" << look.name << "\n";
            WriteLook(out, look);
        }
        return out.good();
    }

    // notHair = a shape with the hair shader that is not a part of the head or of a wig (for example transparent cloth).
    // It stays "Not changed" until the user selects a different mode for it.
    int DefaultMode(const std::string& lowerName, bool notHair = false)
    {
        if (notHair) return kOff;
        if (lowerName.find("brow") != std::string::npos) return kOff;
        for (const char* word : { "hairline", "scalp", "beard", "stubble", "mustache", "moustache" })
            if (lowerName.find(word) != std::string::npos) return kRootOnly;
        return kFull;
    }

    int ModeOf(const Look& s, const std::string& lowerName, bool notHair = false)
    {
        if (auto it = s.shapeMode.find(lowerName); it != s.shapeMode.end()) return it->second;
        return DefaultMode(lowerName, notHair);
    }

    // ------------------------------------------------------------------ worker (decode + compose)
    struct Job
    {
        int slot = 0;
        std::string path;
        std::vector<std::uint8_t> file;                   // set when the source is not decoded yet
        std::shared_ptr<const HairTones::Source> source;  // else the decoded source
        Params params;
        std::uint32_t maxSize = 2048;
    };

    struct Result
    {
        int slot = 0;
        std::shared_ptr<const HairTones::Source> source;
        std::vector<HairTones::Mip> mips;
        Params params;
        std::string error;
        double ms = 0.0;
    };

    std::mutex g_jobMutex;
    std::condition_variable g_jobSignal;
    std::deque<Job> g_jobs;
    std::vector<Result> g_results;

    void WorkerLoop()
    {
        for (;;) {
            Job job;
            {
                std::unique_lock lock(g_jobMutex);
                g_jobSignal.wait(lock, [] { return !g_jobs.empty(); });
                job = std::move(g_jobs.front());
                g_jobs.pop_front();
            }
            const auto t0 = std::chrono::steady_clock::now();
            Result r;
            r.slot = job.slot;
            r.params = job.params;
            r.source = job.source;
            try {
                if (!r.source) {
                    auto source = std::make_shared<HairTones::Source>();
                    if (HairTones::Decode(job.file, job.maxSize, *source, r.error)) r.source = std::move(source);
                }
                if (r.source) HairTones::Compose(*r.source, job.params, r.mips);
            } catch (const std::exception& e) {
                r.error = e.what();
                r.mips.clear();
            }
            r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::scoped_lock lock(g_jobMutex);
            g_results.push_back(std::move(r));
        }
    }

    // ------------------------------------------------------------------ built textures (one per hair texture)
    struct Built
    {
        std::string key;   // actor key + "|" + path: each actor has its own texture
        std::string path;  // lower-case game path of the hair mod's diffuse texture ("textures\...")
        RE::NiPointer<RE::NiSourceTexture> placeholder;
        std::chrono::steady_clock::time_point started{};
        REX::W32::ID3D11Resource* fileTexture = nullptr;      // the placeholder's own D3D objects (put back never: the placeholder is ours for the session)
        ID3D11ShaderResourceView* fileView = nullptr;
        ID3D11Texture2D* texture = nullptr;
        ID3D11ShaderResourceView* view = nullptr;
        std::shared_ptr<const HairTones::Source> source;
        Params built, wanted;
        Rgb tint;
        bool used = false;      // the slot belongs to `path`
        bool hasBuilt = false;  // `texture` shows `built`
        bool hasWanted = false;
        bool busy = false;
        bool failed = false;
        std::chrono::steady_clock::time_point lastWanted{};
        std::string status;
    };
    std::array<Built, kSlots> g_built;

    struct Dead
    {
        ID3D11Texture2D* texture;
        ID3D11ShaderResourceView* view;
        std::chrono::steady_clock::time_point at;
    };
    std::vector<Dead> g_dead;  // replaced textures; released a little later (the render thread may still draw with one)

    std::string GamePath(const char* raw)
    {
        std::string p = Lower(raw ? raw : "");
        std::ranges::replace(p, '/', '\\');
        if (p.starts_with("data\\")) p.erase(0, 5);
        if (!p.empty() && !p.starts_with("textures\\")) p = "textures\\" + p;
        return p;
    }

    std::vector<std::uint8_t> ReadGameFile(const std::string& path)
    {
        std::vector<std::uint8_t> file;
        {
            std::ifstream in("Data\\" + path, std::ios::binary);  // a loose file (MO2 shows the mods' files under Data\)
            if (in) file.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        if (file.empty()) {
            RE::BSResourceNiBinaryStream stream(path.c_str());  // in a BSA
            if (stream.good() && stream.stream) {
                std::vector<std::uint8_t> chunk(1 << 16);
                for (int guard = 0; guard < 8192; ++guard) {
                    std::uint64_t got = 0;
                    if (stream.stream->DoRead(chunk.data(), chunk.size(), got) != RE::BSResource::ErrorCode::kNone || got == 0) break;
                    file.insert(file.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
                }
            }
        }
        return file;
    }

    int SlotOfPlaceholder(const RE::NiSourceTexture* texture)
    {
        if (!texture) return -1;
        for (int i = 0; i < kSlots; ++i)
            if (g_built[i].placeholder.get() == texture) return i;
        return -1;
    }

    int SlotFor(const std::string& actorKey, const std::string& path)
    {
        const std::string key = actorKey + "|" + path;
        for (int i = 0; i < kSlots; ++i)
            if (g_built[i].used && g_built[i].key == key) return i;
        for (int i = 0; i < kSlots; ++i) {
            if (g_built[i].used) continue;
            auto& b = g_built[i];
            b.used = true;
            b.key = key;
            b.path = path;
            b.status = "waiting";
            b.lastWanted = std::chrono::steady_clock::now();
            logger::info("Slot {}: hair texture '{}' of '{}'", i, path, actorKey);
            return i;
        }
        return -1;
    }

    bool MakeTexture(const std::vector<HairTones::Mip>& mips, bool srgb, ID3D11Texture2D** texture, ID3D11ShaderResourceView** view)
    {
        auto* device = RE::BSGraphics::Renderer::GetDevice();
        if (!device || mips.empty()) return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.width = mips[0].w;
        desc.height = mips[0].h;
        desc.mipLevels = static_cast<std::uint32_t>(mips.size());
        desc.arraySize = 1;
        desc.format = srgb ? REX::W32::DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : REX::W32::DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.sampleDesc.count = 1;
        desc.usage = D3D11_USAGE_DEFAULT;
        desc.bindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<D3D11_SUBRESOURCE_DATA> init(mips.size());
        for (std::size_t i = 0; i < mips.size(); ++i) {
            init[i].sysMem = mips[i].rgba.data();
            init[i].sysMemPitch = mips[i].w * 4;
        }
        if (device->CreateTexture2D(&desc, init.data(), texture) < 0 || !*texture) return false;
        if (device->CreateShaderResourceView(*texture, nullptr, view) < 0 || !*view) {
            (*texture)->Release();
            *texture = nullptr;
            return false;
        }
        return true;
    }

    // Starts the placeholder load and the next job of each slot in use.
    void ServiceBuilt(std::chrono::steady_clock::time_point now)
    {
        for (int i = 0; i < kSlots; ++i) {
            auto& b = g_built[i];
            if (!b.used) continue;
            if (b.hasWanted) b.lastWanted = now;
            else if (!b.busy && now - b.lastWanted > 30s) {
                // no hair shape uses this texture any more (another hairstyle): the slot is free again; its placeholder stays loaded
                logger::info("Slot {}: free again ('{}' is not in use)", i, b.path);
                b.used = false;
                b.hasBuilt = false;
                b.failed = false;
                b.source.reset();
                b.path.clear();
                b.key.clear();
                continue;
            }
            if (b.failed) continue;
            if (!b.placeholder) {
                const std::string file = std::format("textures\\HairTones\\slot_{}.dds", i);
                RE::NiPointer<RE::NiTexture> tex;
                RE::BSShaderManager::GetTexture(file.c_str(), true, tex, false);
                auto* src = tex ? netimmerse_cast<RE::NiSourceTexture*>(tex.get()) : nullptr;
                if (!src) {
                    b.failed = true;
                    b.status = "the placeholder file is missing";
                    logger::error("Slot {}: could not load '{}'", i, file);
                    continue;
                }
                b.placeholder.reset(src);
                b.started = now;
            }
            auto* renderer = b.placeholder->rendererTexture;
            if (!renderer || !renderer->resourceView) {
                if (std::chrono::duration<double>(now - b.started).count() > kLoadTimeout) {
                    b.failed = true;
                    b.status = "the placeholder file did not load";
                    logger::error("Slot {}: the placeholder did not load in {} s (Data\\Textures\\HairTones\\slot_{}.dds missing?)", i, kLoadTimeout, i);
                }
                continue;
            }
            if (b.busy || !b.hasWanted || (b.hasBuilt && b.wanted == b.built)) continue;
            Job job;
            job.slot = i;
            job.path = b.path;
            job.params = b.wanted;
            job.maxSize = static_cast<std::uint32_t>(g_set.maxSize);
            if (!b.source)
                for (const auto& other : g_built)
                    if (other.used && other.source && other.path == b.path) b.source = other.source;  // another actor has the same hair: one decoded copy
            job.source = b.source;
            if (!job.source) {
                job.file = ReadGameFile(b.path);
                if (job.file.empty()) {
                    b.failed = true;
                    b.status = "the hair texture could not be read";
                    logger::error("Slot {}: '{}' could not be read", i, b.path);
                    continue;
                }
            }
            b.busy = true;
            {
                std::scoped_lock lock(g_jobMutex);
                g_jobs.push_back(std::move(job));
            }
            g_jobSignal.notify_one();
        }
    }

    // Takes finished jobs: creates the D3D texture and puts it into the slot's placeholder.
    void TakeResults(std::chrono::steady_clock::time_point now)
    {
        std::vector<Result> results;
        {
            std::scoped_lock lock(g_jobMutex);
            results.swap(g_results);
        }
        for (auto& r : results) {
            auto& b = g_built[r.slot];
            b.busy = false;
            if (r.mips.empty() || !r.source) {
                b.failed = true;
                b.status = r.error.empty() ? "the texture could not be made" : r.error;
                logger::error("Slot {} '{}': {}", r.slot, b.path, b.status);
                continue;
            }
            const bool first = !b.source;
            b.source = r.source;
            auto* renderer = b.placeholder ? b.placeholder->rendererTexture : nullptr;
            ID3D11Texture2D* texture = nullptr;
            ID3D11ShaderResourceView* view = nullptr;
            if (!renderer || !MakeTexture(r.mips, r.source->srgb, &texture, &view)) {
                b.failed = true;
                b.status = "the D3D texture could not be created";
                logger::error("Slot {} '{}': {}", r.slot, b.path, b.status);
                continue;
            }
            if (!b.texture) {
                b.fileTexture = renderer->texture;
                b.fileView = renderer->resourceView;
            } else {
                g_dead.push_back(Dead{ b.texture, b.view, now });
            }
            renderer->texture = texture;
            renderer->resourceView = view;
            b.texture = texture;
            b.view = view;
            b.built = r.params;
            b.tint = HairTones::TintFor(r.params);
            b.hasBuilt = true;
            b.status = std::format("{}x{}", r.mips[0].w, r.mips[0].h);
            if (first) logger::info("Slot {} '{}': {}; first texture made in {:.0f} ms, tint ({})", r.slot, b.path, r.source->info, r.ms, ColorText(b.tint));
        }
        std::erase_if(g_dead, [&](const Dead& d) {
            if (now - d.at < 2s) return false;
            if (d.view) d.view->Release();
            if (d.texture) d.texture->Release();
            return true;
        });
    }

    // ------------------------------------------------------------------ hair shapes of the player
    struct HairShape
    {
        RE::NiPointer<RE::BSGeometry> shape;
        std::string name, lowerName;
        bool notHair = false;  // not a part of the head or of a wig
        std::string path;  // game path of its own diffuse texture
        RE::NiPointer<RE::NiSourceTexture> ownDiffuse;
        RE::NiColor gameTint{ 1.0f, 1.0f, 1.0f };
        RE::NiColor setTint{ 1.0f, 1.0f, 1.0f };  // the tint this plugin wrote last
        bool tintSet = false;
        bool seen = false;  // found in the last scan
        int slot = -1;
        // shine: the shape's own values
        float ownPower = 1.0f, ownScale = 1.0f, ownRolloff = 0.0f, ownRimPower = 0.0f;
        RE::NiColor ownSpecular{ 1.0f, 1.0f, 1.0f };
        bool ownSoft = false, ownRim = false, ownBack = false;
        bool hasSlot2 = false, hasSlot7 = false;
        bool shineTouched = false;  // the Shine values are in the material
        int shineFlags = -1;        // the flag state written last (bit mask), -1 = none
        std::string actorKey;
        std::string status, loggedStatus;
    };
    std::vector<HairShape> g_shapes;
    std::chrono::steady_clock::time_point g_nextScan{};

    struct ShapeRow
    {
        std::string actorKey, name, lowerName, file, status;
        int mode = kFull;
        bool slot2 = false, slot7 = false, notHair = false;
    };
    std::vector<ShapeRow> g_rows;  // for the menu (under g_uiMutex)

    struct NearRow
    {
        std::string key, name;
        bool crosshair = false;
    };
    std::vector<NearRow> g_nearRows;  // NPCs near the player, nearest first (under g_uiMutex)

    RE::BSLightingShaderMaterialHairTint* HairMaterial(RE::BSGeometry* geometry)
    {
        auto* lighting = geometry ? geometry->lightingShaderProp_cast() : nullptr;
        auto* base = lighting ? static_cast<RE::BSLightingShaderMaterialBase*>(lighting->GetBaseMaterial()) : nullptr;
        if (!base || base->GetFeature() != RE::BSShaderMaterial::Feature::kHairTint) return nullptr;
        return static_cast<RE::BSLightingShaderMaterialHairTint*>(base);
    }

    bool Near(const RE::NiColor& a, const RE::NiColor& b) { return std::abs(a.red - b.red) < 1e-4f && std::abs(a.green - b.green) < 1e-4f && std::abs(a.blue - b.blue) < 1e-4f; }

    // The hair colour form of an actor (used when a new shape already carries this plugin's tint)
    bool ActorHairColor(RE::Actor* actor, RE::NiColor& out)
    {
        auto* base = actor ? actor->GetActorBase() : nullptr;
        auto* form = base && base->headRelatedData ? base->headRelatedData->hairColor : nullptr;
        if (!form) return false;
        out = RE::NiColor{ form->color.red / 255.0f, form->color.green / 255.0f, form->color.blue / 255.0f };
        return true;
    }

    // ------------------------------------------------------------------ actor keys
    std::string FormKey(RE::TESForm* form)
    {
        if (!form || form->IsDynamicForm()) return {};
        auto* file = form->GetFile(0);
        if (!file) return {};
        const RE::FormID local = form->GetFormID() & (file->IsLight() ? 0xFFFu : 0xFFFFFFu);
        return std::format("{}|{:06X}", file->GetFilename(), local);
    }

    std::string ActorKey(RE::Actor* actor)
    {
        if (!actor) return {};
        if (actor->IsPlayerRef()) return kPlayer;
        if (auto key = FormKey(actor->GetActorBase()); !key.empty()) return key;
        if (auto key = FormKey(actor); !key.empty()) return key;
        return std::format("temp|{:08X}", actor->GetFormID());
    }

    std::unordered_map<RE::FormID, std::string> g_keyForms;  // form id (base NPC or reference) -> look key
    std::set<std::string> g_resolvedKeys;

    // Finds the forms of the looks in this load order.
    void ResolveLooks()
    {
        std::set<std::string> keys;
        for (const auto& [key, look] : g_set.looks) keys.insert(key);
        if (keys == g_resolvedKeys) return;
        g_resolvedKeys = keys;
        g_keyForms.clear();
        auto* data = RE::TESDataHandler::GetSingleton();
        for (const auto& key : keys) {
            if (key == kPlayer) continue;
            const auto bar = key.find_last_of('|');
            if (bar == std::string::npos) continue;
            RE::FormID id = 0;
            try {
                const auto raw = static_cast<RE::FormID>(std::stoul(key.substr(bar + 1), nullptr, 16));
                id = key.starts_with("temp|") ? raw : data ? data->LookupFormID(raw, key.substr(0, bar)) : 0;
            } catch (...) {
            }
            if (id) g_keyForms[id] = key;
            else logger::warn("Look '{}': its form is not in this load order", key);
        }
    }

    std::string LookKeyFor(RE::Actor* actor)
    {
        if (actor->IsPlayerRef()) return kPlayer;
        if (auto* base = actor->GetActorBase())
            if (auto it = g_keyForms.find(base->GetFormID()); it != g_keyForms.end()) return it->second;
        if (auto it = g_keyForms.find(actor->GetFormID()); it != g_keyForms.end()) return it->second;
        return {};
    }

    void Restore(HairShape& h)
    {
        auto* m = h.shape && h.shape->parent ? HairMaterial(h.shape.get()) : nullptr;
        if (m) {
            if (SlotOfPlaceholder(m->diffuseTexture.get()) >= 0 && h.ownDiffuse) m->diffuseTexture = h.ownDiffuse;
            if (h.tintSet && Near(m->tintColor, h.setTint)) m->tintColor = h.gameTint;
        }
        h.tintSet = false;
        h.slot = -1;
    }

    // ------------------------------------------------------------------ shine (from Lustre's "Natural hair" card)
    void RestoreShine(HairShape& h)
    {
        if (!h.shineTouched) return;
        auto* lighting = h.shape && h.shape->parent ? h.shape->lightingShaderProp_cast() : nullptr;
        auto* m = lighting ? HairMaterial(h.shape.get()) : nullptr;
        if (m) {
            m->specularPower = h.ownPower;
            m->specularColorScale = h.ownScale;
            m->specularColor = h.ownSpecular;
            m->subSurfaceLightRolloff = h.ownRolloff;
            m->rimLightPower = h.ownRimPower;
            if (h.shineFlags >= 0) {
                lighting->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kSoftLighting, h.ownSoft);
                lighting->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kRimLighting, h.ownRim);
                lighting->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kBackLighting, h.ownBack);
                lighting->DoClearRenderPasses();
            }
        }
        h.shineTouched = false;
        h.shineFlags = -1;
    }

    // Every frame: the Shine values into the material (an SMP or a RaceMenu refresh may write the hair mod's values back).
    void ApplyShine(HairShape& h, const Shine& sh)
    {
        auto* lighting = h.shape->lightingShaderProp_cast();
        auto* m = lighting ? HairMaterial(h.shape.get()) : nullptr;
        if (!m) return;
        m->specularColorScale = h.ownScale * sh.strength;
        m->specularPower = std::max(1.0f, h.ownPower * sh.tight);
        const auto& tc = m->tintColor;
        const float hi = std::max({ tc.red, tc.green, tc.blue, 1e-3f });
        const RE::NiColor hair{ tc.red / hi, tc.green / hi, tc.blue / hi };
        const float k = sh.color;
        m->specularColor = RE::NiColor{ h.ownSpecular.red * (1 - k) + hair.red * k, h.ownSpecular.green * (1 - k) + hair.green * k, h.ownSpecular.blue * (1 - k) + hair.blue * k };
        const bool wrapOn = h.hasSlot2 && sh.wrap > 0.001f;
        const bool rimOn = h.hasSlot2 && sh.rim > 0.001f;
        const bool soft = h.ownSoft || wrapOn;
        const bool rim = h.ownRim || rimOn;
        const bool back = h.ownBack || (h.hasSlot7 && sh.back);
        m->subSurfaceLightRolloff = wrapOn ? std::max(h.ownRolloff, sh.wrap) : h.ownRolloff;
        m->rimLightPower = rimOn ? 1.0f + (1.0f - sh.rim) * 6.0f : h.ownRimPower;  // low power = a wide bright rim
        const int flags = (soft ? 1 : 0) | (rim ? 2 : 0) | (back ? 4 : 0);
        if (flags != h.shineFlags) {
            lighting->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kSoftLighting, soft);
            lighting->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kRimLighting, rim);
            lighting->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kBackLighting, back);
            lighting->DoClearRenderPasses();
            h.shineFlags = flags;
            logger::info("Shine '{}' of '{}': flags soft {} rim {} back {}", h.name, h.actorKey, soft, rim, back);
        }
        h.shineTouched = true;
    }

    void RestoreAll()
    {
        for (auto& h : g_shapes) {
            Restore(h);
            RestoreShine(h);
        }
    }

    // Clothing mods use the hair tint shader for transparent cloth. Hair = a shape of the head (hair, beard, brows), or a shape of a worn
    // item that has the hair slot (31) or the long hair slot (41) and not the body slot (32): a wig.
    bool IsHairOfActor(RE::Actor* actor, RE::BSGeometry* g, std::string& why)
    {
        auto* face = actor->GetFaceNodeSkinned();
        const auto& biped = actor->GetBiped(false);
        for (RE::NiAVObject* p = g; p; p = p->parent) {
            if (face && p == face) return true;
            if (!biped) continue;
            for (std::uint32_t i = 0; i < RE::BIPED_OBJECTS::kEditorTotal; ++i) {
                const auto& object = biped->objects[i];
                if (object.partClone.get() != p) continue;
                using Slot = RE::BGSBipedObjectForm::BipedObjectSlot;
                auto* armor = object.item ? object.item->As<RE::TESObjectARMO>() : nullptr;
                if (armor && (armor->HasPartOf(Slot::kHair) || armor->HasPartOf(Slot::kLongHair)) && !armor->HasPartOf(Slot::kBody)) return true;
                why = std::format("part of the worn item '{}' ({:08X}), which is not a wig", armor ? armor->GetName() : "?", object.item ? object.item->GetFormID() : 0);
                return false;
            }
        }
        why = "not a part of the head or of a wig";
        return false;
    }

    void ScanActor(RE::Actor* actor, const std::string& actorKey)
    {
        auto* root = actor->Get3D(false);
        if (!root) return;
        RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* g) {
            auto* m = HairMaterial(g);
            if (!m) return RE::BSVisit::BSVisitControl::kContinue;
            if (auto it = std::ranges::find_if(g_shapes, [&](const HairShape& h) { return h.shape.get() == g; }); it != g_shapes.end()) {
                it->seen = true;
                it->actorKey = actorKey;
                return RE::BSVisit::BSVisitControl::kContinue;
            }
            std::string why;
            const bool notHair = !IsHairOfActor(actor, g, why);
            if (notHair) {
                static std::unordered_set<std::string> skipped;
                const std::string shapeName = g->name.c_str() ? g->name.c_str() : "";
                if (skipped.insert(actorKey + "|" + shapeName).second)
                    logger::info("Shape '{}' of '{}' is not hair ({}): not changed unless a mode is selected for it", shapeName, actorKey, why);
            }
            HairShape h;
            h.seen = true;
            h.actorKey = actorKey;
            h.shape.reset(g);
            h.notHair = notHair;
            h.name = g->name.c_str() ? g->name.c_str() : "";
            h.lowerName = Lower(h.name);
            auto set = m->GetTextureSet();
            h.path = GamePath(set ? set->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr);
            h.gameTint = m->tintColor;
            const bool carriesOurs = SlotOfPlaceholder(m->diffuseTexture.get()) >= 0;  // a copy of a shape this plugin changed
            if (carriesOurs) {
                RE::NiPointer<RE::NiTexture> tex;
                if (!h.path.empty()) RE::BSShaderManager::GetTexture(h.path.c_str(), true, tex, false);
                h.ownDiffuse.reset(tex ? netimmerse_cast<RE::NiSourceTexture*>(tex.get()) : nullptr);
                h.setTint = m->tintColor;  // this plugin's tint, not the game's
                h.tintSet = true;
                ActorHairColor(actor, h.gameTint);
            } else {
                h.ownDiffuse = m->diffuseTexture;
            }
            h.hasSlot2 = m->rimSoftLightingTexture != nullptr;
            h.hasSlot7 = m->specularBackLightingTexture != nullptr;
            // The shape's own shine values. A material that already has this plugin's Shine values (shared with a known shape, or a copy of one)
            // takes the own values of that shape.
            const auto donor = std::ranges::find_if(g_shapes, [&](const HairShape& o) {
                if (!o.shineTouched) return false;
                if (o.shape && o.shape->parent && HairMaterial(o.shape.get()) == m) return true;
                return carriesOurs && o.actorKey == actorKey && o.name == h.name;
            });
            if (donor != g_shapes.end()) {
                h.ownPower = donor->ownPower;
                h.ownScale = donor->ownScale;
                h.ownSpecular = donor->ownSpecular;
                h.ownRolloff = donor->ownRolloff;
                h.ownRimPower = donor->ownRimPower;
                h.ownSoft = donor->ownSoft;
                h.ownRim = donor->ownRim;
                h.ownBack = donor->ownBack;
            } else if (auto* lighting = g->lightingShaderProp_cast()) {
                using F = RE::BSShaderProperty::EShaderPropertyFlag;
                h.ownPower = m->specularPower;
                h.ownScale = m->specularColorScale;
                h.ownSpecular = m->specularColor;
                h.ownRolloff = m->subSurfaceLightRolloff;
                h.ownRimPower = m->rimLightPower;
                h.ownSoft = lighting->flags.any(F::kSoftLighting);
                h.ownRim = lighting->flags.any(F::kRimLighting);
                h.ownBack = lighting->flags.any(F::kBackLighting);
            }
            static std::unordered_set<std::string> logged;
            if (logged.insert(actorKey + "|" + h.name + "|" + h.path).second)
                logger::info("Hair shape '{}' of '{}': texture '{}', game tint ({:.3f},{:.3f},{:.3f}), default mode '{}'{}; shine power {:.1f} scale {:.2f} soft {} rim {} back {} slot2 {} slot7 {}{}", h.name,
                    actorKey, h.path, h.gameTint.red, h.gameTint.green, h.gameTint.blue, kModeKey[DefaultMode(h.lowerName, h.notHair)], carriesOurs ? " (arrived with a Hair Tones texture)" : "", h.ownPower, h.ownScale,
                    h.ownSoft, h.ownRim, h.ownBack, h.hasSlot2, h.hasSlot7, donor != g_shapes.end() ? " (own values from a known shape)" : "");
            g_shapes.push_back(std::move(h));
            return RE::BSVisit::BSVisitControl::kContinue;
        });
    }

    // Once a second: the hair shapes of the player and of each loaded NPC that has a look; the list of NPCs near the player for the menu.
    void Scan()
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        for (auto& h : g_shapes) h.seen = false;
        ScanActor(player, kPlayer);

        RE::NiPointer<RE::Actor> aimed;
        if (auto* pick = RE::CrosshairPickData::GetSingleton())
            if (auto ref = pick->GetActiveTarget().get()) aimed.reset(ref->As<RE::Actor>());

        std::vector<std::pair<float, RE::NiPointer<RE::Actor>>> nearby;
        if (auto* lists = RE::ProcessLists::GetSingleton()) {
            const auto origin = player->GetPosition();
            for (auto& handle : lists->highActorHandles) {
                auto actor = handle.get();
                if (!actor || actor->IsPlayerRef() || !actor->Is3DLoaded()) continue;
                if (const auto key = LookKeyFor(actor.get()); !key.empty() && g_set.looks.contains(key)) ScanActor(actor.get(), key);
                if (actor->GetActorBase()) nearby.emplace_back(actor.get() == aimed.get() ? -1.0f : origin.GetSquaredDistance(actor->GetPosition()), actor);
            }
        }
        // shapes of an actor that left, or whose look was removed: the hair mod's values go back
        std::erase_if(g_shapes, [](HairShape& h) {
            if (h.seen && h.shape && h.shape->parent) return false;
            Restore(h);
            RestoreShine(h);
            return true;
        });

        std::ranges::sort(nearby, [](const auto& a, const auto& b) { return a.first < b.first; });
        if (nearby.size() > 12) nearby.resize(12);
        std::vector<NearRow> rows;
        for (auto& [dist, actor] : nearby) {
            NearRow r;
            r.key = ActorKey(actor.get());
            const char* name = actor->GetDisplayFullName();
            r.name = name && *name ? name : r.key;
            r.crosshair = dist < 0.0f;
            if (std::ranges::none_of(rows, [&](const NearRow& o) { return o.key == r.key; })) rows.push_back(std::move(r));
        }
        std::scoped_lock lock(g_uiMutex);
        g_nearRows = std::move(rows);
    }

    struct Group;
    void ApplyGroup(Group& g);

    // The engine gives shapes with equal material values one shared material object (a hairstyle's main shape and its hairline shape, mostly).
    // Such shapes are one group: the first shape leads, the strongest mode of the group counts, and the others copy the leader's state.
    struct Group
    {
        RE::BSLightingShaderMaterialHairTint* material;
        HairShape* lead;
        const Look* look;
        int mode;
        int size;
    };

    void ApplyShapes()
    {
        for (auto& b : g_built) b.hasWanted = false;
        std::vector<Group> groups;
        for (auto& h : g_shapes) {
            auto* m = h.shape && h.shape->parent ? HairMaterial(h.shape.get()) : nullptr;
            if (!m) continue;
            const auto found = g_set.looks.find(h.actorKey);
            const Look* look = found != g_set.looks.end() && found->second.on ? &found->second : nullptr;
            const int mode = look ? ModeOf(*look, h.lowerName, h.notHair) : kOff;
            if (auto it = std::ranges::find_if(groups, [&](const Group& g) { return g.material == m; }); it != groups.end()) {
                ++it->size;
                if (mode < it->mode) {  // kFull < kRootOnly < kOff
                    it->mode = mode;
                    it->look = look;
                }
            } else {
                groups.push_back(Group{ m, &h, look, mode, 1 });
            }
        }
        for (auto& g : groups) {
            ApplyGroup(g);
            auto& lead = *g.lead;
            if (lead.status != lead.loggedStatus) {
                lead.loggedStatus = lead.status;
                logger::info("'{}' of '{}'{}: {}", lead.name, lead.actorKey, g.size > 1 ? std::format(" (+{} shapes with the same material)", g.size - 1) : std::string(), lead.status);
            }
            if (g.size == 1) continue;
            for (auto& h : g_shapes) {
                if (&h == g.lead || !h.shape || !h.shape->parent || HairMaterial(h.shape.get()) != g.material) continue;
                h.path = lead.path;
                h.ownDiffuse = lead.ownDiffuse;
                h.gameTint = lead.gameTint;
                h.setTint = lead.setTint;
                h.tintSet = lead.tintSet;
                h.slot = lead.slot;
                h.status = lead.status;
                h.loggedStatus = lead.status;
            }
        }

        // Shine: a material gets it when one of its shapes wants it (a shape with the mode "not changed", eyebrows by default, does not).
        std::vector<std::pair<RE::BSLightingShaderMaterialHairTint*, const Shine*>> shiny;
        for (auto& h : g_shapes) {
            auto* m = h.shape && h.shape->parent ? HairMaterial(h.shape.get()) : nullptr;
            const auto found = g_set.looks.find(h.actorKey);
            if (!m || found == g_set.looks.end() || !found->second.shine.on || ModeOf(found->second, h.lowerName, h.notHair) == kOff) continue;
            if (std::ranges::none_of(shiny, [&](const auto& e) { return e.first == m; })) shiny.emplace_back(m, &found->second.shine);
        }
        for (auto& h : g_shapes) {
            auto* m = h.shape && h.shape->parent ? HairMaterial(h.shape.get()) : nullptr;
            if (!m) continue;
            if (auto it = std::ranges::find_if(shiny, [&](const auto& e) { return e.first == m; }); it != shiny.end()) ApplyShine(h, *it->second);
            else RestoreShine(h);
        }
    }

    void ApplyGroup(Group& g)
    {
        {
            auto& h = *g.lead;
            auto* m = g.material;
            const Look* look = g.look;
            const int mode = g.mode;
            // the game (RaceMenu, a load) wrote a hair colour: that is the new game colour
            if (!h.tintSet || !Near(m->tintColor, h.setTint)) h.gameTint = m->tintColor;
            // something gave the shape another texture: that is its own texture now
            if (auto* live = m->diffuseTexture.get(); live && live != h.ownDiffuse.get() && SlotOfPlaceholder(live) < 0) {
                h.ownDiffuse = m->diffuseTexture;
                auto set = m->GetTextureSet();
                h.path = GamePath(set ? set->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr);
            }
            if (mode == kOff) {
                Restore(h);
                h.status = look ? "not changed" : "off";
                return;
            }
            const RE::NiColor root = look->rootFromGame ? h.gameTint : RE::NiColor{ look->p.root.r, look->p.root.g, look->p.root.b };
            int slot = mode == kFull && !h.path.empty() && h.ownDiffuse ? SlotFor(h.actorKey, h.path) : -1;
            if (slot >= 0) {
                auto& b = g_built[slot];
                Params want = look->p;
                want.root = Rgb{ root.red, root.green, root.blue };
                b.wanted = want;
                b.hasWanted = true;
                if (b.failed) {
                    h.status = b.status;
                    slot = -1;
                } else if (!b.hasBuilt) {
                    h.status = "making the texture";
                    h.slot = slot;
                    return;  // the shape keeps its own look until the first texture is ready
                }
            } else if (mode == kFull) {
                h.status = h.path.empty() || !h.ownDiffuse ? "no diffuse texture" : "no free slot (root colour only)";
            }
            if (slot >= 0) {
                auto& b = g_built[slot];
                if (m->diffuseTexture.get() != b.placeholder.get()) m->diffuseTexture = b.placeholder;
                h.setTint = RE::NiColor{ b.tint.r, b.tint.g, b.tint.b };
                h.status = std::format("fade + streaks, slot {} ({})", slot, b.status);
            } else {
                if (SlotOfPlaceholder(m->diffuseTexture.get()) >= 0 && h.ownDiffuse) m->diffuseTexture = h.ownDiffuse;
                h.setTint = root;
                if (mode == kRootOnly) h.status = "root colour only";
            }
            h.slot = slot;
            m->tintColor = h.setTint;
            h.tintSet = true;
        }
    }

    // ------------------------------------------------------------------ F1 menu (SKSE Menu Framework)
    // The page runs on the menu framework's thread. It edits its own copy of the settings; each change goes to the main thread (g_pending),
    // which applies it at the next frame.
    Settings g_published;
    Settings g_pending;
    bool g_hasPending = false;
    std::atomic<bool> g_uiResync = true;
    std::atomic<bool> g_requestSave = false;
    std::atomic<bool> g_requestReload = false;
    std::string g_menuStatus;

    void Publish()
    {
        std::scoped_lock lock(g_uiMutex);
        g_published = g_set;
        g_uiResync = true;
    }

    void PublishRows()
    {
        std::vector<ShapeRow> rows;
        for (const auto& h : g_shapes) {
            ShapeRow r;
            r.actorKey = h.actorKey;
            r.name = h.name;
            r.lowerName = h.lowerName;
            const auto cut = h.path.find_last_of('\\');
            r.file = cut == std::string::npos ? h.path : h.path.substr(cut + 1);
            r.status = h.status;
            r.slot2 = h.hasSlot2;
            r.slot7 = h.hasSlot7;
            const auto found = g_set.looks.find(h.actorKey);
            r.notHair = h.notHair;
            r.mode = found != g_set.looks.end() ? ModeOf(found->second, h.lowerName, h.notHair) : DefaultMode(h.lowerName, h.notHair);
            if (std::ranges::none_of(rows, [&](const ShapeRow& o) { return o.actorKey == r.actorKey && o.lowerName == r.lowerName; })) rows.push_back(std::move(r));
        }
        std::scoped_lock lock(g_uiMutex);
        g_rows = std::move(rows);
    }

    void ApplyMenuRequests()
    {
        {
            std::scoped_lock lock(g_uiMutex);
            if (g_hasPending) {
                for (const auto& [key, look] : g_pending.looks) {
                    const auto old = g_set.looks.find(key);
                    if (old == g_set.looks.end()) logger::info("Menu: new look '{}' ({}), on {}", key, look.name, look.on);
                    else if (old->second.on != look.on) logger::info("Menu: look '{}' on {}", key, look.on);
                    else if (old->second.shine.on != look.shine.on) logger::info("Menu: look '{}' shine on {}", key, look.shine.on);
                    else if (old->second.shapeMode != look.shapeMode) logger::info("Menu: look '{}': a shape mode changed ({} rules)", key, look.shapeMode.size());
                }
                for (const auto& [key, look] : g_set.looks)
                    if (!g_pending.looks.contains(key)) logger::info("Menu: look '{}' removed", key);
                g_set = g_pending;
                Clamp(g_set);
                g_hasPending = false;
            }
        }
        ResolveLooks();
        if (g_requestReload.exchange(false)) {
            LoadSettings();
            ResolveLooks();
            Publish();
            std::scoped_lock lock(g_uiMutex);
            g_menuStatus = "Settings read again from HairTones.ini.";
        }
        if (g_requestSave.exchange(false)) {
            const bool ok = SaveSettings(g_set);
            std::scoped_lock lock(g_uiMutex);
            g_menuStatus = ok ? "Saved to HairTones.ini." : "Could not save (see HairTones.log).";
        }
    }

    namespace Gui
    {
        struct Vec2
        {
            float x, y;
        };
        using FCheckbox = bool (*)(const char*, bool*);
        using FSliderFloat = bool (*)(const char*, float*, float, float, const char*, int);
        using FSliderInt = bool (*)(const char*, int*, int, int, const char*, int);
        using FColorEdit3 = bool (*)(const char*, float*, int);
        using FButton = bool (*)(const char*, Vec2);
        using FTextUnformatted = void (*)(const char*, const char*);
        using FTextVar = void (*)(const char*, ...);
        using FSameLine = void (*)(float, float);
        using FText1 = void (*)(const char*);
        using FInt = void (*)(int);
        using FVoid = void (*)();
        using FAddSectionItem = void (*)(const char*, void(__stdcall*)());
        using FInputText = bool (*)(const char*, char*, std::size_t, int, void*, void*);

        FCheckbox Checkbox;
        FSliderFloat SliderFloat;
        FSliderInt SliderInt;
        FColorEdit3 ColorEdit3;
        FButton Button;
        FTextUnformatted TextUnformatted;
        FTextVar TextDisabled;
        FSameLine SameLine;
        FText1 SeparatorText;
        FInt PushID;
        FVoid PopID;
        FInputText InputText;  // optional: without it a preset gets a number as its name

        template <class T>
        bool Bind(HMODULE module, T& out, const char* name)
        {
            out = reinterpret_cast<T>(GetProcAddress(module, name));
            if (!out) logger::warn("Menu: SKSEMenuFramework has no '{}'", name);
            return out != nullptr;
        }
    }

    void __stdcall RenderPage()
    {
        static Settings ui;
        static std::vector<ShapeRow> rows;
        static std::vector<NearRow> nearRows;
        static std::string status;
        static std::string selected = kPlayer;
        {
            std::scoped_lock lock(g_uiMutex);
            if (g_uiResync.exchange(false)) ui = g_published;
            rows = g_rows;
            nearRows = g_nearRows;
            status = g_menuStatus;
        }
        bool changed = false;
        if (selected != kPlayer && !ui.looks.contains(selected)) selected = kPlayer;

        if (Gui::Button("Save", Gui::Vec2{ 0, 0 })) g_requestSave = true;
        Gui::SameLine(0.0f, -1.0f);
        if (Gui::Button("Read the file again", Gui::Vec2{ 0, 0 })) g_requestReload = true;
        if (!status.empty()) Gui::TextDisabled("%s", status.c_str());

        Gui::SeparatorText("Actor");
        int id = 1000;
        {
            Gui::PushID(++id);
            if (Gui::Button(selected == kPlayer ? "> Player" : "Player", Gui::Vec2{ 0, 0 })) selected = kPlayer;
            Gui::PopID();
            for (const auto& [key, look] : ui.looks) {
                if (key == kPlayer) continue;
                Gui::SameLine(0.0f, -1.0f);
                Gui::PushID(++id);
                const std::string label = std::format("{}{}{}", selected == key ? "> " : "", look.name.empty() ? key : look.name, look.on ? "" : " (off)");
                if (Gui::Button(label.c_str(), Gui::Vec2{ 0, 0 })) selected = key;
                Gui::PopID();
            }
            bool any = false;
            for (const auto& r : nearRows) {
                if (ui.looks.contains(r.key)) continue;
                if (!any) Gui::TextDisabled("%s", "NPCs near you (press one to give it a look):");
                else Gui::SameLine(0.0f, -1.0f);
                any = true;
                Gui::PushID(++id);
                if (Gui::Button(std::format("+ {}{}", r.name, r.crosshair ? " (crosshair)" : "").c_str(), Gui::Vec2{ 0, 0 })) {
                    Look fresh;
                    fresh.name = r.name;
                    fresh.on = true;
                    ui.looks[r.key] = fresh;
                    selected = r.key;
                    changed = true;
                }
                Gui::PopID();
            }
        }
        Look& look = ui.looks[selected];
        auto& p = look.p;
        if (selected != kPlayer) {
            if (Gui::Button("Copy the look of the player", Gui::Vec2{ 0, 0 })) {
                const std::string name = look.name;
                look = ui.looks[kPlayer];
                look.name = name;
                look.shapeMode.clear();
                changed = true;
            }
            Gui::SameLine(0.0f, -1.0f);
            if (Gui::Button("Remove this NPC", Gui::Vec2{ 0, 0 })) {
                ui.looks.erase(selected);
                selected = kPlayer;
                std::scoped_lock lock(g_uiMutex);
                g_pending = ui;
                g_hasPending = true;
                return;
            }
            if (selected.starts_with("temp|")) Gui::TextDisabled("%s", "The game made this NPC at run time: Save does not keep its look.");
        }
        bool presetApplied = false;
        {
            static Presets presets;
            static bool presetsLoaded = false;
            static char nameBuf[48] = "";
            static std::string current;       // the preset saved or used last
            static std::string presetStatus;
            if (!presetsLoaded) {
                presets = LoadPresets();
                presetsLoaded = true;
            }
            Gui::SeparatorText("Presets");
            if (presets.empty()) Gui::TextDisabled("%s", "No preset yet. Set the colours below, give them a name here, and press \"Save as preset\".");
            int pid = 2000;
            bool first = true;
            for (const auto& [name, preset] : presets) {
                if (!first) Gui::SameLine(0.0f, -1.0f);
                first = false;
                Gui::PushID(++pid);
                if (Gui::Button((current == name ? "> " + name : name).c_str(), Gui::Vec2{ 0, 0 })) {
                    ApplyPreset(look, preset);
                    current = name;
                    strncpy_s(nameBuf, name.c_str(), _TRUNCATE);
                    presetStatus = std::format("Preset '{}' is on this actor. Press Save to keep it.", name);
                    presetApplied = true;
                }
                Gui::PopID();
            }
            if (Gui::InputText) Gui::InputText("Preset name", nameBuf, sizeof(nameBuf), 0, nullptr, nullptr);
            if (Gui::Button("Save as preset", Gui::Vec2{ 0, 0 })) {
                std::string name = PresetName(nameBuf);
                if (name.empty() && !Gui::InputText) {
                    for (int n = 1; n < 1000 && (name.empty() || presets.contains(name)); ++n) name = std::format("Preset {}", n);
                }
                if (name.empty()) presetStatus = "Type a name for the preset first.";
                else {
                    const bool replaced = presets.contains(name);
                    Look copy = look;
                    copy.shapeMode.clear();
                    copy.name.clear();
                    presets[name] = copy;
                    current = name;
                    const bool ok = SavePresets(presets);
                    presetStatus = !ok ? "Could not save the preset (see HairTones.log)." : std::format("Preset '{}' {}.", name, replaced ? "replaced" : "saved");
                    logger::info("Presets: '{}' {} ({} presets)", name, replaced ? "replaced" : "saved", presets.size());
                }
            }
            if (!current.empty() && presets.contains(current)) {
                Gui::SameLine(0.0f, -1.0f);
                if (Gui::Button(std::format("Delete preset '{}'###delpreset", current).c_str(), Gui::Vec2{ 0, 0 })) {
                    presets.erase(current);
                    const bool ok = SavePresets(presets);
                    presetStatus = !ok ? "Could not save the presets (see HairTones.log)." : std::format("Preset '{}' deleted.", current);
                    logger::info("Presets: '{}' deleted ({} presets)", current, presets.size());
                    current.clear();
                }
            }
            if (!presetStatus.empty()) Gui::TextDisabled("%s", presetStatus.c_str());
        }
        changed |= presetApplied;

        const bool onToggled = Gui::Checkbox("Hair Tones on for this actor", &look.on);
        changed |= onToggled;
        if (!look.on) {
            Gui::SameLine(0.0f, 12.0f);
            Gui::TextDisabled("%s", "OFF: tick the box, or change a value below.");
        }

        Gui::SeparatorText("Fade (root to tip)");
        changed |= Gui::Checkbox("Root colour = the hair colour of the game", &look.rootFromGame);
        if (!look.rootFromGame) changed |= Gui::ColorEdit3("Root colour", &p.root.r, 0);
        changed |= Gui::Checkbox("Middle colour", &p.midOn);
        if (p.midOn) changed |= Gui::ColorEdit3("Middle", &p.mid.r, 0);
        changed |= Gui::ColorEdit3("Tip colour", &p.tip.r, 0);
        changed |= Gui::SliderFloat("Fade starts at", &p.fadeStart, 0.0f, 1.0f, "%.2f", 0);
        changed |= Gui::SliderFloat("Fade ends at", &p.fadeEnd, 0.0f, 1.0f, "%.2f", 0);
        if (Gui::Button(std::format("Hair roots in the texture: {}###dir", kDirText[std::clamp(p.direction, 0, 3)]).c_str(), Gui::Vec2{ 0, 0 })) {
            p.direction = (p.direction + 1) % 4;
            changed = true;
        }
        Gui::TextDisabled("%s", "If the fade runs the wrong way on your hairstyle, press the button.");
        changed |= Gui::Checkbox("Fade inside each strand group of the texture", &p.perGroup);

        Gui::SeparatorText("Streaks");
        changed |= Gui::Checkbox("Streaks on", &p.streaksOn);
        if (p.streaksOn) {
            changed |= Gui::ColorEdit3("Streak colour", &p.streak.r, 0);
            changed |= Gui::SliderFloat("Amount", &p.streakAmount, 0.0f, 1.0f, "%.2f", 0);
            changed |= Gui::SliderInt("Bands across the texture", &p.streakCount, 2, 128, "%d", 0);
            changed |= Gui::SliderFloat("Strength", &p.streakStrength, 0.0f, 1.0f, "%.2f", 0);
            changed |= Gui::SliderFloat("Edge softness", &p.streakSoft, 0.0f, 1.0f, "%.2f", 0);
            changed |= Gui::SliderFloat("Streaks start at", &p.streakStart, 0.0f, 1.0f, "%.2f", 0);
            changed |= Gui::SliderInt("Pattern", &p.seed, 0, 999, "%d", 0);
        }

        bool shineChanged = false;
        Gui::SeparatorText("Shine");
        {
            auto& sh = look.shine;
            bool slot2 = false, slot7 = false, anyShape = false;
            for (const auto& r : rows) {
                if (r.actorKey != selected || r.mode == kOff) continue;
                anyShape = true;
                slot2 |= r.slot2;
                slot7 |= r.slot7;
            }
            shineChanged |= Gui::Checkbox("Shine on", &sh.on);
            if (sh.on) {
                shineChanged |= Gui::SliderFloat("Shine strength (x)", &sh.strength, 0.0f, 4.0f, "%.2f", 0);
                shineChanged |= Gui::SliderFloat("Shine tightness (x)", &sh.tight, 0.1f, 5.0f, "%.2f", 0);
                shineChanged |= Gui::SliderFloat("Shine in hair colour", &sh.color, 0.0f, 1.0f, "%.2f", 0);
                if (slot2 || !anyShape) {
                    shineChanged |= Gui::SliderFloat("Light wrap (soft)", &sh.wrap, 0.0f, 1.0f, "%.2f", 0);
                    shineChanged |= Gui::SliderFloat("Edge light (rim)", &sh.rim, 0.0f, 1.0f, "%.2f", 0);
                } else {
                    Gui::TextDisabled("%s", "Light wrap and edge light: this hair has no rim/soft texture (slot 2).");
                }
                if (slot7 || !anyShape) shineChanged |= Gui::Checkbox("Back light (sun behind the head)", &sh.back);
                else Gui::TextDisabled("%s", "Back light: this hair has no back-light texture (slot 7).");
                Gui::TextDisabled("%s", "1.00 = as the hair mod made it. The shine works with the colours on or off.");
            }
        }

        Gui::SeparatorText("Hair shapes of this actor");
        if (std::ranges::none_of(rows, [&](const ShapeRow& r) { return r.actorKey == selected; })) Gui::TextDisabled("%s", "No hair shape found (the actor is not loaded, or has no hair).");
        id = 0;
        for (const auto& r : rows) {
            if (r.actorKey != selected) continue;
            Gui::PushID(++id);
            if (Gui::Button(std::format("{}###mode", kModeText[std::clamp(r.mode, 0, 2)]).c_str(), Gui::Vec2{ 150, 0 })) {
                const int next = (r.mode + 1) % 3;
                if (next == DefaultMode(r.lowerName, r.notHair)) look.shapeMode.erase(r.lowerName);
                else look.shapeMode[r.lowerName] = next;
                changed = true;
            }
            Gui::SameLine(0.0f, -1.0f);
            Gui::TextUnformatted(std::format("{}  ({}){}", r.name, r.file, r.notHair ? "  [not hair: clothing?]" : "").c_str(), nullptr);
            Gui::SameLine(0.0f, 12.0f);
            Gui::TextDisabled("%s", r.status.c_str());
            Gui::PopID();
        }
        Gui::TextDisabled("%s", "Press a mode button to change what a shape gets. Changes show at once. Press Save to keep them.");
        Gui::TextDisabled("%s", "[not hair] = a shape that is not on the head or in a wig slot. For a wig, select Fade + streaks. For clothing, keep Not changed.");

        if (changed && !onToggled && !look.on) look.on = true;  // a changed colour value shows at once (a Shine value does not turn the colours on)
        if (changed || shineChanged) {
            std::scoped_lock lock(g_uiMutex);
            g_pending = ui;
            g_hasPending = true;
        }
    }

    void InstallMenu()
    {
        HMODULE module = GetModuleHandleW(L"SKSEMenuFramework.dll");
        if (!module) {
            logger::info("Menu: SKSE Menu Framework is not loaded; no F1 page (HairTones.ini still works)");
            return;
        }
        Gui::FAddSectionItem add = nullptr;
        bool ok = Gui::Bind(module, add, "AddSectionItem");
        ok &= Gui::Bind(module, Gui::Checkbox, "igCheckbox");
        ok &= Gui::Bind(module, Gui::SliderFloat, "igSliderFloat");
        ok &= Gui::Bind(module, Gui::SliderInt, "igSliderInt");
        ok &= Gui::Bind(module, Gui::ColorEdit3, "igColorEdit3");
        ok &= Gui::Bind(module, Gui::Button, "igButton");
        ok &= Gui::Bind(module, Gui::TextUnformatted, "igTextUnformatted");
        ok &= Gui::Bind(module, Gui::TextDisabled, "igTextDisabled");
        ok &= Gui::Bind(module, Gui::SameLine, "igSameLine");
        ok &= Gui::Bind(module, Gui::SeparatorText, "igSeparatorText");
        ok &= Gui::Bind(module, Gui::PushID, "igPushID_Int");
        ok &= Gui::Bind(module, Gui::PopID, "igPopID");
        Gui::Bind(module, Gui::InputText, "igInputText");
        if (!ok) {
            logger::warn("Menu: a function is missing; no F1 page");
            return;
        }
        Publish();
        add("Hair Tones/Colours", RenderPage);
        logger::info("Menu: page 'Hair Tones/Colours' added to SKSE Menu Framework (F1)");
    }

    // ------------------------------------------------------------------ per frame (main thread)
    void OnFrame()
    {
        const auto now = std::chrono::steady_clock::now();
        ApplyMenuRequests();
        TakeResults(now);
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Is3DLoaded() || !player->Get3D(false)) {
            g_shapes.clear();
            return;
        }
        if (now >= g_nextScan) {
            g_nextScan = now + 1s;
            Scan();
            PublishRows();
        }
        ApplyShapes();
        ServiceBuilt(now);
    }

    struct MainUpdateHook
    {
        static void thunk()
        {
            func();
            OnFrame();
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    void Install()
    {
        LoadSettings();
        ResolveLooks();
        std::thread(WorkerLoop).detach();
        REL::Relocation<std::uintptr_t> update{ REL::RelocationID(35565, 36564) };
        // The call moved in the AE function from game version 1.7.99.
        std::ptrdiff_t offset = REL::VariantOffset(0x748, 0xC26, 0x7EE).offset();
        if (REL::Module::IsAE() && REL::Module::get().version() >= SKSE::RUNTIME_SSE_1_7_99)
            offset = 0xC38;
        const std::uintptr_t target = update.address() + offset;
        const auto opcode = *reinterpret_cast<const std::uint8_t*>(target);
        if (opcode != 0xE8) {
            logger::error("Main update hook NOT installed: byte {:02X} at offset {:X} is not a call (game {})",
                opcode, offset, REL::Module::get().version().string());
            return;
        }
        MainUpdateHook::func = SKSE::GetTrampoline().write_call<5>(target, MainUpdateHook::thunk);
        logger::info("Main update hook installed at offset {:X}", offset);
    }

    void OnMessage(SKSE::MessagingInterface::Message* message)
    {
        switch (message->type) {
        case SKSE::MessagingInterface::kDataLoaded:
            Install();
            InstallMenu();
            break;
        case SKSE::MessagingInterface::kPreLoadGame:
            RestoreAll();
            g_shapes.clear();
            break;
        default:
            break;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    SKSE::AllocTrampoline(64);
    logger::info("Hair Tones {} loading (game {})", HAIRTONES_VERSION, REL::Module::get().version().string("."));
    if (!SKSE::GetMessagingInterface()->RegisterListener(OnMessage)) {
        logger::error("Could not register for SKSE messages");
        return false;
    }
    return true;
}
