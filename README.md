# VoxLane

Vocal chain plugin with 14 reorderable modules. Signal runs left to right, top row first.

## Build without installing tools (GitHub)
1. Make a free GitHub repository and upload everything in this folder, including `.github`
   (GitHub Desktop is the easiest way to keep that hidden folder).
2. Open the Actions tab, wait for "build", and download VoxLane-Windows or VoxLane-macOS.

## Install in FL Studio
- Windows: copy the `VoxLane.vst3` folder to `C:\Program Files\Common Files\VST3`
- Mac: copy `VoxLane.vst3` to `/Library/Audio/Plug-Ins/VST3`
- FL Studio: Options > Manage plugins > Find installed plugins

Mixer order: Auto-Tune Pro first, then VoxLane.

The Mac build is unsigned, so macOS may block it. Building uses JUCE 8, which has its own licence:
check it before you sell or share the plugin.
