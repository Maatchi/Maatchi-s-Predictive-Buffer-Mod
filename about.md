# Maatchi's Predictive Buffer

Predictive input buffer for Geometry Dash, built to work on **Android**.

When you press (or release, in wave / robot), the mod quietly simulates a hidden
copy of your player a short way into the future. If the press would get you killed
but pressing a few ticks later would not, it holds your input for exactly that long.

## Settings
- **Buffer (frames)** - 1 to 10 frames (60 FPS frames, 4 physics ticks each) of maximum delay.
- **Wave buffer (frames)** - the same limit while a wave is active.
- **Enabled** - master switch. All settings apply instantly, mid-level.

## Notes
- Ships are never buffered; platformer secondary-player input is left alone.
- Bigger buffers simulate more ticks per press. If you notice hitches on an older phone, lower it.

Based on the behaviour of the original *Predictive Input Buffer* by lilWC (Windows).
