#pragma once
#include <juce_audio_formats/juce_audio_formats.h>

// Instruments from other samplers, turned into layers of the instrument JSON (docs/ui-spec.md):
//  * SFZ (.sfz): mapping, velocity and key crossfades, round robin, keyswitches, triggers, loops, amp envelope, filter
//  * DecentSampler (.dspreset, and .dslibrary, which is a zip of them)
//  * SoundFont 2 (.sf2): its samples are written out as WAV files
// and mtyaSampler's own one-file kits (.mtyakit): a zip with the preset and every sample it uses.
//
// No audio thread code; these read and write files.
namespace InstrumentImport
{
    struct Result
    {
        bool ok = false;
        juce::String message;
        juce::String name;
        juce::Array<juce::var> layers;     // for the instrument's "layers"
        juce::StringArray choices;         // the file holds several instruments: ask, then call again with `choice`
        juce::var preset;                  // kits: the whole preset, sample paths already filled in
    };

    // `outputFolder` is where samples go that have to be unpacked (SF2, .dslibrary, kits)
    Result load (const juce::File& file, const juce::File& outputFolder, int choice = -1);

    bool canLoad (const juce::File&);
    inline constexpr const char* wildcard = "*.sfz;*.dspreset;*.dslibrary;*.sf2;*.mtyakit";

    // Writes a preset (PresetManager's format) and copies of its samples into one file. Returns an error or an empty string.
    juce::String saveKit (const juce::File& destination, const juce::var& preset, int& numSamples);
}
