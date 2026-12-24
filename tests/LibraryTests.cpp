// Offline tests for everything around samples: reading long files from disk while they play, interpolation,
// importing instruments (SFZ, DecentSampler, SoundFont 2, kits), slicing, loop search, tempo and warp markers,
// MPE, tuning and the group mixer.
//
// Build and run:  cmake --build <build dir> --target mtyaLibraryTests, then run the executable (exit code 1 = failed).

#include "../Source/SampleLoader.h"
#include "../Source/InstrumentImport.h"
#include "../Source/SampleTools.h"
#include <iostream>

namespace
{
    constexpr double hostRate = 48000.0, twoPi = juce::MathConstants<double>::twoPi;
    constexpr int blockSize = 256;
    int failures = 0;

    void check (bool ok, const juce::String& what)
    {
        std::cout << (ok ? "  ok    " : "  FAIL  ") << what << std::endl;
        failures += ok ? 0 : 1;
    }

    juce::File folder;

    juce::File write (const juce::String& name, double rate, int length, const std::function<float (int, int)>& gen, int channels = 1)
    {
        const auto file = folder.getChildFile (name);
        file.getParentDirectory().createDirectory();
        file.deleteFile();
        juce::AudioBuffer<float> b (channels, length);
        for (int ch = 0; ch < channels; ++ch)
            for (int i = 0; i < length; ++i)
                b.setSample (ch, i, gen (ch, i));
        juce::WavAudioFormat wav;
        juce::FlacAudioFormat flac;
        juce::AudioFormat& format = name.endsWith ("flac") ? (juce::AudioFormat&) flac : wav;
        std::unique_ptr<juce::OutputStream> out (file.createOutputStream().release());
        auto w = format.createWriterFor (out, juce::AudioFormatWriterOptions{}.withSampleRate (rate).withNumChannels (channels).withBitsPerSample (24));
        w->writeFromAudioSampleBuffer (b, 0, length);
        return file;
    }
    std::function<float (int, int)> sine (double hz, double rate, float level = 0.5f)
    {
        return [=] (int ch, int i) { return level * (float) std::sin (twoPi * hz * i / rate + ch); };
    }

    // An engine with its loader (and the loader's streamer), as in the plugin
    struct Rig
    {
        std::map<juce::String, std::unique_ptr<std::atomic<float>>> values;
        std::unique_ptr<SamplerEngine> engine;
        std::unique_ptr<SampleLoader> loader;
        juce::MidiBuffer midi;
        juce::AudioBuffer<float> out;

        Rig()
        {
            const auto spec = juce::JSON::parse (juce::File (__FILE__).getParentDirectory().getSiblingFile ("ui").getChildFile ("params.json"));
            engine = std::make_unique<SamplerEngine> (SamplerEngine::makeParamList (spec, [this] (const juce::String& id)
            {
                values[id] = std::make_unique<std::atomic<float>> (0.0f);
                return values[id].get();
            }));
            for (const auto& p : *spec["params"].getArray())
                values[p["id"].toString()]->store ((float) (double) p["default"]);
            // Nothing between the sample and the output
            for (const auto& [id, v] : std::initializer_list<std::pair<const char*, float>> { { "play_mode", 0 }, { "loop_xfade", 0 }, { "fine", 0 }, { "flt_type", 1 },
                     { "flt_cutoff", 20000 }, { "flt_reso", 0 }, { "flt_drive", 0 }, { "flt_envamt", 0 }, { "env1_attack", 0.001f }, { "env1_sustain", 100 }, { "env1_release", 0.01f },
                     { "lfo1_depth", 0 }, { "lfo2_depth", 0 }, { "lfo3_depth", 0 }, { "lfo4_depth", 0 }, { "macro1", 0 }, { "macro2", 0 }, { "macro3", 0 }, { "macro4", 0 }, { "grn_spray", 0 }, { "grn_pitchrnd", 0 } })
                set (id, v);
            engine->prepare (hostRate);
            loader = std::make_unique<SampleLoader> (*engine);
        }

        void set (const char* id, float v) { values.at (id)->store (v); }

        void load (const juce::var& layers, const juce::var& mixer = {}, const juce::var& routes = juce::Array<juce::var>())
        {
            auto* o = new juce::DynamicObject();
            o->setProperty ("version", 1);
            o->setProperty ("modRoutes", routes);
            o->setProperty ("layers", layers);
            if (mixer.isObject())
                o->setProperty ("mixer", mixer);
            loader->load (juce::JSON::toString (juce::var (o)));
            loader->waitUntilReady();
        }

        void on (int note, int channel = 1) { midi.addEvent (juce::MidiMessage::noteOn (channel, note, (juce::uint8) 127), 0); }
        void off (int note, int channel = 1) { midi.addEvent (juce::MidiMessage::noteOff (channel, note), 0); }

        // Waits for the disk like a DAW's export does. `pace` > 0 plays live instead, no faster than that
        // many times real time, so that a page which comes too late is noticed
        const juce::AudioBuffer<float>& run (double seconds, double pace = 0)
        {
            const int total = (int) (seconds * hostRate) / blockSize * blockSize;
            out.setSize (2, total);
            out.clear();
            engine->setOffline (pace <= 0);
            const auto begin = juce::Time::getMillisecondCounterHiRes();
            for (int pos = 0; pos < total; pos += blockSize)
            {
                juce::AudioBuffer<float> block (out.getArrayOfWritePointers(), 2, pos, blockSize);
                engine->process (block, midi, false);
                midi.clear();
                if (pace > 0)
                    while (juce::Time::getMillisecondCounterHiRes() - begin < (pos + blockSize) / hostRate * 1000.0 / pace)
                        juce::Thread::sleep (1);
            }
            return out;
        }

        void silence()
        {
            midi.addEvent (juce::MidiMessage::allSoundOff (1), 0);
            run (0.1);
        }

        double hz (double from, double to) const
        {
            const auto* d = out.getReadPointer (0);
            double first = -1, last = -1;
            int count = 0;
            for (int i = (int) (from * hostRate) + 1; i < (int) (to * hostRate); ++i)
                if (d[i - 1] < 0 && d[i] >= 0)
                {
                    last = i - 1 + d[i - 1] / (d[i - 1] - d[i]);
                    if (first < 0) first = last;
                    ++count;
                }
            return count > 1 ? (count - 1) * hostRate / (last - first) : 0.0;
        }
        float rms (double from, double to) const { return out.getRMSLevel (0, (int) (from * hostRate), (int) ((to - from) * hostRate)); }
    };

    juce::var layer (const juce::File& file, const juce::String& fields = {}, const juce::String& points = {}, const juce::String& group = "A")
    {
        return juce::JSON::parse ("{\"id\":" + juce::String (file.getFullPathName().hashCode() & 0xffffff) + ",\"group\":\"" + group + "\",\"root\":60,\"velToVol\":0,\"samples\":[{\"file\":"
                                  + juce::JSON::toString (file.getFullPathName()) + (points.isNotEmpty() ? "," + points : juce::String()) + "}]" + (fields.isNotEmpty() ? "," + fields : juce::String()) + "}");
    }
    juce::Array<juce::var> list (std::initializer_list<juce::var> l) { return juce::Array<juce::var> (l); }

    double residueAt (const juce::AudioBuffer<float>& b, double hz, int from, int num)
    {
        double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0, xx = 0;
        const auto* d = b.getReadPointer (0) + from;
        for (int i = 0; i < num; ++i)
        {
            const double s = std::sin (twoPi * hz * i / hostRate), c = std::cos (twoPi * hz * i / hostRate);
            ss += s * s; cc += c * c; sc += s * c; xs += d[i] * s; xc += d[i] * c; xx += (double) d[i] * d[i];
        }
        const auto det = ss * cc - sc * sc, a = (xs * cc - xc * sc) / det, e = (xc * ss - xs * sc) / det;
        const auto fitted = a * xs + e * xc;
        return 10.0 * std::log10 (juce::jmax (1.0e-14, xx - fitted) / fitted);
    }

    // How far a signal is from the best-fitting sine near `hz`, in dB below that sine. The frequency is
    // fitted too: a pitch that is off by a millionth isn't distortion.
    double residueDb (const juce::AudioBuffer<float>& b, double hz, int from, int num)
    {
        double centre = hz, best = 0;
        for (double width = 0.05; width > 1.0e-5; width *= 0.4)
        {
            const auto middle = centre;
            for (int k = -4; k <= 4; ++k)
                if (const auto d = residueAt (b, middle + k * width * 0.25, from, num); d < best)
                {
                    best = d;
                    centre = middle + k * width * 0.25;
                }
        }
        return best;
    }

    float largestDifference (const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b)
    {
        float most = 0;
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < juce::jmin (a.getNumSamples(), b.getNumSamples()); ++i)
                most = juce::jmax (most, std::abs (a.getSample (ch, i) - b.getSample (ch, i)));
        return most;
    }

    // ==================================================================================
    void interpolation()
    {
        std::cout << "Interpolation" << std::endl;
        const auto tone = write ("tone9k.wav", 48000, 48000, sine (9000, 48000, 0.05f));   // quiet: the filter saturates a little at higher levels
        const auto high = write ("tone17k.wav", 48000, 48000, sine (17000, 48000));
        Rig rig;
        rig.load (list ({ layer (tone) }));
        double residue[2];
        for (int quality = 0; quality < 2; ++quality)
        {
            rig.set ("quality", (float) quality);
            rig.silence();
            rig.on (57);   // three semitones down
            rig.run (0.5);
            residue[quality] = residueDb (rig.out, 9000 * std::exp2 (-3 / 12.0), 4800, 12000);
        }
        check (residue[1] < -65 && residue[1] < residue[0] - 20, "High quality keeps a 9 kHz tone clean when transposed (" + juce::String (residue[1], 1) + " dB, Fast " + juce::String (residue[0], 1) + " dB)");

        rig.silence();
        rig.on (60);
        rig.run (0.5);
        check (residueDb (rig.out, 9000, 4800, 12000) < -80, "at the original pitch the sample comes out untouched (" + juce::String (residueDb (rig.out, 9000, 4800, 12000), 1) + " dB)");

        // An octave up, 17 kHz would become 34 kHz: above the limit, so it must go, not fold back to 14 kHz
        rig.load (list ({ layer (high) }));
        rig.silence();
        rig.on (72);
        rig.run (0.5);
        const auto folded = juce::Decibels::gainToDecibels (rig.rms (0.1, 0.4) / 0.3535f);
        check (folded < -60, "tones that would pass the top of the range are removed (" + juce::String (folded, 1) + " dB)");
    }

    void streaming()
    {
        std::cout << "Streaming from disk" << std::endl;
        // 20 s of noise-like stereo: any wrong or missing page shows
        auto noise = [] (int ch, int i) { return 0.4f * (float) std::sin (0.013 * (double) i + 5.0 * std::sin (0.00071 * i + ch) + 1.7 * std::sin (0.31 * i)); };
        const auto wav = write ("long.wav", 44100, 44100 * 20, noise, 2);
        const auto flac = write ("long.flac", 44100, 44100 * 20, noise, 2);

        // The same notes from RAM (a cache without a streamer) and from disk
        auto compare = [&] (const juce::File& file, const juce::String& what, const char* mode, float modeValue, const juce::String& points, int note, double seconds, const char* extra = nullptr, float extraValue = 0)
        {
            Rig disk, ram;
            for (auto* r : { &disk, &ram })
            {
                r->set (mode, modeValue);
                if (extra != nullptr) r->set (extra, extraValue);
            }
            const auto layers = list ({ layer (file, {}, points) });
            disk.load (layers);
            SampleCache cache;
            auto* o = new juce::DynamicObject();
            o->setProperty ("layers", layers);
            o->setProperty ("modRoutes", juce::Array<juce::var>());
            ram.engine->publish (buildInstrumentMap (juce::var (o), cache, ram.engine->paramIds()));
            disk.on (note); ram.on (note);
            const auto difference = largestDifference (disk.run (seconds), ram.run (seconds));
            check (juce::exactlyEqual (difference, 0.0f) && ram.rms (0.2, seconds - 0.1) > 0.05f, what + " (largest difference " + juce::String (difference, 7) + ", level " + juce::String (ram.rms (0.2, seconds - 0.1), 3) + ")");
        };
        compare (wav, "a long WAV sounds the same from disk as from memory", "play_mode", 0, {}, 60, 12);
        compare (flac, "so does a FLAC, two octaves up", "play_mode", 0, {}, 84, 4);
        compare (wav, "and a loop across pages with a crossfade", "play_mode", 1, "\"start\":0.05,\"loopStart\":0.31,\"loopEnd\":0.42", 67, 9, "loop_xfade", 80);
        compare (wav, "ping-pong", "play_mode", 2, "\"start\":0.4,\"loopStart\":0.5,\"loopEnd\":0.56", 65, 7);
        compare (wav, "a slice in the middle", "play_mode", 3, {}, 69, 1);
        compare (wav, "Stretch mode", "stretch_mode", 1, {}, 67, 4, "time_speed", 220);

        // In real time, with far less memory than the files need
        Rig rig;
        rig.loader->streamer.setMemoryLimit ((juce::int64) 5 * 1024 * 1024);
        juce::Array<juce::var> many;
        for (int i = 0; i < 6; ++i)
            many.add (layer (write ("part" + juce::String (i) + ".wav", 44100, 44100 * 20, noise, 2), "\"keyTrack\":0"));
        rig.load (many);
        const auto starting = (double) rig.loader->streamer.getBytesInUse();
        rig.on (60);
        juce::int64 most = 0;
        float quietest = 1;
        for (int i = 0; i < 8; ++i)
        {
            rig.run (2.0, 3.0);
            most = juce::jmax (most, rig.loader->streamer.getBytesInUse());
            quietest = juce::jmin (quietest, rig.rms (0, 2));
        }
        const auto everything = 6.0 * 20 * 44100 * 8 / 1048576.0;
        check (rig.loader->streamer.underruns.load() == 0 && quietest > 0.5f, "six long files at once, three times faster than real time, without a gap (" + juce::String (rig.loader->streamer.underruns.load()) + ")");
        check (most < (juce::int64) 14 * 1024 * 1024, "using " + juce::String ((double) most / 1048576.0, 1) + " MB instead of " + juce::String (everything, 1) + " MB (" + juce::String (starting / 1048576.0, 1) + " MB to start)");

        // With room, files end up in memory by themselves
        rig.silence();
        rig.loader->streamer.setMemoryLimit ((juce::int64) 512 * 1024 * 1024);
        for (int i = 0; i < 400 && rig.loader->streamer.getBytesInUse() < (juce::int64) (everything * 0.99 * 1048576.0); ++i)
            juce::Thread::sleep (10);
        check (rig.loader->streamer.getBytesInUse() > (juce::int64) (everything * 0.99 * 1048576.0), "with enough memory, everything is read in the background");
        rig.load (juce::Array<juce::var>());
        rig.run (0.1);
        for (int i = 0; i < 300 && rig.loader->streamer.getBytesInUse() > 0; ++i)
        {
            rig.run (0.01);
            juce::Thread::sleep (10);
        }
        check (rig.loader->streamer.getBytesInUse() == 0, "and given back when the instrument is gone (" + juce::String (rig.loader->streamer.getBytesInUse()) + " bytes left)");

        // Grains wait for their page instead of playing silence
        Rig grains;
        grains.loader->streamer.setMemoryLimit (0);
        grains.set ("play_mode", 4);
        grains.set ("grn_pos", 70);
        grains.set ("grn_freeze", 1);
        grains.load (list ({ layer (wav) }));
        grains.on (60);
        grains.run (1.0, 1.0);
        check (grains.rms (0.2, 0.9) > 0.02f && grains.loader->streamer.underruns.load() == 0, "granular works on long files without gaps (level " + juce::String (grains.rms (0.2, 0.9), 3) + ")");
    }

    void importing()
    {
        std::cout << "Importing" << std::endl;
        const auto sfzFolder = folder.getChildFile ("sfz");
        for (auto name : { "C3_1.wav", "C3_2.wav", "E3.wav", "Rel.wav", "Loud.wav" })
            write (juce::String ("sfz/Samples/") + name, 44100, 44100, sine (220, 44100));
        sfzFolder.getChildFile ("more.sfz").replaceWithText ("<region> sample=Loud.wav key=$HAT group=1 off_by=1 loop_mode=one_shot // hat\n");
        sfzFolder.getChildFile ("Test Piano.sfz").replaceWithText (R"(
/* a test
   instrument */
#define $HAT 42
<control> default_path=Samples\
<global> ampeg_release=0.5 amp_veltrack=60
<group> lokey=c4 hikey=d#4 pitch_keycenter=60 seq_length=2 loop_mode=loop_continuous loop_start=11025 loop_end=22049
<region> sample=C3_1.wav seq_position=1
<region> sample=c3_2.WAV seq_position=2
<group> lokey=64 hikey=70 pitch_keycenter=64 tune=-30 transpose=1 volume=-6 pan=-50 cutoff=1200 fil_type=lpf_4p
<region> sample=E3.wav xfin_lovel=40 xfin_hivel=60 lfo01_freq=3
<region> sample=Nowhere.wav
<group> trigger=release rt_decay=6
<region> sample=Rel.wav key=60 end=4409
#include "more.sfz"
)");
        const auto sfz = InstrumentImport::load (sfzFolder.getChildFile ("Test Piano.sfz"), folder);
        check (sfz.ok && sfz.layers.size() == 4, "SFZ: " + sfz.message);
        if (sfz.layers.size() == 4)
        {
            const auto a = sfz.layers[0], b = sfz.layers[1], r = sfz.layers[2], h = sfz.layers[3];
            check ((int) a["lo"] == 60 && (int) a["hi"] == 63 && (int) a["root"] == 60 && a["samples"].size() == 2 && a["rrMode"] == "cycle", "round robins become one layer; note names, keys and root are right");
            check ((int) a["engine"]["play_mode"] == 1 && std::abs ((double) a["samples"][0]["loopStart"] - 0.25) < 1e-6 && std::abs ((double) a["samples"][0]["loopEnd"] - 0.5) < 1e-6
                     && std::abs ((double) a["envs"]["env1_release"] - 0.5) < 1e-6 && (int) a["velToVol"] == 60, "loop points, envelope and global settings come along");
            check ((int) b["engine"]["tune"] == 0 && std::abs ((double) b["engine"]["fine"] - 70) < 0.01 && juce::exactlyEqual ((double) b["volume"], -6.0) && (int) b["pan"] == -25
                     && (int) b["vlo"] == 51 && (int) b["velFade"] == 20 && (int) b["filter"]["flt_type"] == 0 && juce::exactlyEqual ((double) b["filter"]["flt_cutoff"], 1200.0), "tuning, level, pan, crossfade and filter too");
            check (r["trigger"] == "release" && std::abs ((int) r["releaseDecay"] - 1448) < 2 && std::abs ((double) r["samples"][0]["end"] - 0.1) < 1e-4, "release samples with their decay and end");
            check ((int) h["lo"] == 42 && (int) h["choke"] == 1, "#define, #include and choke groups");
            check (sfz.message.contains ("1 sample not found") && sfz.message.contains ("lfo01_freq"), "and it says what is missing or not supported");
        }
        Rig rig;
        rig.load (sfz.layers);
        rig.on (60);
        rig.run (1.5);
        check (rig.rms (1.2, 1.45) > 0.05f && std::abs (rig.hz (0.2, 0.9) - 220) < 1, "it plays, and the loop holds the note");

        // DecentSampler, loose and as a library
        const auto ds = folder.getChildFile ("ds");
        write ("ds/Samples/a.wav", 48000, 48000, sine (330, 48000));
        write ("ds/Samples/b.wav", 48000, 48000, sine (440, 48000));
        const juce::String preset = R"(<?xml version="1.0"?><DecentSampler><groups attack="0.1" volume="-6dB"><group name="Close" ampVelTrack="0.5">
            <sample path="Samples/a.wav" rootNote="64" loNote="60" hiNote="66" loVel="1" hiVel="80" volume="0.5" loopEnabled="true" loopStart="12000" loopEnd="35999" tuning="0.5"/>
            <sample path="Samples/b.wav" rootNote="69" loNote="67" hiNote="72"/></group>
            <group trigger="release" seqMode="round_robin"><sample path="Samples/a.wav" seqPosition="1" rootNote="60" loNote="60" hiNote="60"/><sample path="Samples/b.wav" seqPosition="2" rootNote="60" loNote="60" hiNote="60"/></group></groups></DecentSampler>)";
        ds.getChildFile ("One.dspreset").replaceWithText (preset);
        ds.getChildFile ("Two.dspreset").replaceWithText (preset);
        const auto d = InstrumentImport::load (ds.getChildFile ("One.dspreset"), folder);
        check (d.ok && d.layers.size() == 3 && std::abs ((double) d.layers[0]["volume"] + 12.0) < 0.1 && (int) d.layers[0]["vhi"] == 80 && d.layers[0]["group"] == "Close"
                 && std::abs ((double) d.layers[0]["samples"][0]["loopStart"] - 0.25) < 1e-6 && d.layers[2]["samples"].size() == 2, "DecentSampler: " + d.message);
        juce::ZipFile::Builder zip;
        for (auto name : { "One.dspreset", "Two.dspreset", "Samples/a.wav", "Samples/b.wav" })
            zip.addFile (ds.getChildFile (name), 5, name);
        const auto library = folder.getChildFile ("Lib.dslibrary");
        { juce::FileOutputStream out (library); zip.writeToStream (out, nullptr); }
        const auto ask = InstrumentImport::load (library, folder.getChildFile ("unpacked"));
        check (ask.ok && ask.layers.isEmpty() && ask.choices.joinIntoString (",") == "One,Two", "a library asks which of its presets to load");
        const auto two = InstrumentImport::load (library, folder.getChildFile ("unpacked"), 1);
        check (two.ok && two.name == "Two" && juce::File (two.layers[0]["samples"][0]["file"].toString()).existsAsFile(), "and unpacks the one that was chosen");

        // SoundFont: two presets, a stereo pair and a looped mono sample
        const auto sf2 = folder.getChildFile ("test.sf2");
        {
            juce::MemoryOutputStream smpl, phdr, pbag, pmod, pgen, inst, ibag, imod, igen, shdr, info;
            auto name = [] (juce::MemoryOutputStream& o, const char* n) { char c[20] {}; strncpy (c, n, 19); o.write (c, 20); };
            constexpr int len = 22050;
            for (double hz : { 220.0, 220.0, 440.0 })
            {
                for (int i = 0; i < len; ++i) smpl.writeShort ((short) (16000 * std::sin (twoPi * hz * i / 44100)));
                for (int i = 0; i < 46; ++i) smpl.writeShort (0);
            }
            auto sample = [&] (const char* n, int index, int pitch, int link, int type)
            {
                const int start = index * (len + 46);
                name (shdr, n);
                for (int v : { start, start + len, start + 4410, start + 13230, 44100 }) shdr.writeInt (v);
                shdr.writeByte ((char) pitch); shdr.writeByte (0); shdr.writeShort ((short) link); shdr.writeShort ((short) type);
            };
            sample ("Str L", 0, 57, 1, 4); sample ("Str R", 1, 57, 0, 2); sample ("Bell", 2, 69, 0, 1); sample ("EOS", 0, 0, 0, 0);
            auto header = [&] (juce::MemoryOutputStream& o, const char* n, int number, int bag) { name (o, n); if (&o == &phdr) { o.writeShort ((short) number); o.writeShort (0); } o.writeShort ((short) bag); if (&o == &phdr) for (int i = 0; i < 3; ++i) o.writeInt (0); };
            header (phdr, "Bells", 14, 0); header (phdr, "Strings", 3, 1); header (phdr, "EOP", 0, 2);
            header (inst, "Strings", 0, 0); header (inst, "Bells", 0, 3); header (inst, "EOI", 0, 4);
            auto gen = [] (juce::MemoryOutputStream& o, int op, int amount) { o.writeShort ((short) op); o.writeShort ((short) amount); };
            auto bag = [] (juce::MemoryOutputStream& o, int g) { o.writeShort ((short) g); o.writeShort (0); };
            bag (pbag, 0); gen (pgen, 41, 1); bag (pbag, 1); gen (pgen, 43, 48 | (72 << 8)); gen (pgen, 51, 12); gen (pgen, 41, 0); bag (pbag, 4); gen (pgen, 0, 0);
            bag (ibag, 0); gen (igen, 38, 1200);                                     // global zone: release 2 s
            bag (ibag, 1); gen (igen, 17, -500); gen (igen, 54, 1); gen (igen, 48, 100); gen (igen, 53, 0);
            bag (ibag, 5); gen (igen, 17, 500); gen (igen, 54, 1); gen (igen, 48, 100); gen (igen, 53, 1);
            bag (ibag, 9); gen (igen, 53, 2); bag (ibag, 10); gen (igen, 0, 0);
            juce::MemoryOutputStream out, pdta, sdta;
            auto chunk = [] (juce::MemoryOutputStream& o, const char* id, const juce::MemoryOutputStream& data) { o.write (id, 4); o.writeInt ((int) data.getDataSize()); o.write (data.getData(), data.getDataSize()); };
            chunk (sdta, "smpl", smpl);
            for (auto [id, data] : std::initializer_list<std::pair<const char*, juce::MemoryOutputStream*>> { { "phdr", &phdr }, { "pbag", &pbag }, { "pmod", &pmod }, { "pgen", &pgen }, { "inst", &inst }, { "ibag", &ibag }, { "imod", &imod }, { "igen", &igen }, { "shdr", &shdr } })
                chunk (pdta, id, *data);
            juce::MemoryOutputStream body;
            body.write ("sfbk", 4);
            auto listChunk = [&] (const char* id, const juce::MemoryOutputStream& data) { body.write ("LIST", 4); body.writeInt ((int) data.getDataSize() + 4); body.write (id, 4); body.write (data.getData(), data.getDataSize()); };
            listChunk ("INFO", info); listChunk ("sdta", sdta); listChunk ("pdta", pdta);
            chunk (out, "RIFF", body);
            sf2.replaceWithData (out.getData(), out.getDataSize());
        }
        const auto menu = InstrumentImport::load (sf2, folder.getChildFile ("sf"));
        check (menu.choices.joinIntoString (",") == "4 Strings,15 Bells", "SoundFont: lists its sounds in order (" + menu.choices.joinIntoString (",") + ")");
        const auto strings = InstrumentImport::load (sf2, folder.getChildFile ("sf"), 0);
        check (strings.ok && strings.layers.size() == 1, "a stereo pair becomes one stereo layer: " + strings.message);
        if (strings.ok)
        {
            const auto& l = strings.layers[0];
            const auto audio = SampleTools::read (juce::File (l["samples"][0]["file"].toString()));
            check (audio.buffer.getNumChannels() == 2 && audio.buffer.getNumSamples() == 22050 && (int) l["lo"] == 48 && (int) l["hi"] == 72 && (int) l["root"] == 57 && (int) l["engine"]["tune"] == 12
                     && std::abs ((double) l["envs"]["env1_release"] - 2) < 0.01 && std::abs ((double) l["volume"] + 4) < 0.01 && std::abs ((double) l["samples"][0]["loopStart"] - 0.2) < 1e-6,
                   "with its range, root, tuning, level, release and loop");
            rig.load (strings.layers);
            rig.silence();
            rig.on (57);
            rig.run (1.2);
            check (std::abs (rig.hz (0.3, 1.1) - 440) < 1, "and plays at the right pitch (" + juce::String (rig.hz (0.3, 1.1), 1) + " Hz, an octave up as the preset asks)");
        }
        check (! InstrumentImport::load (folder.getChildFile ("sfz/Samples/E3.wav"), folder).ok && ! InstrumentImport::load (folder.getChildFile ("none.sfz"), folder).ok, "other files are refused with a message");
        const auto broken = folder.getChildFile ("broken.sf2");
        juce::MemoryBlock half;
        sf2.loadFileAsData (half);
        bool survived = true;
        for (int cut : { 0, 3, 11, 40, 66000, 132400, 132700, 132900, 133100, 133200 })
        {
            broken.replaceWithData (half.getData(), (size_t) juce::jmin (cut, (int) half.getSize()));
            const auto r = InstrumentImport::load (broken, folder.getChildFile ("sf"), 0);
            survived = survived && (! r.ok || r.layers.size() > 0);
        }
        check (survived, "damaged SoundFonts don't crash it");

        // One-file kits
        auto kit = juce::JSON::parse (R"({"name":"My Kit","params":{"tune":3},"instrument":{"version":1}})");
        auto same = layer (write ("other/a.wav", 48000, 4800, sine (100, 48000)), {}, "\"slices\":[0,0.5]");
        kit["instrument"].getDynamicObject()->setProperty ("layers", list ({ layer (ds.getChildFile ("Samples/a.wav")), same, layer (ds.getChildFile ("Samples/a.wav")) }));
        int packed = 0;
        const auto file = folder.getChildFile ("My Kit.mtyakit");
        const auto error = InstrumentImport::saveKit (file, kit, packed);
        check (error.isEmpty() && packed == 2, "a kit packs each sample once, also when two have the same name (" + juce::String (packed) + ") " + error);
        const auto back = InstrumentImport::load (file, folder.getChildFile ("kits"));
        const auto* kl = back.preset["instrument"]["layers"].getArray();
        check (back.ok && kl != nullptr && kl->size() == 3 && (int) back.preset["params"]["tune"] == 3
                 && SampleTools::read (juce::File ((*kl)[1]["samples"][0]["file"].toString())).buffer.getNumSamples() == 4800
                 && SampleTools::read (juce::File ((*kl)[0]["samples"][0]["file"].toString())).buffer.getNumSamples() == 48000 && (*kl)[1]["samples"][0]["slices"].size() == 2,
               "and opens again with its settings, samples and slices");
    }

    void slicing()
    {
        std::cout << "Slices, loops, tempo" << std::endl;
        // Two bars at 120 BPM: kicks, snares and hats, some of them late
        const double rate = 44100;
        const std::vector<double> hits { 0.0, 0.5, 0.765, 1.0, 1.25, 1.5, 2.0, 2.5, 2.73, 3.0, 3.5, 3.75 };
        juce::Random random (5);
        std::vector<float> loop ((size_t) (4 * rate));
        for (size_t h = 0; h < hits.size(); ++h)
            for (int i = 0; i < (int) (0.3 * rate) && (size_t) (hits[h] * rate) + (size_t) i < loop.size(); ++i)
            {
                const double t = i / rate;
                const auto noise = random.nextFloat() * 2 - 1;
                loop[(size_t) (hits[h] * rate) + (size_t) i] += h % 3 == 0 ? (float) (0.8 * std::sin (twoPi * 55 * t) * std::exp (-t * 12)) + 0.1f * noise * (float) std::exp (-t * 300)
                                                              : h % 3 == 1 ? 0.5f * noise * (float) std::exp (-t * 25) : 0.15f * noise * (float) std::exp (-t * 80);
            }
        const auto drums = write ("drums.wav", rate, (int) loop.size(), [&] (int, int i) { return loop[(size_t) i]; });
        const auto audio = SampleTools::read (drums);
        const auto found = SampleTools::findTransients (audio.buffer, rate, {}, 0.6f);
        int right = 0;
        for (const auto h : hits)
            for (const int f : found)
                if (std::abs (f / rate - h) < 0.008) { ++right; break; }
        check (right == (int) hits.size() && found.size() <= hits.size() + 1, "finds " + juce::String (right) + " of " + juce::String ((int) hits.size()) + " hits, " + juce::String ((int) found.size()) + " slices");
        check (SampleTools::findTransients (audio.buffer, rate, {}, 0.0f).size() < found.size(), "a lower sensitivity finds fewer");
        check (std::abs (SampleTools::guessTempo (4.0) - 120) < 0.01 && std::abs (SampleTools::guessTempo (60.0 / 93 * 8) - 93) < 0.01, "tempo from the length of a loop");

        Layer::Region region;
        for (const int f : found) region.slices.push_back ((float) f / (float) audio.buffer.getNumSamples());
        region.bpm = 120;
        const auto midi = folder.getChildFile ("slices.mid");
        check (SampleTools::writeSliceMidi (midi, region, 4.0, 120, 60), "writes the slices as MIDI");
        {
            juce::MidiFile f;
            juce::FileInputStream in (midi);
            const bool ok = f.readFrom (in);
            int notes = 0;
            double second = 0;
            if (ok && f.getNumTracks() == 1)
                for (const auto* e : *f.getTrack (0))
                    if (e->message.isNoteOn())
                    {
                        if (notes == 1) second = e->message.getTimeStamp() / f.getTimeFormat();
                        ++notes;
                    }
            check (ok && notes == (int) found.size() && std::abs (second - 1.0) < 0.02, "one note per slice at its beat");
        }

        // Slice mode: a key per slice
        Rig rig;
        rig.set ("play_mode", 3);
        juce::Array<juce::var> places;
        for (const auto h : hits) places.add (h / 4.0);
        auto l = layer (drums);
        l["samples"][0].getDynamicObject()->setProperty ("slices", places);
        rig.load (list ({ l }));
        rig.on (60 + 3);   // the fourth hit, a kick; lasts until the fifth, 0.25 s later
        rig.run (0.6);
        check (rig.rms (0.0, 0.1) > 0.1f && rig.rms (0.3, 0.5) < 1e-4f && std::abs (rig.hz (0.02, 0.12) - 55) < 6, "each key plays its own slice, as long as the slice is");

        // Warping: beats land where they should at another tempo
        auto warped = SampleTools::warpToGrid (region, 4.0, 120, 1.0f);
        bool onGrid = warped.size() == (int) found.size() + 1;
        for (int i = 0; i < warped.size(); ++i)
            onGrid = onGrid && std::abs (std::remainder ((double) warped[i][1], 0.25)) < 1e-6;
        check (onGrid, "warping puts every slice on a 16th note");
        l["samples"][0].getDynamicObject()->setProperty ("warp", warped);
        l["samples"][0].getDynamicObject()->setProperty ("bpm", 120);
        Rig sync;
        sync.set ("stretch_mode", 1);
        sync.set ("tempo_sync", 1);
        sync.engine->setTempo (90);
        sync.load (list ({ l }));
        sync.on (60);
        sync.run (6);
        // The snare on beat 6 (3.0 s in, 4.0 s at 90 BPM) and the end at 5.33 s
        juce::AudioBuffer<float> played (sync.out);
        const auto heard = SampleTools::findTransients (played, hostRate, {}, 0.5f);
        bool beat = false, late = false;
        for (const int h : heard)
        {
            beat = beat || std::abs (h / hostRate - 4.0) < 0.04;
            late = late || std::abs (h / hostRate - 2.75 * 60 / 90 * 2) < 0.04;   // 2.73 s was meant to be 2.75
        }
        check (beat && late && sync.rms (5.4, 5.9) < 1e-3f, "Tempo Sync plays the recording at the host's tempo, on the beat");

        // Loop search on a sound that isn't steady
        const auto held = write ("held.wav", rate, (int) (3 * rate), [&] (int, int i)
        {
            const double t = i / rate, env = std::min (1.0, t * 20) * (0.75 + 0.25 * std::sin (twoPi * 0.9 * t));
            return (float) (0.4 * env * (std::sin (twoPi * 196 * t + 0.8 * std::sin (twoPi * 5 * t)) + 0.4 * std::sin (twoPi * 392 * t + 1.6 * std::sin (twoPi * 5 * t))));
        });
        const auto h = SampleTools::read (held);
        const auto good = SampleTools::findLoop (h.buffer, rate, {});
        const auto simple = SampleTools::findRegion (h.buffer, rate);
        auto seam = [&] (int s, int e) { float d = 0; for (int k = -400; k < 400; ++k) d = juce::jmax (d, std::abs (h.buffer.getSample (0, s + k) - h.buffer.getSample (0, e + k))); return d; };
        const auto n = (float) h.buffer.getNumSamples();
        const auto a = seam (good.start, good.end), b = seam ((int) (simple.loopStart * n), (int) (simple.loopEnd * n));
        check (good.match > 0.97f && a < 0.15f && a < b * 0.6f, "Find loop: " + juce::String (good.match * 100, 1) + " % match, seam " + juce::String (a, 3) + " (zero crossings alone " + juce::String (b, 3) + ")");
        const auto entry = SampleTools::withRegion (l["samples"][0], {});
        check (entry["slices"].size() == places.size() && (int) entry["bpm"] == 120, "moving points keeps slices, tempo and warp markers");
    }

    void playing()
    {
        std::cout << "MPE, tuning, mixer" << std::endl;
        const auto a = write ("a261.wav", 48000, 48000 * 3, sine (261.6256, 48000));
        Rig rig;
        rig.load (list ({ layer (a) }));

        auto bend = [&] (int channel, double semis, double range) { rig.midi.addEvent (juce::MidiMessage::pitchWheel (channel, juce::jlimit (0, 16383, 8192 + juce::roundToInt (8192 * semis / range))), 0); };
        rig.engine->bendRange = 12;
        bend (1, 12, 12);
        rig.on (60);
        rig.run (0.5);
        check (std::abs (rig.hz (0.2, 0.45) - 523.25) < 1, "the bend range can be set (" + juce::String (rig.hz (0.2, 0.45), 1) + " Hz)");
        bend (1, 0, 12);
        rig.silence();

        rig.engine->mpeEnabled = true;
        bend (2, 7, 48);
        rig.on (60, 2);
        rig.run (0.5);
        check (std::abs (rig.hz (0.2, 0.45) - 392.0) < 1, "MPE: a note bends by its own channel (" + juce::String (rig.hz (0.2, 0.45), 1) + " Hz)");
        bend (3, -5, 48);
        rig.run (0.5);
        check (std::abs (rig.hz (0.1, 0.45) - 392.0) < 1, "and not by another note's (" + juce::String (rig.hz (0.1, 0.45), 1) + " Hz)");
        rig.silence();
        bend (2, 0, 48);
        rig.load (list ({ layer (a) }), {}, juce::JSON::parse (R"([{"source":"notepressure","target":"volume","amount":-100},{"source":"noteslide","target":"pitch","amount":50}])"));
        rig.midi.addEvent (juce::MidiMessage::channelPressureChange (2, 0), 0);
        rig.midi.addEvent (juce::MidiMessage::controllerEvent (2, 74, 127), 0);
        rig.on (60, 2);
        rig.run (0.4);
        const auto loud = rig.rms (0.2, 0.4);
        check (std::abs (rig.hz (0.2, 0.38) - 523.25) < 2, "slide is a modulation source");
        rig.midi.addEvent (juce::MidiMessage::channelPressureChange (2, 127), 0);
        rig.run (0.4);
        check (loud > 0.3f && rig.rms (0.2, 0.4) < 0.01f, "so is each note's pressure");
        rig.silence();
        rig.engine->mpeEnabled = false;

        rig.load (list ({ layer (a) }));
        rig.engine->tuning.setFollowsMts (false);
        rig.engine->tuning.setScale (NoteTuning::toScale (NoteTuning::getBuiltIns()[0]), "Just");
        rig.on (64);
        rig.run (0.4);
        const auto third = rig.hz (0.1, 0.38);
        rig.silence();
        rig.on (60);
        rig.run (0.4);
        check (std::abs (third / rig.hz (0.1, 0.38) - 1.25) < 0.001, "a Scala scale tunes the keys (major third " + juce::String (third / rig.hz (0.1, 0.38), 4) + ")");
        rig.engine->tuning.setStandard();
        rig.silence();

        const auto other = write ("b440.wav", 48000, 48000 * 3, sine (440, 48000));
        const auto two = list ({ layer (a, {}, {}, "Close"), layer (other, "\"keyTrack\":0", {}, "Room") });
        rig.load (two);
        rig.on (60);
        rig.run (0.4);
        const auto both = rig.rms (0.1, 0.4);
        rig.load (two, juce::JSON::parse (R"({"Room":{"volume":-60},"Close":{"volume":-6}})"));
        rig.run (0.4);
        check (std::abs (rig.hz (0.1, 0.38) - 261.6) < 1 && std::abs (rig.rms (0.1, 0.4) / 0.3535f - 0.501f) < 0.01f && both > 0.45f, "the mixer's faders move notes that are already playing (" + juce::String (both, 3) + " to " + juce::String (rig.rms (0.1, 0.4), 3) + ", " + juce::String (rig.hz (0.1, 0.38), 1) + " Hz)");
        rig.load (two, juce::JSON::parse (R"({"Room":{"solo":true}})"));
        rig.run (0.4);
        check (std::abs (rig.hz (0.1, 0.38) - 440) < 1, "solo works on whole groups (" + juce::String (rig.hz (0.1, 0.38), 1) + " Hz)");
    }
}

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juce;
    folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("mtyaLibraryTests " + juce::Uuid().toString());   // several can run at once
    folder.createDirectory();
    const juce::String only (argc > 1 ? argv[1] : "");
    for (const auto& [name, test] : std::initializer_list<std::pair<const char*, void (*)()>> { { "interpolation", interpolation }, { "streaming", streaming },
             { "importing", importing }, { "slicing", slicing }, { "playing", playing } })
        if (only.isEmpty() || only == name)
            test();
    folder.deleteRecursively();
    std::cout << (failures == 0 ? "All checks passed" : juce::String (failures) + " check(s) failed") << std::endl;
    return failures == 0 ? 0 : 1;
}
