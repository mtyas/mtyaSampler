#pragma once
#include "SampleData.h"
#include <array>
#include <map>
#include <memory>
#include <vector>

// The instrument JSON (layers, mapping, round robin…; schema in docs/ui-spec.md) turned into an
// immutable structure the audio thread can read without parsing, allocating or locking.
//
// A new InstrumentMap is built on the loader thread every time the instrument changes. The
// engine swaps it in atomically; voices that are still playing keep pointing into the map they
// started from until they finish (see SamplerEngine).

// The sample-engine settings: the instrument's knobs, or a layer's own copy ("engine" in its JSON,
// when "own" is true). Values are in the engine's units.
struct LayerEngine
{
    bool own = false;
    int playMode = 0, stretchMode = 0;      // see SamplerEngine::PlayMode; 0 Resample, 1 Stretch, 2 Formant
    float speed = 1, formantRatio = 1;
    float tuneSemis = 0;                    // tune + fine
    float loopXfadeMs = 0;
    float grnPos = 0.5f, grnSizeMs = 80, grnDensity = 20, grnSpray = 0, grnPitchRnd = 0;   // pos and spray 0–1
    bool grnFreeze = false;
    bool tempoSync = false;                 // Stretch and Formant modes follow the host's tempo
};

// Modulation routing (the "modRoutes" list in the instrument JSON).
namespace Mod
{
    // Sources. Global ones (macros, wheel, aftertouch) are the same for every voice. Every source can
    // modulate the voice targets below (per note) and any float parameter ("param:<id>"); a
    // per-voice source moving a parameter uses the most recently started note.
    // env1–3 and lfo1–4 are the playing layer's own modulators when it has them, otherwise the
    // instrument's; cenv2/cenv3 and clfo1–4 ("common") are always the instrument's.
    enum Source { env2, env3, lfo1, lfo2, lfo3, lfo4, macro1, macro2, macro3, macro4, modWheel, aftertouch, velocity, key, env1,
                  cenv2, cenv3, clfo1, clfo2, clfo3, clfo4, notePressure, noteSlide, numSources };
    inline constexpr const char* sourceIds[] = { "env2", "env3", "lfo1", "lfo2", "lfo3", "lfo4", "macro1", "macro2", "macro3", "macro4",
                                                 "modwheel", "aftertouch", "velocity", "key", "env1",
                                                 "cenv2", "cenv3", "clfo1", "clfo2", "clfo3", "clfo4", "notepressure", "noteslide" };
    inline bool isGlobal (int s) noexcept { return s >= macro1 && s <= aftertouch; }

    // Per-voice targets. What 100 % means for each is in docs/ui-spec.md (Modulation).
    enum Target { pitch, volume, pan, cutoff, reso, drive, grainPos, grainSize, grainDensity, grainSpray, grainPitchRnd, start, numTargets };
    inline constexpr const char* targetIds[] = { "pitch", "volume", "pan", "cutoff", "reso", "drive", "grain_pos", "grain_size",
                                                 "grain_density", "grain_spray", "grain_pitchrnd", "start" };
}

struct ModRoute
{
    int source = 0;
    int target = -1;     // Mod::Target, or -1 when it modulates a parameter
    int param = -1;      // index into the engine's parameter list ("param:<id>" targets, any source)
    float amount = 0;    // -1 … 1
};

// Filter, envelopes and LFOs: the instrument's (common) settings, or a layer's own copy
// ("filter", "envs", "lfos" in its JSON, each with "own": true). Values in the engine's units.
struct LayerFilter
{
    bool own = false;
    int type = 1;                           // 0 LP24, 1 LP12, 2 BP, 3 HP, 4 Comb
    float cutoff = 20000, reso = 0, driveDb = 0, envAmt = 0;   // reso and envAmt as fractions
};

struct LayerEnvs
{
    bool own = false;
    juce::ADSR::Parameters env[3] {};       // Env 1 (amp), Env 2 (filter), Env 3 (mod); sustain 0–1
};

struct LayerLfos
{
    bool own = false;
    struct Lfo { int shape = 0; float rate = 1, depth = 0, phase = 0, fadeMs = 0; } lfo[4];   // depth 0–1, phase in cycles
};

struct Layer
{
    enum class RRMode { off, cycle, random, noRepeat };
    enum class RRReset { never, idle, transport };
    enum class Trigger { attack, release, legato, first };
    enum class Steal { oldest, quietest, lowest, highest };
    enum class VoiceMode { poly, mono, legato };

    juce::int64 id = 0;   // the UI's ids come from Date.now() (about 1.8e12), so they need 64 bits
    int lo = 0, hi = 127, root = 60, vlo = 0, vhi = 127;
    float keyFade = 0, velFade = 0;         // width of the crossfade around each edge (keys / velocity steps)
    float keyTrack = 1.0f;                  // 1 = 100 %

    RRMode rrMode = RRMode::off;
    RRReset rrReset = RRReset::idle;
    static constexpr int noRRGroup = 1 << 20;
    int rrGroup = 0;                        // index into InstrumentMap::rrGroupSizes, or noRRGroup
    std::vector<SamplePtr> samples;         // one per round-robin variation; never empty

    // Where each variation plays, as fractions of its file (from the sample's entry in the JSON)
    struct Region
    {
        float start = 0.0f, end = 1.0f;
        float loopStart = 0.3f, loopEnd = 0.8f;

        std::vector<float> slices;                        // where each slice starts (Slice mode); empty = 16 equal ones
        float bpm = 0;                                    // the recording's tempo, 0 = unknown
        std::vector<std::pair<float, float>> warp;        // (place in the file, beat it falls on), in order

        // Frames of the file per beat around `position` (a fraction of the file); 0 when the tempo isn't known
        double framesPerBeat (double position, double lengthInFrames, double fileRate) const noexcept;
    };
    std::vector<Region> regions;            // same size as `samples`

    float gain = 1.0f;                      // from volume dB
    float panL = 1.0f, panR = 1.0f;         // balance law, centre = unity
    int output = 0;                         // 0 = Main, 1-3 = Bus 2-4
    int mixGroup = 0;                       // index into InstrumentMap::mix

    Trigger trigger = Trigger::attack;
    float releaseGain = 0.5f;               // from releaseVolume dB
    float releaseDecayMs = 600.0f;
    float velToVol = 0.8f;

    int polyphony = 16, choke = 0;
    Steal steal = Steal::oldest;
    VoiceMode voiceMode = VoiceMode::poly;
    float glideMs = 0;

    float normalizeGain = 1.0f;             // "normalize": true brings the loudest sample to 0 dBFS
    LayerEngine engine;                     // used when engine.own; otherwise the instrument's knobs
    LayerFilter filter;                     // likewise for the filter…
    LayerEnvs envs;                         // …the envelopes…
    LayerLfos lfos;                         // …and the LFOs
    std::vector<ModRoute> routes;       // this layer's own routes (voice targets only), on top of the instrument's

    int keyswitch = -1;                     // MIDI note, -1 = always active
    int articulation = -1;                  // index of the articulation name, -1 = none

    // The layer sounds slightly beyond its range when it has fades, so neighbours overlap.
    bool covers (int note, int velocity) const noexcept;
    // Equal-power crossfade gain for a note/velocity (1 inside the range, 0 outside the fades).
    float zoneGain (int note, int velocity) const noexcept;
};

struct InstrumentMap
{
    enum class Curve { linear, soft, hard, fixed };

    Curve velocityCurve = Curve::linear;
    std::vector<Layer> layers;              // muted layers (and non-solo layers when any is soloed) are left out
    std::vector<int> rrGroupSizes;          // per RR group: the most variations any of its layers has
    std::array<int, 128> keyswitchArticulation {};   // per note: articulation it selects, -1 = not a keyswitch
    int defaultKeyswitch = -1;              // lowest keyswitch note, active until another is pressed
    int missingSamples = 0, loadedSamples = 0;

    // The mixer ("mixer" in the JSON): a fader and pan per layer group. Voices look their group up in the newest
    // map, so moving a fader is heard on notes that are already playing.
    struct MixGroup { juce::int64 key = 0; float gainL = 1, gainR = 1; };
    std::vector<MixGroup> mix;

    std::vector<ModRoute> routes;
    std::array<int, 6> fxOrder { 0, 1, 2, 3, 4, 5 };   // 0 saturate, 1 bitcrush, 2 chorus, 3 delay, 4 reverb, 5 tape

    // Audio thread only: how many voices still point into this map.
    mutable int voiceRefs = 0;

    int applyVelocityCurve (int velocity) const noexcept;
    bool isKeyswitch (int note) const noexcept { return note >= 0 && note < 128 && keyswitchArticulation[(size_t) note] >= 0; }
};

// Loads sample files and keeps them while any map uses them, so editing the layers
// doesn't reload every file. Used from one thread only (the loader thread).
class SampleCache
{
public:
    // With a streamer, long files are read from disk while they play; without one, everything goes into RAM.
    explicit SampleCache (SampleStreamer* = nullptr);

    // Finds and loads a sample named in the instrument. Names can be absolute paths or bare
    // file names; bare names are looked up in `extraFolder` (if any), then in
    // Documents/mtyaSampler/Recordings and Documents/mtyaSampler/Samples (searched recursively).
    // A file that can't be found or read gives a quiet sine at the layer's root pitch, so the
    // mapping can still be played and checked (SampleData::missing tells which).
    SamplePtr get (const juce::String& name, const juce::File& extraFolder, int rootNote);

    // Makes sure the places where notes start and loop are in memory (long files)
    void prepare (const SamplePtr&, const Layer::Region&);
    // The loudest sample value; reads the whole file the first time
    float peakOf (const SamplePtr&);

    // Drops samples no map uses any more.
    void prune();

    static juce::Array<juce::File> defaultSearchFolders();

private:
    juce::File resolve (const juce::String& name, const juce::File& extraFolder);
    SamplePtr load (const juce::File&);
    SamplePtr missingTone (int rootNote);

    SampleStreamer* streamer = nullptr;
    juce::AudioFormatManager formats;
    std::map<juce::String, SamplePtr> cache;          // key: full path, or "~tone:<root>"
    std::map<juce::String, juce::Time> loadedAt;      // file modification time when it was loaded
    std::map<juce::String, juce::File> nameIndex;     // lower-case file name → file, from the search folders
    juce::uint32 nameIndexTime = 0;
};

// Builds a map from the instrument JSON. Runs on the loader thread (or in tests).
// `paramIds` is the engine's parameter list, used to resolve "param:<id>" modulation targets.
std::unique_ptr<InstrumentMap> buildInstrumentMap (const juce::var& json, SampleCache& cache, const juce::StringArray& paramIds = {});

// The routing used when an instrument has no "modRoutes" (as JSON, so the UI can show it too).
juce::var defaultModRoutes();

// The FX order ids used in the instrument JSON ("fxOrder").
inline constexpr const char* fxIds[] = { "sat", "crush", "chorus", "delay", "reverb", "tape" };
inline constexpr int numFxIds = 6;
