# Hair Tones

An SKSE plugin that gives the hair of the player and of chosen NPCs more than one colour: a fade from the root to the tip, and streaks.
No hair file changes. Actors without a look keep the hair of the hair mod.

## How it works

The game gives each hair shape one tint colour. The hair shader multiplies the hair texture by that colour.

Each actor with a look gets its own texture. Hair Tones makes a new texture for each hair texture of such an actor:

1. It reads the diffuse texture of the hair mod (loose file or BSA), with all its mip levels.
2. It finds the strand groups of the texture. A strand group is one connected area of the alpha channel.
3. It multiplies each pixel by a colour. The colour depends on the place along the strand group (fade) and across the texture (streaks).
4. It divides the result by the brightest colour in use and gives that colour to the material as the tint. Dark colours keep full precision.
5. It creates a D3D texture and puts it into a placeholder texture (`Textures\HairTones\slot_N.dds`, 32 slots).
6. It puts the placeholder into the hair material in each frame.

A worker thread does steps 1 to 4. The main thread does steps 5 and 6.

## Actors

The F1 page has a row of actor buttons. **Player** is always there.

- The page lists the 12 NPCs nearest to the player. The NPC in the crosshair is first.
- Press **+ name** to give an NPC a look. The NPC then has its own button.
- **Copy the look of the player** copies all values of the player to the NPC.
- **Remove this NPC** deletes the look. The hair of the NPC goes back to the hair mod's values.

The INI file keeps the look of an NPC in a section `[Actor <plugin file>|<form id>]`. The id is the base NPC, so all copies of that base NPC get the look.
An NPC that the game makes at run time (for example a guard) has no lasting id. Its look works until the game stops, and **Save** does not keep it.

## Settings

The F1 page **Hair Tones / Colours** (SKSE Menu Framework) changes the settings. **Save** writes `Data\SKSE\Plugins\HairTones.ini`.

| Control | INI key | Function |
|---|---|---|
| Hair Tones on for this actor | `On` | Starts or stops the effect for the actor. |
| Root colour = the hair colour of the game | `RootFromGame` | The root keeps the RaceMenu hair colour. |
| Root colour, Middle, Tip colour | `Root`, `Middle`, `MiddleOn`, `Tip` | The colours of the fade. |
| Fade starts at / ends at | `FadeStart`, `FadeEnd` | The part of the strand where the colour changes (0 = root, 1 = tip). |
| Hair roots in the texture | `RootAt` | The side of the texture that holds the roots: `top`, `bottom`, `left`, `right`. |
| Fade inside each strand group | `PerGroup` | Off: one fade over the full texture. |
| Streaks | `StreaksOn`, `Streak`, `StreakAmount`, `StreakCount`, `StreakStrength`, `StreakSoft`, `StreakStart`, `Seed` | Bands of a second colour along the strands. |
| Mode button of a hair shape | `Shape.<name>` | `full` = fade + streaks, `root` = root colour only, `off` = not changed. |

Default modes: eyebrows are `off`. Hairlines, scalps and beards are `root`. All other hair shapes are `full`.

## Shine

The section "Shine" of the F1 page changes the material of the hair shapes of the selected actor. It is the "Natural hair" card of Lustre, for each actor.

- **Shine on**: the values go into the hair materials every frame. Off puts the values of the hair mod back. The shine works with the colours on or off.
- **Shine strength (x)**: times the hair's own specular scale (1.00 = as the hair mod made it).
- **Shine tightness (x)**: times the hair's own specular power. Higher = a smaller, sharper highlight.
- **Shine in hair colour**: 0 = the hair's own shine colour (mostly white), 1 = the shine in the hair colour (the tint of the material).
- **Light wrap (soft)** and **Edge light (rim)**: only on hair that has a rim/soft texture (slot 2).
- **Back light**: only on hair that has a back-light texture (slot 7).
- A shape with the mode "Not changed" (eyebrows by default) gets no shine.
- Keys of a look in the INI: `ShineOn`, `Shine`, `ShineTight`, `ShineColor`, `ShineWrap`, `ShineRim`, `ShineBack`.
- The plugin reads the own values of a shape when it first finds the shape. A shape that shares its material with a known shape, or is a copy of one, takes the own values of that shape.
- Lustre's Hair card changes the same values on the player. Use only one of the two on the player.

## Presets

A preset is a look with a name. The F1 page has a section "Presets" above the on box.

- "Save as preset" saves the colours, the fade, the streaks and the shine of the selected actor under the name in the field "Preset name". An existing name is replaced.
- A press on a preset button puts the preset on the selected actor. The look goes on. Press Save to keep it.
- "Delete preset" removes the preset that was saved or used last.
- A preset does not hold the on state, the shape modes, or the settings of the hair texture (hair roots in the texture, fade inside each strand group). The actor keeps its own values for these.
- The presets are in `SKSE\Plugins\HairTones_presets.ini`, one `[Preset <name>]` section for each preset. The plugin makes the file. The install archive does not have this file, so an update does not replace it.
- Only the F1 page reads and writes the presets, on its own thread.

## Limits

- The fade follows the layout of the hair texture, not the shape of the head. A hairstyle with an unusual texture layout can show the fade in the wrong place.
- A texture that is one closed sheet (no strand groups) gets one fade over the full texture.
- An NPC gets the effect only while it is loaded near the player.
- The plugin has 32 slots. Each hair texture of each actor uses 1 slot (about 21 MB of GPU memory for a 2048 x 2048 texture). A hair shape without a free slot gets the root colour only.

## Build and test

- `scripts\build_plugin.cmd` builds `plugin\build\release\HairTones.dll`.
- `HairTonesTest.exe <in.dds> <out.ppm> [streaks] [middle] [whole] [root=bottom|left|right]` writes a preview of a hair texture without the game.
- `mod\` holds the files of the mod (DLL, INI, placeholder textures).
