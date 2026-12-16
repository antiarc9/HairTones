# Hair Tones

SKSE plugin for Skyrim SE: multi colour hair for the player and NPCs. Root-to-tip fade and streaks, set in game. No hair files are changed.

Hair Tones is an SKSE plugin for Skyrim SE 1.5.97 that gives hair more than one colour. The game gives each hair shape one tint colour; Hair Tones makes a new diffuse texture for each hair texture of an actor at run time: the hair mod's own texture times a colour that changes along the strands (a fade from the root to the tip) and across them (streaks). The player and each NPC you pick get their own look. Everything is set live in the SKSE Menu Framework (F1) and saved to an INI. No ESP, no mesh or texture edits: actors without a look keep the hair of the hair mod.

## Features

- Fade: root colour to tip colour, with an optional middle colour, and a start and an end along the strand
- The root can keep the hair colour of the game (RaceMenu, or the NPC's own colour)
- Streaks: bands of a second colour along the strands, with amount, width, strength, edge softness and pattern
- The fade runs inside each strand group of the hair texture, so it works with hair textures that hold many strand groups
- A look for each actor: the player, and NPCs picked from a list of the NPCs near you (the NPC in the crosshair comes first)
- A mode for each hair shape: fade + streaks, root colour only, or not changed (eyebrows, hairlines and beards have fitting defaults)
- Shine: strength, tightness and colour of the hair shine, light wrap, edge light and back light (the natural hair settings of Lustre), for each actor
- Presets: a look saved with a name (`HairTones_presets.ini`), put on any actor from the menu
- F1 menu: changes show at once, save to INI
- Built on CommonLibSSE-NG; DDS decoding with DirectXTex (BC7 included)

## Requirements

- SKSE64
- Address Library for SKSE Plugins
- SKSE Menu Framework (for the F1 page; without it only the INI works)

## Files

- `plugin/`: the SKSE plugin (CMake + vcpkg, `scripts\build_plugin.cmd`), `plugin/tools/compose_test.cpp` = offline preview of the colour code on a hair DDS
- `mod/`: the mod as shipped (`SKSE\Plugins\HairTones.ini`, placeholder textures in `Textures\HairTones`; the build puts `HairTones.dll` next to the INI)
- `docs/design.md`: how it works, the settings and the limits

## Limits

- The fade follows the layout of the hair texture, not the shape of the head.
- An NPC gets its look only while it is loaded near the player.
- 32 texture slots; each hair texture of each actor with a look uses one.
