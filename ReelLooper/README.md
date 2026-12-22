# Reel Looper (VST3 + standalone, Windows)

## Build
On your PC: install Visual Studio 2022 ("Desktop development with C++"), CMake and Git, then in this folder:

    cmake -B build
    cmake --build build --config Release

Or without installing: upload this folder (including .github) to a GitHub repository, open Actions,
run "build", and download the result.

Copy "Reel Looper.vst3" to C:\Program Files\Common Files\VST3.

## Set up
- Put the plugin on the audio track after your piano instrument and route the SL88's MIDI to it.
- Stop CC64/CC65 reaching the piano, or the pedals will also sustain and glide.
- Standalone: choose your audio interface and the SL88 in Options, and unmute the input.
- Check in SL Editor that your pedals send CC64 and CC65.

## Pedals
- Record pedal: record, play, overdub, play.
- Stop pedal: stop or play. Press twice quickly to erase.
- Hold the assigned pedal 0.4 s for reverse. That pedal's short press acts on release.

Maximum loop: 120 s. Loops are not saved with the project.
