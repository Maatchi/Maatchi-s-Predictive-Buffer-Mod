# Maatchi's Predictive Buffer (Android-ready Geode project)

## Build it (no PC needed)
1. Make a free GitHub repo and upload everything in this folder (keep the hidden `.github` folder).
2. Open the repo's **Actions** tab, pick **Build Android**, press **Run workflow**.
3. When it finishes, download the **Build Output** artifact. Inside is `maatchi.predictivebuffer.geode`.

## Install
Copy the `.geode` file into the Geode mods folder on your phone, usually
`/storage/emulated/0/Android/media/com.geode.launcher/game/geode/mods/`, then restart GD.

## Settings (in-game: Geode > Mods > Maatchi's Predictive Buffer)
- Enabled
- Buffer (frames): 1-10
- Wave buffer (frames): 1-10
- Log saves (debug)

## Version targets
This is set up for **Geode 6.1.0 / GD 2.2091** (see `mod.json`).
If your Android GD / Geode launcher is the older 2.2081 / Geode 5.x, change `mod.json` to
`"geode": "5.11.2"` and `"android": "2.2081"`. The source has `#if` switches for the two
API differences I found (std vs gd vector, and PlayLayer::init arguments).
The `geode` value in `mod.json` is also what the workflow builds against.

## Not yet tested
Recreated from a disassembly of the Windows DLL and checked for syntax only. It has not
been built against the real SDK or run in GD. If the GitHub build prints errors, send them over.
