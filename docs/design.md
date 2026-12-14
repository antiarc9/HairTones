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

## Limits

- The fade follows the layout of the hair texture, not the shape of the head. A hairstyle with an unusual texture layout can show the fade in the wrong place.
- A texture that is one closed sheet (no strand groups) gets one fade over the full texture.
- An NPC gets the effect only while it is loaded near the player.
- The plugin has 32 slots. Each hair texture of each actor uses 1 slot (about 21 MB of GPU memory for a 2048 x 2048 texture). A hair shape without a free slot gets the root colour only.

## Build and test

- `scripts\build_plugin.cmd` builds `plugin\build\release\HairTones.dll`.
- `HairTonesTest.exe <in.dds> <out.ppm> [streaks] [middle] [whole] [root=bottom|left|right]` writes a preview of a hair texture without the game.
- `mod\` holds the files of the mod (DLL, INI, placeholder textures).
