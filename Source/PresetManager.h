#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include "PresetKeys.h"

class MtyaSamplerProcessor;

// Presets are JSON files: Documents/mtyaSampler/Presets/<Category>/<Name>.mtyapreset, holding
// every parameter value plus the instrument (layers, modulation routes, FX order).
// Message thread only.
class PresetManager
{
public:
    explicit PresetManager (MtyaSamplerProcessor&);

    static juce::File folder();
    static constexpr const char* extension = ".mtyapreset";

    // [{ name, category, path, favourite, used }], sorted by category then name.
    // `used`: 0 for the preset used last, 1 for the one before it…, or -1
    juce::var list() const;

    // What the browser shows, and what the arrows and Random stay within: a category's name, or one of these
    static constexpr const char* everything = "*all";
    static constexpr const char* favouriteOnes = "*favourites";
    static constexpr const char* lastUsed = "*used";
    juce::String group { everything };

    juce::var toggleFavourite (const juce::File&);
    juce::var random();
    juce::var rename (const juce::File&, const juce::String& newName, const juce::String& newCategory);
    juce::var remove (const juce::File&);                                     // to the bin

    juce::var save (const juce::String& name, const juce::String& category);   // { ok, message }
    juce::var load (const juce::File&);                                       // { ok, message }
    juce::var toJson (const juce::String& name, const juce::String& category) const;   // the current sound as a preset
    juce::var apply (const juce::var& preset, const juce::String& name, const juce::String& category, const juce::String& path);
    juce::var step (int delta);                                               // previous / next in the list
    // The clean starting point (ui/clean-init.json): no effects, no modulation, no layers.
    // `newName` names the new, not yet saved, sound ("Init" by default). The result carries the instrument JSON.
    // `instrumentJson`, when given, replaces the empty instrument (the Create page passes its planned layers).
    juce::var init (const juce::String& newName = "Init", const juce::String& instrumentJson = {});

    // What the header shows. Saved with the plugin state.
    juce::String name { "Init" }, category;
    juce::String path;
    std::function<void()> onChange;   // name/category changed (the editor tells the UI)

private:
    static juce::String keyOf (const juce::File& f) { return f.getRelativePathFrom (folder()).replaceCharacter ('\\', '/'); }
    static bool isOurs (const juce::File& f) { return f.isAChildOf (folder()) && f.hasFileExtension (extension) && f.existsAsFile(); }
    juce::StringArray shown() const;   // the paths of the group, or of all presets if it's empty
    PresetKeys favourites { folder().getChildFile ("favourites.txt") }, recent { folder().getChildFile ("last used.txt") };

    static juce::var result (bool ok, const juce::String& message);
    void setCurrent (const juce::String& newName, const juce::String& newCategory, const juce::String& newPath);

    MtyaSamplerProcessor& proc;
};
