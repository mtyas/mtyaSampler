// Offline checks of the whole processor (engine + FX + buses + state), using the real plugin code.
// Build and run: cmake --build <build dir> --target mtyaPluginTests, then run the executable.

#include "../Source/PluginProcessor.h"
#include "../Source/SampleTools.h"
#include "../Source/UiResources.h"
#include <iostream>

namespace
{
    int failures = 0;
    void check (bool ok, const juce::String& what)
    {
        std::cout << (ok ? "  ok    " : "  FAIL  ") << what << std::endl;
        if (! ok) ++failures;
    }

    // Runs `seconds` of audio with a note held from the start; returns the main output's peak
    float play (MtyaSamplerProcessor& p, juce::AudioBuffer<float>& buffer, double seconds, bool withNote = true)
    {
        juce::MidiBuffer midi;
        if (withNote)
            midi.addEvent (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 100), 0);
        float peak = 0;
        for (int done = 0; done < (int) (seconds * 48000); done += 256)
        {
            buffer.clear();
            p.processBlock (buffer, midi);
            midi.clear();
            peak = juce::jmax (peak, buffer.getMagnitude (0, 0, 256));
        }
        return peak;
    }
}

int main()
{
    juce::ScopedJuceInitialiser_GUI juce;
    std::unique_ptr<juce::AudioProcessor> plugin (createPluginFilter());
    auto& p = dynamic_cast<MtyaSamplerProcessor&> (*plugin);

    std::cout << "Processor" << std::endl;
    check (p.getBusCount (false) == 4 && ! p.getBus (false, 1)->isEnabled(), "main output plus Bus 2-4, which start switched off");

    // Switch on Bus 2 as a host would
    auto layout = p.getBusesLayout();
    layout.getChannelSet (false, 1) = juce::AudioChannelSet::stereo();
    check (p.setBusesLayout (layout), "a host can switch Bus 2 on");

    p.prepareToPlay (48000, 256);
    juce::AudioBuffer<float> buffer (juce::jmax (p.getTotalNumInputChannels(), p.getTotalNumOutputChannels()), 256);
    check (juce::JSON::parse (p.getInstrumentJson())["layers"].size() == 0 && p.presets.name == "Init", "it starts empty: no layers, no samples");
    check (play (p, buffer, 0.2) == 0.0f, "and silent");
    p.setInstrumentJson (UiResources::getText ("demo-layers.json"), false);
    juce::Thread::sleep (300);   // the loader thread builds the demo instrument

    const auto peak = play (p, buffer, 0.5);
    check (peak > 0.01f && std::isfinite (peak), "the demo instrument plays through engine, FX and master (peak " + juce::String (peak, 3) + ")");

    // Importing files
    {
        const auto dir = juce::File::createTempFile ("import");
        dir.createDirectory();
        const auto write = [&dir] (const juce::String& name)
        {
            juce::AudioBuffer<float> b (1, 4800);
            for (int i = 0; i < 4800; ++i) b.setSample (0, i, 0.5f * std::sin ((float) i * 0.05f));
            const auto f = dir.getChildFile (name);
            juce::WavAudioFormat wav;
            std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (new juce::FileOutputStream (f), 48000, 1, 16, {}, 0));
            w->writeFromAudioSampleBuffer (b, 0, 4800);
            return f;
        };
        const auto start = [] { return juce::JSON::parse (R"({"version":1,"layers":[]})"); };
        const auto vocal = write ("vocal.wav"), kick = write ("Kick.wav"), snare = write ("Snare.wav"), broken = dir.getChildFile ("broken.wav");
        broken.replaceWithText ("no audio");
        auto one = start();
        SampleTools::importFiles (one, { vocal }, "Test");
        check (one["layers"].size() == 1 && (int) one["layers"][0]["lo"] == 0 && (int) one["layers"][0]["hi"] == 127 && (int) one["layers"][0]["root"] == 60,
               "one file without a note name plays over the whole keyboard");
        auto kit = start();
        SampleTools::importFiles (kit, { kick, snare, broken }, "Test");
        check (kit["layers"].size() == 2 && (int) kit["layers"][0]["lo"] == 36 && (int) kit["layers"][1]["hi"] == 37, "several go on a key each, a broken one is left out");
        SampleTools::importFiles (kit, { kick, vocal }, "Test");
        check (kit["layers"].size() == 4 && (int) kit["layers"][2]["lo"] == 38, "and the next ones on the keys after them");
        auto none = start();
        check (SampleTools::importFiles (none, { broken }, "Test").startsWith ("Couldn't read") && none["layers"].size() == 0, "a broken file alone says so");
        dir.deleteRecursively();
    }

    // Route every layer to Bus 2: the main output goes quiet apart from effect tails
    auto inst = juce::JSON::parse (p.getInstrumentJson());
    for (auto& l : *inst["layers"].getArray())
        l.getDynamicObject()->setProperty ("output", "Bus 2");
    for (auto id : { "fx_reverb_on", "fx_delay_on", "fx_chorus_on" })
        p.apvts.getParameter (id)->setValueNotifyingHost (0.0f);
    p.setInstrumentJson (juce::JSON::toString (inst), false);
    juce::Thread::sleep (300);
    {
        juce::MidiBuffer off;
        off.addEvent (juce::MidiMessage::allNotesOff (1), 0);
        buffer.clear();
        p.processBlock (buffer, off);
    }
    play (p, buffer, 2.0, false);   // let the released notes and tails die away
    juce::MidiBuffer midi;
    midi.addEvent (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 100), 0);
    float mainPeak = 0, busPeak = 0;
    for (int i = 0; i < 40; ++i)
    {
        buffer.clear();
        p.processBlock (buffer, midi);
        midi.clear();
        auto main = p.getBusBuffer (buffer, false, 0), bus2 = p.getBusBuffer (buffer, false, 1);
        mainPeak = juce::jmax (mainPeak, main.getMagnitude (0, 256));
        busPeak = juce::jmax (busPeak, bus2.getMagnitude (0, 256));
    }
    check (busPeak > 0.01f && mainPeak < busPeak * 0.05f, "layers set to Bus 2 come out of Bus 2 (" + juce::String (busPeak, 3) + " vs main " + juce::String (mainPeak, 4) + ")");

    // State round trip: parameters, instrument (with routes and FX order) and the window size
    p.apvts.getParameter ("flt_cutoff")->setValueNotifyingHost (0.25f);
    inst.getDynamicObject()->setProperty ("fxOrder", juce::Array<juce::var> { "reverb", "sat", "crush", "chorus", "delay" });
    p.setInstrumentJson (juce::JSON::toString (inst), false);
    p.editorWidth = 1000;
    p.editorHeight = 719;
    juce::MemoryBlock state;
    p.getStateInformation (state);

    std::unique_ptr<juce::AudioProcessor> other (createPluginFilter());
    auto& q = dynamic_cast<MtyaSamplerProcessor&> (*other);
    q.setStateInformation (state.getData(), (int) state.getSize());
    const auto restored = juce::JSON::parse (q.getInstrumentJson());
    check (std::abs (q.apvts.getParameter ("flt_cutoff")->getValue() - 0.25f) < 1e-4f, "saved state restores parameters");
    check (restored["fxOrder"][0].toString() == "reverb" && restored["layers"][0]["output"].toString() == "Bus 2", "and the instrument with its FX order");
    check (q.editorWidth == 1000 && q.editorHeight == 719, "and the window size");

    std::cout << "Create page: MIDI auto-sampling" << std::endl;
    {
        const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("mtyaMidiTest");
        auto planFor = [&] (double holdSec)
        {
            return juce::JSON::parse (R"({ "settings": { "midi": true, "midiChannel": 2, "holdSec": )" + juce::String (holdSec) + R"(,
                "name": "MidiTest", "folder": )" + juce::JSON::toString (dir.getFullPathName()) + R"(, "thresholdDb": -42, "silenceMs": 300,
                "prerollMs": 20, "fadeMs": 20, "normalize": "off", "autoAdvance": true, "pitched": true, "input": "stereo", "voice": false },
              "timing": { "announceSec": 0.2, "toneSec": 1.5, "beatSec": 0.5, "countBeats": 3, "maxSec": 2 },
              "takes": [ { "note": 62, "rr": 0, "v": 0, "velocity": 90, "file": "t1.wav", "say": "" } ] })");
        };
        // Runs `seconds`, returning every MIDI event the plugin sent with its time in seconds
        auto runCollect = [&] (double seconds, std::vector<std::pair<double, juce::MidiMessage>>& events, double& clock)
        {
            for (int done = 0; done < (int) (seconds * 48000); done += 256)
            {
                juce::MidiBuffer m;
                buffer.clear();
                p.processBlock (buffer, m);
                for (const auto meta : m)
                    events.push_back ({ clock + meta.samplePosition / 48000.0, meta.getMessage() });
                clock += 256 / 48000.0;
            }
        };

        std::vector<std::pair<double, juce::MidiMessage>> events;
        double clock = 0;
        check ((bool) p.recorder.command ("start", planFor (0.5))["ok"], "a MIDI session starts");
        runCollect (1.2, events, clock);
        const auto on = std::find_if (events.begin(), events.end(), [] (auto& e) { return e.second.isNoteOn(); });
        const auto off = std::find_if (events.begin(), events.end(), [] (auto& e) { return e.second.isNoteOff(); });
        check (on != events.end() && on->second.getNoteNumber() == 62 && on->second.getChannel() == 2 && on->second.getVelocity() == 90,
               "it sends the take's note on channel 2 at velocity 90");
        check (on != events.end() && on->first > 0.15 && on->first < 0.3,
               "after the gap, with no tone or count-in (" + juce::String (on != events.end() ? on->first : -1.0, 2) + " s)");
        check (off != events.end() && on != events.end() && std::abs ((off->first - on->first) - 0.5) < 0.01,
               "and releases it after the hold time (" + juce::String (off != events.end() && on != events.end() ? off->first - on->first : -1.0, 3) + " s)");
        p.recorder.command ("stop", {});
        runCollect (0.1, events, clock);

        // Stopping while the note is held must release it
        events.clear();
        clock = 0;
        p.recorder.command ("start", planFor (5.0));
        runCollect (0.6, events, clock);
        p.recorder.command ("stop", {});
        runCollect (0.1, events, clock);
        const int ons = (int) std::count_if (events.begin(), events.end(), [] (auto& e) { return e.second.isNoteOn(); });
        const int offs = (int) std::count_if (events.begin(), events.end(), [] (auto& e) { return e.second.isNoteOff(); });
        check (ons == 1 && offs == 1, "stopping mid-note sends the note-off (no hanging notes)");

        // Normal sessions send nothing
        events.clear();
        auto quiet = planFor (0.5);
        quiet["settings"].getDynamicObject()->setProperty ("midi", false);
        p.recorder.command ("start", quiet);
        runCollect (1.5, events, clock);
        p.recorder.command ("stop", {});
        check (events.empty(), "a session without MIDI mode sends no MIDI");
        check (p.producesMidi(), "the plugin declares a MIDI output");
        dir.deleteRecursively();
    }

    std::cout << "Clean Init / new instrument" << std::endl;
    {
        // The preset browser
        {
            auto& pm = p.presets;
            auto file = [] (const char* path) { return PresetManager::folder().getChildFile (path); };
            auto item = [&] (const char* name) { const auto all = pm.list(); for (const auto& i : *all.getArray()) if (i["name"].toString() == name) return i; return juce::var(); };
            for (const char* name : { "One", "Two", "Three" }) pm.save (name, "Test Shelf");
            pm.save ("Four", "Other Shelf");
            check ((int) item ("Four")["used"] == 0 && (int) item ("One")["used"] == 3, "saved presets are among the last used, the newest first");
            pm.toggleFavourite (file ("Test Shelf/Two.mtyapreset"));
            check ((bool) item ("Two")["favourite"] && ! (bool) item ("One")["favourite"], "the star marks one preset");
            pm.group = "Test Shelf";
            juce::StringArray seen;
            for (int i = 0; i < 4; ++i) { pm.step (1); seen.add (pm.name); }
            bool within = seen.joinIntoString (" ") == "One Three Two One";
            for (int i = 0; i < 20; ++i) { const auto was = pm.name; pm.random(); within = within && pm.name != was && pm.category == "Test Shelf"; }
            check (within, "the arrows and Random stay within the group");
            pm.group = PresetManager::lastUsed;
            const auto before = pm.name;
            pm.step (1); pm.step (-1);
            check (pm.name == before && (int) item (before.toRawUTF8())["used"] == 0, "stepping through the last used presets keeps their order");
            pm.group = PresetManager::everything;
            check (! (bool) pm.rename (file ("Test Shelf/Two.mtyapreset"), "One", "Test Shelf")["ok"], "a preset can't take another one's name");
            pm.load (file ("Test Shelf/Two.mtyapreset"));
            check ((bool) pm.rename (file ("Test Shelf/Two.mtyapreset"), "Two B", "Other Shelf")["ok"] && pm.name == "Two B" && pm.category == "Other Shelf"
                       && (bool) item ("Two B")["favourite"] && ! file ("Test Shelf/Two.mtyapreset").existsAsFile(), "renamed and moved, it keeps its star");
            check (! (bool) pm.remove (juce::File::getSpecialLocation (juce::File::tempDirectory))["ok"], "nothing outside the presets can be deleted");
            for (const char* path : { "Test Shelf/One.mtyapreset", "Test Shelf/Three.mtyapreset", "Other Shelf/Two B.mtyapreset", "Other Shelf/Four.mtyapreset" })
                check ((bool) pm.remove (file (path))["ok"], juce::String ("deleted ") + path);
            check (pm.list().size() == 0 && pm.path.isEmpty(), "and nothing is left");
        }
        const auto r = p.presets.init ("My Synth");
        const auto fresh = juce::JSON::parse (p.getInstrumentJson());
        auto isOn = [&p] (const char* id) { return p.apvts.getRawParameterValue (id)->load() >= 0.5f; };
        check ((bool) r["ok"] && p.presets.name == "My Synth" && p.presets.path.isEmpty(), "a new instrument is named after the session and isn't saved yet");
        check (! isOn ("fx_sat_on") && ! isOn ("fx_crush_on") && ! isOn ("fx_chorus_on") && ! isOn ("fx_delay_on") && ! isOn ("fx_reverb_on"), "it has no effects on");
        check (fresh["layers"].size() == 0 && fresh["modRoutes"].isArray() && fresh["modRoutes"].size() == 0, "no layers and no modulation routes");
        check (p.apvts.getRawParameterValue ("flt_cutoff")->load() > 19000.0f && p.apvts.getRawParameterValue ("lfo1_depth")->load() == 0.0f
                 && p.apvts.getRawParameterValue ("macro1")->load() == 0.0f, "filter open, LFOs and macros at zero");

        // The Create page passes its planned layers so the new instrument is set in one step
        p.presets.init ("Session", R"({"version":1,"modRoutes":[],"layers":[{"id":7,"name":"Session C3","lo":60,"hi":62,"root":60,"samples":[""]}]})");
        const auto planned = juce::JSON::parse (p.getInstrumentJson());
        check (planned["layers"].size() == 1 && (int) planned["layers"][0]["id"] == 7 && p.presets.name == "Session",
               "a new instrument can start with the session's planned layers already in it");
    }

    std::cout << "Settings, kits, resampling, export" << std::endl;
    {
        auto s = p.getSettings();
        check (! (bool) s["mpe"] && juce::exactlyEqual ((double) s["bendRange"], 2.0) && (int) s["memoryMB"] == 1024, "settings start at MPE off, 2 semitones, 1 GB");
        s.getDynamicObject()->setProperty ("mpe", true);
        s.getDynamicObject()->setProperty ("bendRange", 12);
        s.getDynamicObject()->setProperty ("memoryMB", 300);
        p.setSettings (s);
        p.engine.tuning.setScale (NoteTuning::toScale (NoteTuning::getBuiltIns()[0]), "My scale");
        juce::MemoryBlock saved;
        p.getStateInformation (saved);
        p.setSettings ({});
        check (! p.engine.mpeEnabled && p.engine.tuning.getName() != "My scale", "clearing them gives the defaults");
        p.setStateInformation (saved.getData(), (int) saved.getSize());
        const auto back = p.getSettings();
        check ((bool) back["mpe"] && juce::exactlyEqual ((double) back["bendRange"], 12.0) && (int) back["memoryMB"] == 300 && p.engine.tuning.getName() == "My scale",
               "a project brings them back, tuning included");

        // A project from before there were settings
        p.getStateInformation (saved);
        auto xml = juce::AudioProcessor::getXmlFromBinary (saved.getData(), (int) saved.getSize());
        if (xml != nullptr)
        {
            xml->removeAttribute ("settings");
            juce::MemoryBlock old;
            juce::AudioProcessor::copyXmlToBinary (*xml, old);
            p.setStateInformation (old.getData(), (int) old.getSize());
        }
        check (xml != nullptr && ! p.engine.mpeEnabled && juce::exactlyEqual (p.engine.bendRange.load(), 2.0f), "an older project gets the defaults");

        // Resampling: what comes out of the main output, from the first sound on
        const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getNonexistentChildFile ("mtyaResample", "");
        p.presets.init();
        juce::WavAudioFormat wav;
        const auto tone = dir.getChildFile ("tone.wav");
        dir.createDirectory();
        {
            juce::AudioBuffer<float> b (1, 48000 * 4);
            for (int i = 0; i < b.getNumSamples(); ++i)
                b.setSample (0, i, 0.5f * std::sin (0.05f * (float) i));
            std::unique_ptr<juce::OutputStream> out (tone.createOutputStream().release());
            auto w = wav.createWriterFor (out, juce::AudioFormatWriterOptions{}.withSampleRate (48000).withNumChannels (1).withBitsPerSample (24));
            w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
        }
        auto one = juce::JSON::parse (R"({"version":1,"modRoutes":[],"layers":[{"id":1,"name":"T","root":60}]})");
        juce::Array<juce::var> samples { tone.getFullPathName() };
        one["layers"][0].getDynamicObject()->setProperty ("samples", samples);

        // Offline (an export), the first block already has the new instrument: no waiting by the test
        p.setNonRealtime (true);
        p.setInstrumentJson (juce::JSON::toString (one), false);
        check (play (p, buffer, 0.1) > 0.1f, "an export waits for the samples to load");
        p.setNonRealtime (false);
        play (p, buffer, 0.05, false);
        {
            juce::MidiBuffer off;
            off.addEvent (juce::MidiMessage::allSoundOff (1), 0);
            buffer.clear();
            p.processBlock (buffer, off);
        }
        play (p, buffer, 1.0, false);
        const auto take = dir.getChildFile ("take.wav");
        check (p.outputRecorder.start (take, 48000), "resampling starts");
        play (p, buffer, 0.5, false);
        play (p, buffer, 0.5);
        const auto file = p.outputRecorder.stop();
        const auto audio = SampleTools::read (file);
        check (file == take && std::abs (audio.buffer.getNumSamples() - 24000) <= 256 && audio.buffer.getMagnitude (0, audio.buffer.getNumSamples()) > 0.1f,
               "it records what is played, without the silence before (" + juce::String (audio.buffer.getNumSamples()) + " samples)");
        check (p.outputRecorder.start (take, 48000) && p.outputRecorder.stop() == juce::File() && ! take.existsAsFile(), "and leaves no file when nothing was played");
        dir.deleteRecursively();
    }

    {
        std::cout << "A/B" << std::endl;
        auto& cutoff = *p.apvts.getParameter ("flt_cutoff");
        const auto demo = p.getInstrumentJson();
        cutoff.setValueNotifyingHost (0.25f);
        p.toggleCompare();
        check (p.abCompare.isB() && std::abs (cutoff.getValue() - 0.25f) < 1.0e-3f, "B starts as a copy");
        cutoff.setValueNotifyingHost (0.75f);
        p.setInstrumentJson (R"({"version":1,"layers":[]})", false);
        auto settings = p.getSettings();
        settings.getDynamicObject()->setProperty ("bendRange", 7);
        p.setSettings (settings);
        p.toggleCompare();
        check (! p.abCompare.isB() && std::abs (cutoff.getValue() - 0.25f) < 1.0e-3f && p.getInstrumentJson() == demo, "A comes back with its layers");
        check ((int) p.getSettings()["bendRange"] == 7, "the settings are not part of it");
        p.toggleCompare();
        check (std::abs (cutoff.getValue() - 0.75f) < 1.0e-3f && p.getInstrumentJson().length() < 60, "and so does B");
        juce::MemoryBlock state;
        p.getStateInformation (state);
        p.setStateInformation (state.getData(), (int) state.getSize());
        check (! p.abCompare.isB(), "a project opens on A");
    }

    p.releaseResources();
    std::cout << (failures == 0 ? "All checks passed" : juce::String (failures) + " check(s) failed") << std::endl;
    return failures == 0 ? 0 : 1;
}
