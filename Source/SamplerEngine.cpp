#include "SamplerEngine.h"
#include "ParameterSpec.h"

namespace
{
    constexpr int pitchChunk = 32;           // samples between pitch/modulation updates
    constexpr double killSeconds = 0.005;    // fade used when a voice is stolen or choked
    constexpr double endFadeSeconds = 0.003; // fade at the end of a one-shot or slice
    constexpr double idleResetSeconds = 2.0; // "2 s idle" round-robin reset

    // What 100 % of each voice target means
    constexpr float pitchRangeSemis = 24.0f, cutoffRangeOctaves = 6.0f, driveRangeDb = 24.0f;
    constexpr float grainScaleOctaves = 2.0f, grainPitchRndRange = 12.0f;
    constexpr float envAmtOctaves = 6.0f;    // Env 2 at full Env Amt moves the cutoff ±6 octaves

    float hann (float x) { return 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * x); }

    // LFO shapes, the same as the UI's display (ui/js/displays.js). u is the phase in 0..1.
    float lfoShape (int shape, float u, float held)
    {
        switch (shape)
        {
            case 0:  return std::sin (u * juce::MathConstants<float>::twoPi);
            case 1:  return u < 0.25f ? u * 4.0f : (u < 0.75f ? 2.0f - u * 4.0f : u * 4.0f - 4.0f);
            case 2:  return 1.0f - 2.0f * u;
            case 3:  return u < 0.5f ? 1.0f : -1.0f;
            default: return held;   // sample & hold: a new random value every cycle
        }
    }
}

SamplerEngine::ParamList SamplerEngine::makeParamList (const juce::var& spec, const std::function<std::atomic<float>* (const juce::String&)>& valueFor)
{
    ParamList list;
    if (const auto* all = spec["params"].getArray())
        for (const auto& p : *all)
        {
            ParamRef r;
            r.id = p["id"].toString();
            r.value = valueFor (r.id);
            const auto type = p["type"].toString();
            if (type == "float")
            {
                r.range = ParameterSpec::rangeFor (p);
                r.modulatable = true;
            }
            else if (type == "choice")
                r.range = { 0.0f, (float) juce::jmax (1, p["choices"].size() - 1), 1.0f };
            else
                r.range = { 0.0f, 1.0f, 1.0f };
            list.push_back (r);
        }
    return list;
}

SamplerEngine::SamplerEngine (ParamList p) : params (std::move (p))
{
    rrLast.fill (-1);
    scratch.assign (2 * scratchFrames, 0.0f);
    Interpolator::get();   // makes its tables now, not on the audio thread
    for (const auto& r : params)
        ids.add (r.id);
    paramOffset.assign (params.size(), 0.0f);
    shownOffset.reset (new std::atomic<float>[params.size() + 1] {});

    auto i = [this] (const juce::String& id) { return ids.indexOf (id); };
    ix.playMode = i ("play_mode");     ix.loopXfade = i ("loop_xfade");
    ix.tempoSync = i ("tempo_sync");   ix.quality = i ("quality");
    ix.stretchMode = i ("stretch_mode"); ix.timeSpeed = i ("time_speed"); ix.formant = i ("formant");
    ix.tune = i ("tune");              ix.fine = i ("fine");
    ix.grnPos = i ("grn_pos");         ix.grnSize = i ("grn_size");      ix.grnDensity = i ("grn_density");
    ix.grnSpray = i ("grn_spray");     ix.grnPitchRnd = i ("grn_pitchrnd"); ix.grnFreeze = i ("grn_freeze");
    const char* adsr[] = { "attack", "decay", "sustain", "release" };
    for (int k = 0; k < 4; ++k)
    {
        ix.env1[k] = i (juce::String ("env1_") + adsr[k]);
        ix.env2[k] = i (juce::String ("env2_") + adsr[k]);
        ix.env3[k] = i (juce::String ("env3_") + adsr[k]);
    }
    ix.fltType = i ("flt_type");       ix.fltCutoff = i ("flt_cutoff");  ix.fltReso = i ("flt_reso");
    ix.fltDrive = i ("flt_drive");     ix.fltEnvAmt = i ("flt_envamt");
    const char* lfo[] = { "shape", "rate", "depth", "phase", "fade" };
    for (int n = 0; n < 4; ++n)
    {
        for (int k = 0; k < 5; ++k)
            ix.lfo[n][k] = i ("lfo" + juce::String (n + 1) + "_" + lfo[k]);
        ix.macro[n] = i ("macro" + juce::String (n + 1));
    }
}

SamplerEngine::~SamplerEngine()
{
    delete map;
    delete pending.exchange (nullptr);
    for (auto* m : draining) delete m;
    while (auto m = popRetired()) {}
}

void SamplerEngine::prepare (double newSampleRate)
{
    sampleRate = newSampleRate;
    for (auto& v : voices)
    {
        if (v.active)
            freeVoice (v);
        v.filter.prepare (sampleRate);
    }
    keyOrder.fill (0);
    sustainedKey.fill (false);
    sustainPedal = false;
    polyPressure.fill (0.0f);
    mpe.reset();
}

// =====================================================================================
// map handover
// =====================================================================================
void SamplerEngine::publish (std::unique_ptr<InstrumentMap> m)
{
    // The audio thread only ever takes the pending map (exchange with nullptr), so a map that is
    // still pending was never used and can be deleted here.
    delete pending.exchange (m.release());
}

std::unique_ptr<InstrumentMap> SamplerEngine::popRetired()
{
    InstrumentMap* m = nullptr;
    retiredFifo.read (1).forEach ([&] (int i) { m = retired[(size_t) i]; retired[(size_t) i] = nullptr; });
    return std::unique_ptr<InstrumentMap> (m);
}

bool SamplerEngine::pushRetired (InstrumentMap* m)
{
    bool done = false;
    retiredFifo.write (1).forEach ([&] (int i) { retired[(size_t) i] = m; done = true; });
    return done;
}

void SamplerEngine::collectDrainedMaps()
{
    for (auto& m : draining)
        if (m != nullptr && m->voiceRefs == 0 && pushRetired (m))
            m = nullptr;
}

void SamplerEngine::pickUpNewMap()
{
    collectDrainedMaps();

    // The old map needs somewhere to wait; if every slot is busy, try again next block.
    auto freeSlot = std::find (draining.begin(), draining.end(), nullptr);
    if (freeSlot == draining.end() || pending.load() == nullptr)
        return;

    auto* m = pending.exchange (nullptr);
    if (map != nullptr)
        *freeSlot = map;   // collected (and handed to the loader) once its voices have finished
    map = m;
    collectDrainedMaps();
}

// =====================================================================================
// parameters and global modulation
// =====================================================================================
float SamplerEngine::param (int index) const noexcept
{
    if (index < 0 || index >= (int) params.size())
        return 0.0f;
    const auto& p = params[(size_t) index];
    const auto value = p.value != nullptr ? p.value->load (std::memory_order_relaxed) : p.range.start;
    const auto offset = paramOffset[(size_t) index];
    if (offset == 0.0f || ! p.modulatable)
        return value;
    return p.range.convertFrom0to1 (juce::jlimit (0.0f, 1.0f, p.range.convertTo0to1 (value) + offset));
}

int SamplerEngine::getPlayheads (Playhead* out, int max) const noexcept
{
    const int n = juce::jmin (max, phCount.load (std::memory_order_acquire));
    for (int k = 0; k < n; ++k)
        out[k] = { phLayer[(size_t) k].load (std::memory_order_relaxed), phVariation[(size_t) k].load (std::memory_order_relaxed),
                   phPosition[(size_t) k].load (std::memory_order_relaxed) };
    return n;
}

void SamplerEngine::readBlockParams()
{
    // Global sources: macros, mod wheel, aftertouch
    std::array<float, Mod::numSources> source {};
    for (int n = 0; n < 4; ++n)
    {
        const auto i = ix.macro[n];
        source[(size_t) (Mod::macro1 + n)] = i >= 0 && params[(size_t) i].value != nullptr ? params[(size_t) i].value->load() * 0.01f : 0.0f;
    }
    source[Mod::modWheel] = modWheel;
    source[Mod::aftertouch] = aftertouch;
    globalSource = source;

    // Per-voice sources moving a whole-instrument knob follow the most recently started note
    const Voice* newest = nullptr;
    for (const auto& v : voices)
        if (v.active && ! v.killing && ! v.isRelease && (newest == nullptr || v.order > newest->order))
            newest = &v;
    if (newest != nullptr)
    {
        source[Mod::env1] = newest->env1Value;
        source[Mod::env2] = newest->env2Value;
        source[Mod::env3] = newest->env3Value;
        const bool ownEnvs = newest->layer->envs.own, ownLfos = newest->layer->lfos.own;
        source[Mod::cenv2] = ownEnvs ? newest->commonEnv2Value : newest->env2Value;
        source[Mod::cenv3] = ownEnvs ? newest->commonEnv3Value : newest->env3Value;
        for (int i = 0; i < 4; ++i)
        {
            source[(size_t) (Mod::lfo1 + i)] = newest->lfos[i].value;
            source[(size_t) (Mod::clfo1 + i)] = ownLfos ? newest->commonLfos[i].value : newest->lfos[i].value;
        }
        source[Mod::velocity] = (float) newest->velocity / 127.0f;
        source[Mod::key] = (float) (newest->note - 60) / 60.0f;
        source[Mod::notePressure] = newest->pressure;
        source[Mod::noteSlide] = newest->slide;
    }

    std::fill (paramOffset.begin(), paramOffset.end(), 0.0f);
    globalMod.fill (0.0f);
    if (map != nullptr)
        for (const auto& r : map->routes)
        {
            const auto v = source[(size_t) r.source] * r.amount;
            if (r.param >= 0 && r.param < (int) paramOffset.size())
                paramOffset[(size_t) r.param] += v;          // any source → a knob
            else if (r.target >= 0 && Mod::isGlobal (r.source))
                globalMod[(size_t) r.target] += v;           // global source → every voice's target
        }

    auto get = [this] (int i, float fallback) { return param (i, fallback); };
    auto& e = bp.engine;
    e.own         = false;
    e.playMode    = juce::jlimit (0, 4, juce::roundToInt (get (ix.playMode, 0)));
    e.loopXfadeMs = get (ix.loopXfade, 0);
    e.stretchMode = juce::jlimit (0, 2, juce::roundToInt (get (ix.stretchMode, 0)));
    e.speed       = juce::jlimit (0.05f, 8.0f, get (ix.timeSpeed, 100) * 0.01f);
    e.formantRatio = std::exp2 (get (ix.formant, 0) / 12.0f);
    e.tuneSemis   = get (ix.tune, 0) + get (ix.fine, 0) * 0.01f;
    e.grnPos      = get (ix.grnPos, 50) * 0.01f;
    e.grnSizeMs   = juce::jmax (1.0f, get (ix.grnSize, 80));
    e.grnDensity  = juce::jmax (0.1f, get (ix.grnDensity, 20));
    e.grnSpray    = get (ix.grnSpray, 0) * 0.01f;
    e.grnPitchRnd = get (ix.grnPitchRnd, 0);
    e.grnFreeze   = get (ix.grnFreeze, 0) >= 0.5f;
    e.tempoSync   = get (ix.tempoSync, 0) >= 0.5f;
    highQuality   = get (ix.quality, 1) >= 0.5f;
    auto adsr = [&get] (const int (&knob)[4]) -> juce::ADSR::Parameters
    {
        return { get (knob[0], 0.005f), get (knob[1], 0.1f), get (knob[2], 100) * 0.01f, get (knob[3], 0.1f) };
    };
    bp.envs.env[0] = adsr (ix.env1);
    bp.envs.env[1] = adsr (ix.env2);
    bp.envs.env[2] = adsr (ix.env3);

    // With no filter parameters (tests), the defaults leave the sound untouched.
    bp.filter.type    = juce::jlimit (0, 4, juce::roundToInt (get (ix.fltType, 1)));
    bp.filter.cutoff  = get (ix.fltCutoff, 20000);
    bp.filter.reso    = juce::jlimit (0.0f, 1.0f, get (ix.fltReso, 0) * 0.01f);
    bp.filter.driveDb = juce::jmax (0.0f, get (ix.fltDrive, 0));
    bp.filter.envAmt  = get (ix.fltEnvAmt, 0) * 0.01f;
    for (size_t n = 0; n < 4; ++n)
    {
        const auto& l = ix.lfo[n];
        bp.lfos.lfo[n] = { juce::jlimit (0, 4, juce::roundToInt (get (l[0], 0))), get (l[1], 1), get (l[2], 0) * 0.01f,
                      get (l[3], 0) / 360.0f, get (l[4], 0) };
    }
}

// =====================================================================================
// processing
// =====================================================================================
void SamplerEngine::process (juce::AudioBuffer<float>& main, juce::AudioBuffer<float>* const* aux, const juce::MidiBuffer& midi, bool transportPlaying)
{
    if (streamer != nullptr)
        streamer->begin();   // pages stay where they are until end()
    pickUpNewMap();
    readBlockParams();
    tuning.update();
    mpe.configure (mpeEnabled.load (std::memory_order_relaxed), mpeBendRange.load (std::memory_order_relaxed), bendRange.load (std::memory_order_relaxed));

    const int numSamples = main.getNumSamples();
    outputs[0] = &main;
    for (int i = 0; i < numAuxOutputs; ++i)
        outputs[i + 1] = aux != nullptr && aux[i] != nullptr && aux[i]->getNumSamples() >= numSamples ? aux[i] : nullptr;

    // Round-robin resets
    if (transportPlaying && ! wasPlaying)
        resetRoundRobin (Layer::RRReset::transport);
    wasPlaying = transportPlaying;
    if (! idleResetDone && samplesSinceNoteOn > idleResetSeconds * sampleRate)
    {
        resetRoundRobin (Layer::RRReset::idle);
        idleResetDone = true;
    }

    for (auto& v : voices)
        if (v.active)
        {
            const auto& envs = envsOf (*v.layer);
            v.env.setParameters (envs.env[0]);
            v.env2.setParameters (envs.env[1]);
            v.env3.setParameters (envs.env[2]);
            v.commonEnv2.setParameters (bp.envs.env[1]);
            v.commonEnv3.setParameters (bp.envs.env[2]);
            updateRegion (v);
        }

    // Render up to each MIDI event, then handle it (sample-accurate)
    int pos = 0;
    for (const auto meta : midi)
    {
        const int eventPos = juce::jlimit (0, numSamples, meta.samplePosition);
        if (eventPos > pos)
        {
            for (auto& v : voices)
                renderVoice (v, pos, eventPos - pos);
            now += eventPos - pos;
            pos = eventPos;
        }
        handleMidi (meta.getMessage());
    }
    if (pos < numSamples)
    {
        for (auto& v : voices)
            renderVoice (v, pos, numSamples - pos);
        now += numSamples - pos;
    }

    samplesSinceNoteOn += numSamples;

    int count = 0;
    for (const auto& v : voices)
        count += v.active ? 1 : 0;
    activeVoiceCount.store (count);

    // Playheads for the waveform, newest notes first
    const Voice* list[maxPlayheads] {};
    int n = 0;
    for (const auto& v : voices)
    {
        if (! v.active || v.killing)
            continue;
        if (n < maxPlayheads)
            list[n++] = &v;
        else
        {
            int oldest = 0;
            for (int k = 1; k < n; ++k)
                if (list[k]->order < list[oldest]->order) oldest = k;
            if (v.order > list[oldest]->order) list[oldest] = &v;
        }
    }
    std::sort (list, list + n, [] (const Voice* a, const Voice* b) { return a->order > b->order; });
    for (int k = 0; k < n; ++k)
    {
        const auto& v = *list[k];
        const auto len = (double) juce::jmax (1, v.sample->length);
        const auto at = v.mode == PlayMode::granular ? v.grainHead : v.pos;
        phLayer[(size_t) k].store (v.layer->id, std::memory_order_relaxed);
        phVariation[(size_t) k].store (v.variation, std::memory_order_relaxed);
        phPosition[(size_t) k].store ((float) juce::jlimit (0.0, 1.0, at / len), std::memory_order_relaxed);
    }
    phCount.store (n, std::memory_order_release);
    publishLiveNote (n > 0 ? list[0] : nullptr);
    if (streamer != nullptr)
    {
        streamer->end();
        if (missedReads)
            streamer->underruns.fetch_add (1);   // blocks with a hole in them
        missedReads = false;
    }
}

void SamplerEngine::publishLiveNote (const Voice* v) noexcept
{
    constexpr auto relaxed = std::memory_order_relaxed;
    for (size_t i = 0; i < paramOffset.size(); ++i)
        shownOffset[i].store (paramOffset[i], relaxed);
    for (size_t word = 0; word < 4; ++word)
    {
        juce::uint32 bits = 0;
        for (size_t bit = 0; bit < 32; ++bit)
            bits |= keyOrder[word * 32 + bit] != 0 ? 1u << bit : 0u;
        shownKeys[word].store (bits, relaxed);
    }
    if (v != nullptr)
    {
        liveLayer.store (v->layer->id, relaxed);
        liveKeyDown.store (v->keyDown, relaxed);
        liveSeconds.store ((float) (v->age / sampleRate), relaxed);
        const float env[] = { v->env1Value, v->env2Value, v->env3Value };
        for (size_t i = 0; i < 3; ++i)
            liveEnv[i].store (env[i], relaxed);
        for (size_t i = 0; i < 4; ++i)
        {
            liveLfo[i].store (v->lfos[i].value, relaxed);
            liveLfoCycles[i].store ((float) v->lfos[i].phase, relaxed);
        }
        for (size_t i = 0; i < liveKnob.size(); ++i)
            liveKnob[i].store (v->shown[i], relaxed);
    }
    livePlaying.store (v != nullptr, std::memory_order_release);
}

std::array<juce::uint32, 4> SamplerEngine::getKeysDown() const noexcept
{
    std::array<juce::uint32, 4> k;
    for (size_t i = 0; i < 4; ++i)
        k[i] = shownKeys[i].load (std::memory_order_relaxed);
    return k;
}

SamplerEngine::LiveNote SamplerEngine::getLiveNote() const noexcept
{
    constexpr auto relaxed = std::memory_order_relaxed;
    LiveNote n;
    n.playing = livePlaying.load (std::memory_order_acquire);
    n.keyDown = liveKeyDown.load (relaxed);
    n.layerId = liveLayer.load (relaxed);
    n.seconds = liveSeconds.load (relaxed);
    for (size_t i = 0; i < 3; ++i)
        n.env[i] = liveEnv[i].load (relaxed);
    for (size_t i = 0; i < 4; ++i)
    {
        n.lfo[i] = liveLfo[i].load (relaxed);
        n.lfoCycles[i] = liveLfoCycles[i].load (relaxed);
    }
    for (size_t i = 0; i < n.knob.size(); ++i)
        n.knob[i] = liveKnob[i].load (relaxed);
    return n;
}

void SamplerEngine::resetRoundRobin (Layer::RRReset which)
{
    if (map == nullptr)
        return;
    for (const auto& l : map->layers)
        if (l.rrReset == which && l.rrGroup < maxRRGroups)
        {
            rrCounter[(size_t) l.rrGroup] = 0;
            rrLast[(size_t) l.rrGroup] = -1;
        }
}

// =====================================================================================
// MIDI
// =====================================================================================
void SamplerEngine::handleMidi (const juce::MidiMessage& m)
{
    if (mpe.handle (m))
        return;   // one note's bend, pressure or slide
    if (m.isNoteOn())
    {
        shownLast.store (m.getNoteNumber() + 256 * m.getVelocity(), std::memory_order_relaxed);
        noteOn (m.getNoteNumber(), m.getVelocity(), mpe.noteChannel (m));
    }
    else if (m.isNoteOff())
        noteOff (m.getNoteNumber());
    else if (m.isSustainPedalOn())
        sustainPedal = true;
    else if (m.isSustainPedalOff())
    {
        sustainPedal = false;
        for (int k = 0; k < 128; ++k)
            if (sustainedKey[(size_t) k] && keyOrder[(size_t) k] == 0)
            {
                sustainedKey[(size_t) k] = false;
                releaseKey (k);
            }
    }
    else if (m.isPitchWheel())
    {
        pitchBendSemis = (float) (m.getPitchWheelValue() - 8192) / 8192.0f * bendRange.load (std::memory_order_relaxed);
    }
    else if (m.isAftertouch())
        polyPressure[(size_t) m.getNoteNumber()] = (float) m.getAfterTouchValue() / 127.0f;
    else if (m.isController() && m.getControllerNumber() == 1)
        modWheel = (float) m.getControllerValue() / 127.0f;   // takes effect from the next block
    else if (m.isChannelPressure())
        aftertouch = (float) m.getChannelPressureValue() / 127.0f;
    else if (m.isAllSoundOff())
    {
        for (auto& v : voices)
            if (v.active)
                kill (v);
    }
    else if (m.isAllNotesOff())
    {
        sustainPedal = false;
        for (int k = 0; k < 128; ++k)
            if (keyOrder[(size_t) k] != 0 || sustainedKey[(size_t) k])
            {
                keyOrder[(size_t) k] = 0;
                sustainedKey[(size_t) k] = false;
                releaseKey (k);
            }
    }
}

bool SamplerEngine::layerIsPlayable (const InstrumentMap& m, const Layer& layer, int note, int velocity) const noexcept
{
    if (! layer.covers (note, velocity))
        return false;
    if (layer.keyswitch < 0)
        return true;

    // Articulation layers only play while their keyswitch (or one with the same articulation) is active.
    const int ks = m.isKeyswitch (currentKeyswitch) ? currentKeyswitch : m.defaultKeyswitch;
    return ks >= 0 && m.keyswitchArticulation[(size_t) ks] == layer.articulation;
}

void SamplerEngine::noteOn (int note, int rawVelocity, int channel)
{
    if (map == nullptr || note < 0 || note > 127)
        return;
    polyPressure[(size_t) note] = 0.0f;

    if (map->isKeyswitch (note))
    {
        currentKeyswitch = note;
        return;
    }

    if (tuning.isActive() && ! tuning.isNoteUsed (note))
        return;   // a key the tuning leaves silent

    const int velocity = map->applyVelocityCurve (rawVelocity);
    bool othersHeld = false;
    for (int k = 0; k < 128; ++k)
        othersHeld = othersHeld || (k != note && keyOrder[(size_t) k] != 0);

    keyOrder[(size_t) note] = ++keyCounter;
    keyVelocity[(size_t) note] = velocity;
    keyDownTime[(size_t) note] = now;
    sustainedKey[(size_t) note] = false;
    samplesSinceNoteOn = 0;
    idleResetDone = false;
    const auto eventId = ++eventCounter;

    std::array<int, maxRRGroups> picks;
    picks.fill (-1);

    for (const auto& layer : map->layers)
    {
        using T = Layer::Trigger;
        if (layer.trigger == T::release
            || (layer.trigger == T::legato && ! othersHeld)
            || (layer.trigger == T::first && othersHeld)
            || ! layerIsPlayable (*map, layer, note, velocity))
            continue;

        float glideFrom = 0;
        bool hasGlide = false;

        if (layer.voiceMode != Layer::VoiceMode::poly)
        {
            Voice* held = nullptr;
            for (auto& v : voices)
                if (v.active && ! v.killing && ! v.isRelease && v.layer->id == layer.id && v.keyDown)
                    held = &v;

            if (held != nullptr && layer.voiceMode == Layer::VoiceMode::legato && held->map == map)
            {
                retarget (*held, note, velocity);   // keep playing, just change pitch
                held->channel = channel;
                continue;
            }
            if (held != nullptr)
            {
                glideFrom = held->semis;
                hasGlide = layer.glideMs > 0;
            }
            for (auto& v : voices)   // mono: one voice per layer
                if (v.active && ! v.isRelease && v.layer->id == layer.id)
                    kill (v);
        }
        else
        {
            int playing = 0;
            for (const auto& v : voices)
                playing += (v.active && ! v.killing && ! v.isRelease && v.layer->id == layer.id) ? 1 : 0;
            if (playing >= layer.polyphony)
                stealWithinLayer (layer);

            if (layer.glideMs > 0 && hasLastNote)
            {
                glideFrom = semitonesFor (layer, lastNote);
                hasGlide = true;
            }
        }

        if (layer.choke > 0)
            for (auto& v : voices)
                if (v.active && v.eventId != eventId && v.layer->choke == layer.choke)
                    kill (v);

        startVoice (*map, layer, note, velocity, 1.0f, false, pickVariation (layer, picks.data()), eventId, glideFrom, hasGlide, channel);
    }

    lastNote = note;
    hasLastNote = true;
}

void SamplerEngine::noteOff (int note)
{
    if (note < 0 || note > 127 || keyOrder[(size_t) note] == 0)
        return;
    keyOrder[(size_t) note] = 0;

    if (sustainPedal)
        sustainedKey[(size_t) note] = true;   // released when the pedal comes up
    else
        releaseKey (note);
}

void SamplerEngine::releaseKey (int note)
{
    for (auto& v : voices)
    {
        if (! v.active || v.killing || v.isRelease || ! v.keyDown || v.note != note)
            continue;

        // Mono / legato: fall back to the most recent key that is still held.
        if (v.layer->voiceMode != Layer::VoiceMode::poly)
        {
            int best = -1;
            for (int k = 0; k < 128; ++k)
                if (keyOrder[(size_t) k] != 0 && v.layer->covers (k, keyVelocity[(size_t) k])
                    && (best < 0 || keyOrder[(size_t) k] > keyOrder[(size_t) best]))
                    best = k;

            if (best >= 0)
            {
                if (v.layer->voiceMode == Layer::VoiceMode::legato)
                {
                    retarget (v, best, keyVelocity[(size_t) best]);
                }
                else
                {
                    const auto& layer = *v.layer;
                    const auto& layerMap = *v.map;
                    const auto from = v.semis;
                    const int channel = v.channel;
                    kill (v);
                    std::array<int, maxRRGroups> picks;
                    picks.fill (-1);
                    startVoice (layerMap, layer, best, keyVelocity[(size_t) best], 1.0f, false,
                                pickVariation (layer, picks.data()), ++eventCounter, from, layer.glideMs > 0, channel);
                }
                continue;
            }
        }

        v.keyDown = false;
        v.env.noteOff();
        v.env2.noteOff();
        v.env3.noteOff();
        v.commonEnv2.noteOff();
        v.commonEnv3.noteOff();
    }

    // Release triggers: quieter the longer the key was held.
    if (map == nullptr)
        return;
    const int velocity = keyVelocity[(size_t) note];
    const auto heldMs = (now - keyDownTime[(size_t) note]) * 1000.0 / sampleRate;
    std::array<int, maxRRGroups> picks;
    picks.fill (-1);
    for (const auto& layer : map->layers)
    {
        if (layer.trigger != Layer::Trigger::release || ! layerIsPlayable (*map, layer, note, velocity))
            continue;
        const auto decay = layer.releaseDecayMs > 0 ? (float) std::exp (-heldMs / layer.releaseDecayMs) : 1.0f;
        startVoice (*map, layer, note, velocity, layer.releaseGain * decay, true, pickVariation (layer, picks.data()), ++eventCounter, 0, false, 0);
    }
}

// =====================================================================================
// voices
// =====================================================================================
int SamplerEngine::pickVariation (const Layer& layer, int* picks)
{
    const auto numSamples = (int) layer.samples.size();
    if (layer.rrMode == Layer::RRMode::off || numSamples <= 1 || layer.rrGroup >= maxRRGroups)
        return 0;

    // Every layer in an RR group uses the same pick for one note, so velocity layers stay in step.
    const auto g = (size_t) layer.rrGroup;
    if (picks[g] < 0)
    {
        const int n = juce::jmax (1, map != nullptr && g < map->rrGroupSizes.size() ? map->rrGroupSizes[g] : numSamples);
        int pick = 0;
        switch (layer.rrMode)
        {
            case Layer::RRMode::cycle:    pick = rrCounter[g] % n; rrCounter[g] = (pick + 1) % n; break;
            case Layer::RRMode::random:   pick = random.nextInt (n); break;
            case Layer::RRMode::noRepeat:
                pick = random.nextInt (juce::jmax (1, n - 1));
                if (n > 1 && rrLast[g] >= 0 && pick >= rrLast[g])
                    ++pick;
                break;
            case Layer::RRMode::off: break;
        }
        rrLast[g] = pick;
        picks[g] = pick;
        rrShown[g].store (layer.rrMode == Layer::RRMode::cycle ? rrCounter[g] : pick, std::memory_order_relaxed);
    }
    return picks[g] % numSamples;
}

float SamplerEngine::semitonesFor (const Layer& layer, int note) const noexcept
{
    return (float) (note - layer.root) * layer.keyTrack;
}

SamplerEngine::Voice* SamplerEngine::allocateVoice()
{
    for (auto& v : voices)
        if (! v.active)
            return &v;

    // Pool full: take the voice that will be missed least, and cut it.
    Voice* best = nullptr;
    auto score = [] (const Voice& v) { return v.killing ? 0 : (! v.keyDown ? 1 : 2); };
    for (auto& v : voices)
        if (best == nullptr || score (v) < score (*best) || (score (v) == score (*best) && v.order < best->order))
            best = &v;
    freeVoice (*best);
    return best;
}

void SamplerEngine::stealWithinLayer (const Layer& layer)
{
    Voice* victim = nullptr;
    for (auto& v : voices)
    {
        if (! v.active || v.killing || v.isRelease || v.layer->id != layer.id)
            continue;
        if (victim == nullptr)
        {
            victim = &v;
            continue;
        }
        switch (layer.steal)
        {
            case Layer::Steal::oldest:   if (v.order < victim->order) victim = &v; break;
            case Layer::Steal::quietest: if (v.level < victim->level) victim = &v; break;
            case Layer::Steal::lowest:   if (v.note < victim->note)   victim = &v; break;
            case Layer::Steal::highest:  if (v.note > victim->note)   victim = &v; break;
        }
    }
    if (victim != nullptr)
        kill (*victim);
}

SamplerEngine::Voice* SamplerEngine::startVoice (const InstrumentMap& srcMap, const Layer& layer, int note, int velocity,
                                                 float extraGain, bool isRelease, int variation, juce::uint32 eventId,
                                                 float glideFrom, bool hasGlide, int channel)
{
    auto* vp = allocateVoice();
    auto& v = *vp;

    v.map = &srcMap;
    ++srcMap.voiceRefs;
    v.layer = &layer;
    const auto which = (size_t) juce::jlimit (0, (int) layer.samples.size() - 1, variation);
    v.sample = layer.samples[which].get();
    v.region = &layer.regions[which];
    v.variation = (int) which;
    v.note = note;
    v.velocity = velocity;
    v.order = ++voiceOrder;
    v.eventId = eventId;
    v.isRelease = isRelease;
    v.channel = channel;
    v.begun = false;
    v.untilLookAhead = 0;
    v.bank = nullptr;
    v.keyDown = ! isRelease;
    v.killing = false;
    v.killGain = 1.0f;
    v.direction = 1;
    v.level = 0;

    // Release samples always play through once; otherwise the Playback Mode applies.
    const auto& eng = engineOf (layer);
    v.mode = isRelease ? PlayMode::oneShot : (PlayMode) eng.playMode;
    const int numSlices = v.region->slices.empty() ? 16 : (int) v.region->slices.size();
    v.sliceIndex = ((note - layer.root) % numSlices + numSlices) % numSlices;
    v.rateScale = v.sample->sampleRate / sampleRate;

    // Slices play at the sample's own pitch: the key picks the slice, not the pitch.
    v.targetSemis = v.mode == PlayMode::slice ? 0.0f : semitonesFor (layer, note);
    v.semis = hasGlide ? glideFrom : v.targetSemis;
    v.glideStep = hasGlide ? (v.targetSemis - v.semis) / (float) juce::jmax (1.0, layer.glideMs * 0.001 * sampleRate) : 0.0f;

    const auto vn = (float) velocity / 127.0f;
    const auto velGain = (1.0f - layer.velToVol) + layer.velToVol * vn * vn;
    const auto g = layer.gain * layer.normalizeGain * velGain * layer.zoneGain (note, velocity) * extraGain;
    v.gainL = g * layer.panL;
    v.gainR = g * layer.panR;

    const auto& envs = envsOf (layer);
    for (auto [env, p] : { std::pair { &v.env, &envs.env[0] }, { &v.env2, &envs.env[1] }, { &v.env3, &envs.env[2] },
                           { &v.commonEnv2, &bp.envs.env[1] }, { &v.commonEnv3, &bp.envs.env[2] } })
    {
        env->setSampleRate (sampleRate);
        env->setParameters (*p);
        env->reset();
        env->noteOn();
    }

    // The group's fader and the note's own expression start where they are now
    v.mixL = v.mixR = 1.0f;
    if (juce::isPositiveAndBelow (layer.mixGroup, (int) srcMap.mix.size()))
    {
        v.mixL = srcMap.mix[(size_t) layer.mixGroup].gainL;
        v.mixR = srcMap.mix[(size_t) layer.mixGroup].gainR;
    }
    v.noteBend = channel > 0 ? mpe.get (channel).bendSemitones : 0.0f;

    updateRegion (v);
    startModulation (v);   // also gives the sample-start modulation for this note
    v.pos = v.regionStart + juce::jlimit (0.0, 0.999, (double) v.startMod) * (v.regionEnd - v.regionStart);
    v.grainHead = v.regionStart + eng.grnPos * (v.regionEnd - v.regionStart);
    v.untilNextGrain = 0;
    v.stretch = v.mode == PlayMode::granular ? 0 : eng.stretchMode;
    v.timeInc = timeStep (v, eng);
    v.hasPrevGrain = false;
    for (auto& gr : v.grains)
        gr.active = false;

    v.active = true;
    return vp;
}

void SamplerEngine::retarget (Voice& v, int note, int velocity)
{
    v.note = note;
    v.velocity = velocity;
    v.keyDown = true;
    v.targetSemis = v.mode == PlayMode::slice ? 0.0f : semitonesFor (*v.layer, note);
    if (v.layer->glideMs > 0)
        v.glideStep = (v.targetSemis - v.semis) / (float) juce::jmax (1.0, v.layer->glideMs * 0.001 * sampleRate);
    else
    {
        v.semis = v.targetSemis;
        v.glideStep = 0;
    }
}

void SamplerEngine::kill (Voice& v)
{
    v.killing = true;
}

void SamplerEngine::freeVoice (Voice& v)
{
    if (v.map != nullptr)
        --v.map->voiceRefs;
    v.map = nullptr;
    v.active = false;
    v.killing = false;
}

// =====================================================================================
// rendering
// =====================================================================================
void SamplerEngine::updateRegion (Voice& v) const
{
    const auto len = (double) v.sample->length;
    // Each sample (and round-robin variation) has its own points
    const auto& r = *v.region;
    auto s = juce::jlimit (0.0, len, (double) r.start * len);
    auto e = juce::jlimit (0.0, len, (double) r.end * len);
    if (e < s)
        std::swap (s, e);
    if (e - s < 16.0)
        e = juce::jmin (len, s + 16.0);

    if (v.mode == PlayMode::slice)
    {
        if (r.slices.empty())
        {
            const auto sliceLen = (e - s) / 16.0;
            v.regionStart = s + v.sliceIndex * sliceLen;
            v.regionEnd = v.regionStart + sliceLen;
        }
        else
        {
            const auto k = (size_t) juce::jmin (v.sliceIndex, (int) r.slices.size() - 1);
            v.regionStart = juce::jlimit (s, e - 16.0, r.slices[k] * len);
            v.regionEnd = k + 1 < r.slices.size() ? juce::jlimit (v.regionStart + 16.0, e, r.slices[k + 1] * len) : e;
        }
    }
    else
    {
        v.regionStart = s;
        v.regionEnd = e;
    }

    // Loop points sit inside the start/end region.
    auto ls = juce::jlimit (s, e, (double) r.loopStart * len);
    auto le = juce::jlimit (s, e, (double) r.loopEnd * len);
    if (le < ls)
        std::swap (ls, le);
    v.loopStart = ls;
    v.loopEnd = le;
    v.loopValid = le - ls >= 32.0;
    // The crossfade reads audio from before the loop start, so it can't be longer than that.
    v.xfadeLen = juce::jmin ((double) engineOf (*v.layer).loopXfadeMs * 0.001 * v.sample->sampleRate, (le - ls) * 0.5, ls);
}

bool SamplerEngine::window (const SampleData& s, int first, int num, const float*& a, const float*& b) noexcept
{
    if (s.paged != nullptr)
    {
        // The frames either side of a page are stored with it, so the page of the middle frame has them all
        const int middle = juce::jlimit (0, s.length - 1, first + num / 2);
        const int page = middle / PagedAudio::pageFrames;
        const float* data = s.paged->pages[(size_t) page].load();
        if (data == nullptr && streamer != nullptr)
        {
            if (offline)
            {
                streamer->waitFor (s, page);
                data = s.paged->pages[(size_t) page].load();
            }
            else
                streamer->request (s, page);
        }
        const int offset = first - page * PagedAudio::pageFrames + PagedAudio::guard;
        if (data == nullptr || offset < 0 || offset + num > PagedAudio::stride)
        {
            missedReads = true;
            return false;
        }
        a = data + offset;
        b = s.channels > 1 ? a + PagedAudio::stride : a;
        return true;
    }

    a = s.audio.getReadPointer (0);
    b = s.channels > 1 ? s.audio.getReadPointer (1) : a;
    if (first >= 0 && first + num <= s.length)
    {
        a += first;
        b += first;
        return true;
    }
    // Over an end of the file: hold the first or last sample
    const float* source[2] { a, b };
    for (int ch = 0; ch < s.channels; ++ch)
        for (int i = 0; i < num; ++i)
            edge[ch][i] = source[ch][juce::jlimit (0, s.length - 1, first + i)];
    a = edge[0];
    b = s.channels > 1 ? edge[1] : a;
    return true;
}

void SamplerEngine::read (const SampleData& s, const Interpolator::Bank* bank, double pos, float& l, float& r) noexcept
{
    const auto i = (int) std::floor (pos);
    const auto f = (float) (pos - i);
    const float *a, *b;

    if (bank == nullptr)
    {
        // 4-point Hermite interpolation: for grains, where there are many at once
        if (! window (s, i - 1, 4, a, b)) { l = r = 0; return; }
        auto hermite = [f] (const float* x)
        {
            const auto c1 = 0.5f * (x[2] - x[0]);
            const auto c2 = x[0] - 2.5f * x[1] + 2.0f * x[2] - 0.5f * x[3];
            const auto c3 = 0.5f * (x[3] - x[0]) + 1.5f * (x[1] - x[2]);
            return ((c3 * f + c2) * f + c1) * f + x[1];
        };
        l = hermite (a);
        r = b == a ? l : hermite (b);
        return;
    }

    const int taps = bank->taps;
    if (! window (s, i - (taps / 2 - 1), taps, a, b)) { l = r = 0; return; }
    alignas (32) float w[Interpolator::maxTaps];
    Interpolator::weights (*bank, f, w);
    l = Interpolator::apply (w, a, taps);
    r = b == a ? l : Interpolator::apply (w, b, taps);
}

// ---------- long files: asking for what comes next ----------
bool SamplerEngine::isHere (const SampleData& s, double pos) const noexcept
{
    if (s.paged == nullptr || offline)
        return true;
    const int page = juce::jlimit (0, s.length - 1, (int) pos) / PagedAudio::pageFrames;
    return s.paged->pages[(size_t) page].load() != nullptr;
}

void SamplerEngine::askFor (const SampleData& s, double from, double to) noexcept
{
    const int first = juce::jlimit (0, s.length - 1, (int) from) / PagedAudio::pageFrames;
    const int last = juce::jlimit (0, s.length - 1, (int) to) / PagedAudio::pageFrames;
    for (int page = first; page <= juce::jmin (last, first + 64); ++page)
        streamer->request (s, page);
}

void SamplerEngine::lookAhead (Voice& v) noexcept
{
    const auto& s = *v.sample;
    const bool stretched = v.stretch != 0 && v.mode != PlayMode::granular;
    const auto speed = std::abs (stretched ? v.timeInc : v.inc);
    const auto margin = 0.03 * s.sampleRate;
    const auto reach = juce::jmax ((double) PagedAudio::pageFrames, 0.7 * sampleRate * speed);

    if (v.mode == PlayMode::granular)
    {
        const auto region = v.regionEnd - v.regionStart;
        const auto centre = v.grainHead + (double) v.grainPosOffset * region;
        const auto half = 0.5 * v.grainSpray * region + engineOf (*v.layer).grnSizeMs * v.grainSizeMul * 0.001 * sampleRate * speed;
        askFor (s, juce::jmax (v.regionStart - margin, centre - half), juce::jmin (v.regionEnd + margin, centre + half + 0.7 * s.sampleRate));
        return;
    }
    const bool loops = v.loopValid && (v.mode == PlayMode::loop || v.mode == PlayMode::pingPong);
    if (v.mode == PlayMode::pingPong && v.direction < 0)
    {
        askFor (s, juce::jmax (v.loopStart, v.pos - reach) - margin, v.pos + margin);
        return;
    }
    const auto end = loops ? v.loopEnd : v.regionEnd;
    askFor (s, v.pos - margin, juce::jmin (end, v.pos + reach) + margin);
    if (loops && v.mode == PlayMode::loop && v.pos + reach > end)
        askFor (s, v.loopStart - v.xfadeLen - margin, juce::jmin (end, v.loopStart + reach - (end - v.pos)));
}

double SamplerEngine::timeStep (const Voice& v, const LayerEngine& e) const noexcept
{
    // Tempo Sync: as many of the recording's beats per second as the host plays
    if (e.tempoSync && tempo > 0)
        if (const auto frames = v.region->framesPerBeat (v.pos / juce::jmax (1, v.sample->length), v.sample->length, v.sample->sampleRate); frames > 0)
            return juce::jlimit (0.02, 32.0, frames * tempo / 60.0 / sampleRate * e.speed);
    return v.rateScale * e.speed;
}

void SamplerEngine::triggerGrain (Voice& v)
{
    for (auto& g : v.grains)
    {
        if (g.active)
            continue;
        const auto region = v.regionEnd - v.regionStart;
        const auto spray = (double) v.grainSpray * region * (random.nextDouble() - 0.5);
        const auto pitch = v.grainPitchRnd > 0 ? std::exp2 ((random.nextFloat() * 2.0f - 1.0f) * v.grainPitchRnd / 12.0f) : 1.0f;
        g.inc = v.inc * pitch;
        g.length = juce::jmax (8, (int) (engineOf (*v.layer).grnSizeMs * v.grainSizeMul * 0.001 * sampleRate));
        // Centre the grain on the chosen position (modulation can move it)
        const auto centre = v.grainHead + (double) v.grainPosOffset * region + spray;
        g.pos = juce::jlimit (v.regionStart, v.regionEnd, centre) - g.inc * g.length * 0.5;
        g.pos = juce::jmax (0.0, g.pos);
        if (! isHere (*v.sample, g.pos) || ! isHere (*v.sample, g.pos + g.inc * g.length))
        {
            askFor (*v.sample, g.pos, g.pos + g.inc * g.length);
            v.untilNextGrain = 64;   // not in memory yet: try another place in a moment
            return;
        }
        g.age = 0;
        g.active = true;
        return;
    }
}

// ---------- Stretch (WSOLA) and Formant (PSOLA) ----------
// Both play the sound as overlapping Hann-windowed grains while the play head (v.pos) moves at the
// speed. Stretch: 60 ms grains at 50 % overlap, each read at the pitch, placed where the waveform best
// continues the previous grain (so pitch changes without changing length). Formant: grains two pitch
// periods long, read at the original rate (times the Formant shift) and started once per *output*
// period, so the pitch changes while the spectral envelope (formants) stays put.
double SamplerEngine::bestMatch (const SampleData& s, double target, double reference, int reach, int length) noexcept
{
    const int n = s.length;
    const int ref = (int) reference, base = (int) target;
    if (ref < 0 || ref + length >= n)
        return target;
    double best = target, bestScore = -1.0e30;

    // The stretch around the target and the piece to match it with
    const float *around, *piece;
    if (s.paged == nullptr)
    {
        around = s.audio.getReadPointer (0) + (base - reach);   // only read inside the file, see below
        piece = s.audio.getReadPointer (0) + ref;
    }
    else
    {
        length = juce::jmin (length, scratchFrames / 4);
        reach = juce::jmin (reach, scratchFrames / 4);
        if (! s.copy (0, base - reach, 2 * reach + length + 1, scratch.data()) || ! s.copy (0, ref, length, scratch.data() + scratchFrames))
            return target;
        around = scratch.data();
        piece = scratch.data() + scratchFrames;
    }

    for (int off = -reach; off <= reach; off += 2)
    {
        const int c = base + off;
        if (c < 0 || c + length >= n)
            continue;
        const auto* d = around + (off + reach);
        double dot = 0, energy = 1.0e-9;
        for (int k = 0; k < length; k += 2)
        {
            dot += (double) d[k] * piece[k];
            energy += (double) d[k] * d[k];
        }
        const auto score = dot / std::sqrt (energy);
        if (score > bestScore) { bestScore = score; best = c; }
    }
    return best;
}

void SamplerEngine::startStretchGrain (Voice& v, const SampleData& s)
{
    Grain* g = nullptr;
    for (auto& candidate : v.grains)
        if (! candidate.active) { g = &candidate; break; }
    if (g == nullptr)
        return;

    const auto fileRate = s.sampleRate;
    if (v.stretch == 1)
    {
        const int length = juce::jmax (64, (int) (0.06 * sampleRate));
        const int hop = length / 2;
        auto start = v.pos;
        if (v.hasPrevGrain)
        {
            // Where the previous grain's content naturally continues, searched for near the play head
            const auto natural = v.prevGrainStart + hop * v.inc;
            start = bestMatch (s, v.pos, natural, (int) (0.008 * fileRate), (int) (0.006 * fileRate));
        }
        *g = { true, juce::jmax (0.0, start), v.inc, 0, length, 1.0f };
        v.prevGrainStart = g->pos;
        v.hasPrevGrain = true;
        v.untilNextGrain = hop;
        return;
    }

    // Formant (PSOLA)
    auto period = s.periodSamples > 0 ? (double) s.periodSamples
                                       : fileRate / juce::MidiMessage::getMidiNoteInHertz (v.layer->root);
    period = juce::jlimit (fileRate / 2000.0, fileRate / 30.0, period);
    const auto readInc = v.rateScale * engineOf (*v.layer).formantRatio;   // formants move with this, not with pitch
    const int length = juce::jmax (16, (int) (2.0 * period / readInc));
    const auto spacing = juce::jmax (1.0, period / v.inc);            // one output period at the played pitch

    auto start = v.pos - period;
    if (v.hasPrevGrain)
    {
        // Stay a whole number of periods from the previous grain (keeps the waveform in phase), then refine
        const auto k = std::round ((start - v.prevGrainStart) / period);
        start = v.prevGrainStart + k * period;
        if (std::abs (k) > 0.5)
            start = bestMatch (s, start, v.prevGrainStart, juce::jmin (64, (int) (period / 4)), juce::jmin (128, (int) period));
    }
    const auto gain = juce::jlimit (0.15f, 2.0f, (float) (2.0 * spacing / length));
    *g = { true, juce::jmax (0.0, start), readInc, 0, length, gain };
    v.prevGrainStart = g->pos;
    v.hasPrevGrain = true;
    v.untilNextGrain = juce::jmax (1, (int) std::round (spacing));
}

void SamplerEngine::stretchFrame (Voice& v, const SampleData& s, float& l, float& r)
{
    if (--v.untilNextGrain <= 0)
        startStretchGrain (v, s);
    l = r = 0;
    const auto last = (double) s.length - 1;
    for (auto& g : v.grains)
    {
        if (! g.active)
            continue;
        const auto w = hann ((float) g.age / (float) g.length) * g.gain;
        float a, b;
        read (s, v.bank, g.pos, a, b);
        l += a * w;
        r += b * w;
        g.pos += g.inc;
        if (++g.age >= g.length || g.pos >= last)
            g.active = false;
    }
}

void SamplerEngine::startModulation (Voice& v)
{
    v.env1Value = v.env2Value = v.env3Value = v.commonEnv2Value = v.commonEnv3Value = 0;
    v.age = 0;
    v.samplesSinceMod = 0;
    const auto& lfos = lfosOf (*v.layer);
    for (size_t i = 0; i < 4; ++i)
    {
        v.lfos[i] = { (double) lfos.lfo[i].phase, 0.0f, random.nextFloat() * 2.0f - 1.0f };
        v.commonLfos[i] = { (double) bp.lfos.lfo[i].phase, 0.0f, random.nextFloat() * 2.0f - 1.0f };
    }
    v.filter.reset();
    v.filterFresh = true;
    updateModulation (v, 0);
}

void SamplerEngine::updateModulation (Voice& v, int rampSamples)
{
    // LFOs: free-running per voice from the note start, with a fade-in. The layer's own (or the
    // instrument's), and the instrument's separately when the layer has its own.
    const auto elapsed = (double) v.samplesSinceMod;
    v.samplesSinceMod = 0;
    auto runLfos = [&] (const LayerLfos& set, Voice::LfoState* states)
    {
        for (size_t i = 0; i < 4; ++i)
        {
            const auto& p = set.lfo[i];
            auto& st = states[i];
            const auto before = st.phase;
            st.phase += p.rate * elapsed / sampleRate;
            if (std::floor (st.phase) != std::floor (before))
                st.held = random.nextFloat() * 2.0f - 1.0f;
            const auto u = (float) (st.phase - std::floor (st.phase));
            const auto fade = p.fadeMs > 0 ? (float) juce::jmin (1.0, v.age / (p.fadeMs * 0.001 * sampleRate)) : 1.0f;
            st.value = lfoShape (p.shape, u, st.held) * p.depth * fade;
        }
    };
    const bool ownLfos = v.layer->lfos.own, ownEnvs = v.layer->envs.own;
    runLfos (lfosOf (*v.layer), v.lfos);
    if (ownLfos)
        runLfos (bp.lfos, v.commonLfos);

    // The note's own expression: from its MPE channel, or its key's pressure (or the channel's)
    {
        const auto& e = mpe.get (v.channel);
        const auto pressure = v.channel > 0 ? e.pressure : juce::jmax (polyPressure[(size_t) juce::jlimit (0, 127, v.note)], aftertouch);
        const auto a = rampSamples > 0 ? 1.0f - std::exp (-(float) rampSamples / (0.004f * (float) sampleRate)) : 1.0f;
        v.pressure += a * (pressure - v.pressure);
        v.slide += a * ((v.channel > 0 ? e.slide : 0.5f) - v.slide);
        v.noteBend += a * ((v.channel > 0 ? e.bendSemitones : 0.0f) - v.noteBend);
    }

    // Sum the routes into each target: global part (this block) + this voice's sources
    std::array<float, Mod::numTargets> mod = globalMod;
    std::array<float, Mod::numSources> source {};
    source[Mod::env1] = v.env1Value;
    source[Mod::env2] = v.env2Value;
    source[Mod::env3] = v.env3Value;
    for (int i = 0; i < 4; ++i)
        source[(size_t) (Mod::lfo1 + i)] = v.lfos[i].value;
    source[Mod::velocity] = (float) v.velocity / 127.0f;
    source[Mod::key] = (float) (v.note - 60) / 60.0f;
    source[Mod::notePressure] = v.pressure;
    source[Mod::noteSlide] = v.slide;
    source[Mod::cenv2] = ownEnvs ? v.commonEnv2Value : v.env2Value;
    source[Mod::cenv3] = ownEnvs ? v.commonEnv3Value : v.env3Value;
    for (int i = 0; i < 4; ++i)
        source[(size_t) (Mod::clfo1 + i)] = ownLfos ? v.commonLfos[i].value : v.lfos[i].value;
    for (const auto& r : v.map->routes)
        if (! Mod::isGlobal (r.source) && r.target >= 0)
            mod[(size_t) r.target] += source[(size_t) r.source] * r.amount;
    // This layer's own routes (global sources use this block's values)
    for (int k = Mod::macro1; k <= Mod::aftertouch; ++k)
        source[(size_t) k] = globalSource[(size_t) k];
    for (const auto& r : v.layer->routes)
        mod[(size_t) r.target] += source[(size_t) r.source] * r.amount;

    v.pitchMod = mod[Mod::pitch] * pitchRangeSemis;
    v.volumeMod = juce::jlimit (0.0f, 4.0f, 1.0f + mod[Mod::volume]);
    const auto pan = juce::jlimit (-1.0f, 1.0f, mod[Mod::pan]);
    v.panModL = juce::jmin (1.0f, 1.0f - pan);
    v.panModR = juce::jmin (1.0f, 1.0f + pan);
    v.startMod = mod[Mod::start];
    v.grainPosOffset = mod[Mod::grainPos];
    v.grainSizeMul = std::exp2 (mod[Mod::grainSize] * grainScaleOctaves);
    v.grainDensityMul = std::exp2 (mod[Mod::grainDensity] * grainScaleOctaves);
    const auto& eng = engineOf (*v.layer);
    v.grainSpray = juce::jlimit (0.0f, 1.0f, eng.grnSpray + mod[Mod::grainSpray]);
    v.grainPitchRnd = juce::jmax (0.0f, eng.grnPitchRnd + mod[Mod::grainPitchRnd] * grainPitchRndRange);

    // Filter (the layer's own or the instrument's): the knobs (smoothed, in octaves), Env 2 through
    // Env Amt, plus routed modulation
    const auto& flt = filterOf (*v.layer);
    const auto knobOct = std::log2 (juce::jmax (20.0f, flt.cutoff));
    if (v.filterFresh)
    {
        v.cutoffOct = knobOct;
        v.resoSmoothed = flt.reso;
        v.filterFresh = false;
    }
    else
    {
        const auto a = 1.0f - std::exp (-(float) juce::jmax (1, rampSamples) / (0.01f * (float) sampleRate));
        v.cutoffOct += a * (knobOct - v.cutoffOct);
        v.resoSmoothed += a * (flt.reso - v.resoSmoothed);
    }
    const auto octaves = v.cutoffOct + v.env2Value * flt.envAmt * envAmtOctaves + mod[Mod::cutoff] * cutoffRangeOctaves;
    v.filter.setTargets (flt.type, std::exp2 (octaves), v.resoSmoothed + mod[Mod::reso],
                         flt.driveDb + mod[Mod::drive] * driveRangeDb, rampSamples);

    v.shown = { std::exp2 (juce::jlimit (4.0f, 15.0f, octaves)), (v.resoSmoothed + mod[Mod::reso]) * 100.0f, flt.driveDb + mod[Mod::drive] * driveRangeDb,
                (eng.grnPos + v.grainPosOffset) * 100.0f, eng.grnSizeMs * v.grainSizeMul, eng.grnDensity * v.grainDensityMul,
                v.grainSpray * 100.0f, v.grainPitchRnd, eng.tuneSemis + v.pitchMod + v.noteBend };
}

void SamplerEngine::renderVoice (Voice& v, int start, int num)
{
    if (! v.active)
        return;

    // A note whose first page hasn't arrived starts a little later rather than with a hole
    if (! v.begun)
    {
        if (v.sample->paged != nullptr && streamer != nullptr)
        {
            lookAhead (v);
            if (! isHere (*v.sample, v.mode == PlayMode::granular ? v.grainHead : v.pos))
                return;
        }
        v.begun = true;
    }

    auto* out = outputs[(size_t) juce::jlimit (0, numAuxOutputs, v.layer->output)];
    if (out == nullptr)
        out = outputs[0];
    auto* outL = out->getWritePointer (0, start);
    auto* outR = out->getWritePointer (out->getNumChannels() > 1 ? 1 : 0, start);
    const bool stereoOut = out->getNumChannels() > 1;
    const auto& smp = *v.sample;
    const bool stereoSample = smp.channels > 1;
    const auto killStep = (float) (1.0 / (killSeconds * sampleRate));
    const auto endFade = endFadeSeconds * smp.sampleRate;

    // Granular: the cloud is normalised by how many grains overlap
    const auto& eng = engineOf (*v.layer);
    const auto overlap = eng.grnDensity * eng.grnSizeMs * 0.001f;
    const auto grainNorm = 1.0f / std::sqrt (juce::jmax (1.0f, overlap));
    const auto freezePos = v.regionStart + eng.grnPos * (v.regionEnd - v.regionStart);

    // The group's fader, from the newest map, reached over this stretch
    float mixL = 1, mixR = 1;
    if (v.map == map && juce::isPositiveAndBelow (v.layer->mixGroup, (int) map->mix.size()))
    {
        mixL = map->mix[(size_t) v.layer->mixGroup].gainL;
        mixR = map->mix[(size_t) v.layer->mixGroup].gainR;
    }
    else if (map != nullptr)
    {
        // Started from an older version of the instrument: find its group by name
        mixL = v.mixL;
        mixR = v.mixR;
        const auto key = v.map->mix[(size_t) v.layer->mixGroup].key;
        for (const auto& g : map->mix)
            if (g.key == key) { mixL = g.gainL; mixR = g.gainR; }
    }
    const auto mixStep = 1.0f / juce::jmax (1.0f, (float) (0.01 * sampleRate));

    for (int i = 0; i < num; ++i)
    {
        // Pitch, glide and modulation, every few samples
        if (v.samplesSinceMod >= pitchChunk || i == 0)
        {
            if (v.glideStep != 0.0f)
            {
                v.semis += v.glideStep * (float) juce::jmax (1, v.samplesSinceMod);
                if ((v.glideStep > 0 && v.semis >= v.targetSemis) || (v.glideStep < 0 && v.semis <= v.targetSemis))
                {
                    v.semis = v.targetSemis;
                    v.glideStep = 0;
                }
            }
            updateModulation (v, pitchChunk);
            const auto tuned = tuning.isActive() && v.mode != PlayMode::slice ? tuning.getPitch ((float) v.note) - (float) v.note : 0.0f;
            v.inc = v.rateScale * std::exp2 ((v.semis + tuned + eng.tuneSemis + pitchBendSemis + v.noteBend + v.pitchMod) / 12.0f);
            v.timeInc = timeStep (v, eng);
            v.bank = highQuality ? &Interpolator::get().bankFor (v.stretch == 2 ? v.rateScale * eng.formantRatio : v.inc) : nullptr;
            if (smp.paged != nullptr && streamer != nullptr && (v.untilLookAhead -= pitchChunk) <= 0)
            {
                v.untilLookAhead = 1024;
                lookAhead (v);
            }
        }

        float l = 0, r = 0;
        bool finished = false;
        // Resample: the read position moves at the pitch increment. Stretch / Formant: it moves at
        // the speed (time), and grains supply the pitch.
        const bool stretched = v.stretch != 0 && v.mode != PlayMode::granular;
        const auto step = stretched ? v.timeInc : v.inc;
        auto frame = [&] (double at)
        {
            if (stretched) { stretchFrame (v, smp, l, r); return; }
            read (smp, v.bank, at, l, r);
        };

        switch (v.mode)
        {
            case PlayMode::oneShot:
            case PlayMode::slice:
            {
                if (v.pos >= v.regionEnd) { finished = true; break; }
                const auto fade = (float) juce::jmin (1.0, (v.regionEnd - v.pos) / endFade);
                frame (v.pos);
                l *= fade;
                r *= fade;
                v.pos += step;
                break;
            }

            case PlayMode::loop:
            {
                if (! v.loopValid)
                {
                    // No usable loop: behave like a one-shot that stops at the end
                    if (v.pos >= v.regionEnd) { finished = true; break; }
                    frame (v.pos);
                    v.pos += step;
                    break;
                }
                const auto loopLen = v.loopEnd - v.loopStart;
                if (v.pos >= v.loopEnd)
                    v.pos = v.loopStart + std::fmod (v.pos - v.loopStart, loopLen);

                frame (v.pos);

                // Equal-power crossfade into the audio just before the loop start
                // (stretched playback doesn't need it: overlapping grains already blend across the seam)
                if (! stretched && v.xfadeLen > 1.0 && v.pos > v.loopEnd - v.xfadeLen)
                {
                    const auto t = (float) ((v.pos - (v.loopEnd - v.xfadeLen)) / v.xfadeLen);
                    const auto a = std::cos (t * juce::MathConstants<float>::halfPi);
                    const auto b = std::sin (t * juce::MathConstants<float>::halfPi);
                    float otherL, otherR;
                    read (smp, v.bank, v.pos - loopLen, otherL, otherR);
                    l = l * a + otherL * b;
                    r = r * a + otherR * b;
                }
                v.pos += step;
                break;
            }

            case PlayMode::pingPong:
            {
                if (! v.loopValid && v.pos >= v.regionEnd) { finished = true; break; }
                frame (v.pos);
                v.pos += step * v.direction;
                if (v.loopValid)
                {
                    if (v.direction > 0 && v.pos >= v.loopEnd)
                    {
                        v.pos = juce::jmax (v.loopStart, v.loopEnd - (v.pos - v.loopEnd));
                        v.direction = -1;
                    }
                    else if (v.direction < 0 && v.pos <= v.loopStart)
                    {
                        v.pos = juce::jmin (v.loopEnd, v.loopStart + (v.loopStart - v.pos));
                        v.direction = 1;
                    }
                }
                break;
            }

            case PlayMode::granular:
            {
                if (--v.untilNextGrain <= 0)
                {
                    const auto interval = sampleRate / (eng.grnDensity * v.grainDensityMul);
                    v.untilNextGrain = juce::jmax (1, (int) (interval * (0.75 + 0.5 * random.nextDouble())));
                    triggerGrain (v);
                }
                for (auto& g : v.grains)
                {
                    if (! g.active)
                        continue;
                    const auto w = hann ((float) g.age / (float) g.length);
                    float a, b;
                    read (smp, nullptr, g.pos, a, b);
                    l += a * w;
                    r += b * w;
                    g.pos += g.inc;
                    if (++g.age >= g.length || g.pos >= smp.length)
                        g.active = false;
                }
                l *= grainNorm;
                r *= grainNorm;

                // Freeze holds the cloud at Grain Position; otherwise it drifts through the region in real time.
                if (eng.grnFreeze)
                    v.grainHead = freezePos;
                else
                {
                    v.grainHead += v.rateScale;
                    if (v.grainHead >= v.regionEnd)
                        v.grainHead = v.regionStart + std::fmod (v.grainHead - v.regionStart, juce::jmax (1.0, v.regionEnd - v.regionStart));
                }
                break;
            }
        }

        if (finished)
        {
            freeVoice (v);
            return;
        }

        // ---- filter (with drive) and modulated pan ----
        v.filter.process (l, r, stereoSample);
        if (! stereoSample)
            r = l;
        v.mixL += juce::jlimit (-mixStep, mixStep, mixL - v.mixL);
        v.mixR += juce::jlimit (-mixStep, mixStep, mixR - v.mixR);
        l *= v.panModL * v.mixL;
        r *= v.panModR * v.mixR;

        v.env2Value = v.env2.getNextSample();
        v.env3Value = v.env3.getNextSample();
        if (v.layer->envs.own)
        {
            v.commonEnv2Value = v.commonEnv2.getNextSample();
            v.commonEnv3Value = v.commonEnv3.getNextSample();
        }
        ++v.samplesSinceMod;
        v.age += 1.0;

        v.env1Value = v.env.getNextSample();
        auto gain = v.env1Value * v.volumeMod;
        if (v.killing)
        {
            v.killGain -= killStep;
            if (v.killGain <= 0.0f)
            {
                freeVoice (v);
                return;
            }
            gain *= v.killGain;
        }

        if (stereoOut)
        {
            outL[i] += l * gain * v.gainL;
            outR[i] += r * gain * v.gainR;
        }
        else
        {
            outL[i] += 0.5f * (l * v.gainL + r * v.gainR) * gain;
        }
        v.level = gain * juce::jmax (v.gainL, v.gainR);

        if (! v.env.isActive())
        {
            freeVoice (v);
            return;
        }
    }
}
