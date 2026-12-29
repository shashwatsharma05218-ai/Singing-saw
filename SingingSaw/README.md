# Singing Saw (VST3 + Standalone)

## Build
Needs CMake 3.22+, Git, internet (first run downloads JUCE) and a C++ compiler:
Windows: Visual Studio 2022 ("Desktop development with C++"). macOS: Xcode. Linux: g++ and JUCE's dev packages.

    cmake -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build --config Release

The plugin is in build/SingingSaw_artefacts/Release/VST3/.
Copy the whole "Singing Saw.vst3" folder to C:\Program Files\Common Files\VST3 (Windows)
or ~/Library/Audio/Plug-Ins/VST3 (macOS), then rescan in your DAW.

## Playing
- Mono on: hold one note and press the next to slide between them.
- Mono off: up to 8 notes for chords.
- Pitch wheel bends, mod wheel adds vibrato, sustain pedal works.
- Lonely, wobbly saw: Glide 0.4, Overshoot 0.5, Vibrato Depth 50, Spread 0.

JUCE has its own licence; check it before distributing the plugin.
