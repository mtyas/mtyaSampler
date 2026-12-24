#include "InstrumentImport.h"
#include "SampleTools.h"
#include <map>
#include <set>

namespace InstrumentImport
{
namespace
{
    using Opcodes = std::map<juce::String, juce::String>;

    void set (juce::var& o, const char* key, const juce::var& value) { o.getDynamicObject()->setProperty (key, value); }

    // What an importer knows about one zone, in plain units. toLayer() writes it as a layer.
    struct Zone
    {
        juce::File file;
        juce::String name, group { "Imported" };
        int lo = 0, hi = 127, root = 60, vlo = 0, vhi = 127;
        int keyFade = 0, velFade = 0;
        double keyTrack = 100, semitones = 0, volume = 0, pan = 0, velToVol = 100;
        juce::int64 start = 0, end = -1, loopStart = -1, loopEnd = -1;     // frames; the ends are inclusive, -1 = not given
        bool loops = false;
        double loopFadeMs = 0;
        double attack = 0.001, decay = 0, sustain = 100, release = 0.02;   // seconds, percent
        double cutoff = 0, resonance = 0;                                  // Hz (0 = no filter), dB
        int filterType = 1;
        juce::String trigger { "attack" };
        double releaseDecayMs = 0;
        int choke = 0, polyphony = 32;
        int keyswitch = -1;
        juce::String articulation { "All" };
        int seqLength = 1, seqPosition = 1;     // round robin
        bool random = false;
        double order = 0;                       // among the round robins
    };

    struct FileInfo { juce::int64 length = 0; double rate = 44100; int root = -1; juce::int64 loopStart = -1, loopEnd = -1; };

    class Files
    {
    public:
        Files() { formats.registerBasicFormats(); }
        const FileInfo& get (const juce::File& f)
        {
            const auto key = f.getFullPathName();
            if (auto it = known.find (key); it != known.end())
                return it->second;
            FileInfo info;
            if (std::unique_ptr<juce::AudioFormatReader> r (formats.createReaderFor (f)); r != nullptr)
            {
                info.length = r->lengthInSamples;
                info.rate = r->sampleRate;
                const auto& m = r->metadataValues;
                if (m.containsKey ("MidiUnityNote"))
                    info.root = m["MidiUnityNote"].getIntValue();
                if (m["NumSampleLoops"].getIntValue() > 0)
                {
                    info.loopStart = m["Loop0Start"].getLargeIntValue();
                    info.loopEnd = m["Loop0End"].getLargeIntValue();
                }
            }
            return known[key] = info;
        }
    private:
        juce::AudioFormatManager formats;
        std::map<juce::String, FileInfo> known;
    };

    juce::var toEntry (const Zone& z, const FileInfo& info)
    {
        const auto len = (double) juce::jmax ((juce::int64) 1, info.length);
        auto fraction = [len] (double frames) { return std::round (juce::jlimit (0.0, 1.0, frames / len) * 1.0e9) / 1.0e9; };
        auto* e = new juce::DynamicObject();
        e->setProperty ("file", z.file.getFullPathName());
        e->setProperty ("start", fraction ((double) z.start));
        e->setProperty ("end", z.end > z.start ? fraction ((double) z.end + 1) : 1.0);
        if (z.loops && z.loopEnd > z.loopStart && z.loopStart >= 0)
        {
            e->setProperty ("loopStart", fraction ((double) z.loopStart));
            e->setProperty ("loopEnd", fraction ((double) z.loopEnd + 1));
        }
        return juce::var (e);
    }

    // Everything about the layer except its samples, id and name
    juce::var toLayer (const Zone& z)
    {
        auto l = juce::JSON::parse (R"({ "rrMode": "off", "rrGroup": "", "rrReset": "idle", "output": "Main", "muted": false, "solo": false,
            "releaseVolume": 0, "steal": "oldest", "voiceMode": "poly", "glide": 0 })");
        set (l, "group", z.group);
        set (l, "lo", juce::jlimit (0, 127, z.lo));
        set (l, "hi", juce::jlimit (0, 127, z.hi));
        set (l, "root", juce::jlimit (0, 127, z.root));
        set (l, "vlo", juce::jlimit (0, 127, z.vlo));
        set (l, "vhi", juce::jlimit (0, 127, z.vhi));
        set (l, "keyFade", z.keyFade);
        set (l, "velFade", z.velFade);
        set (l, "keyTrack", z.keyTrack);
        set (l, "volume", std::round (juce::jlimit (-60.0, 24.0, z.volume) * 10.0) / 10.0);
        set (l, "pan", juce::roundToInt (juce::jlimit (-50.0, 50.0, z.pan)));
        set (l, "velToVol", juce::roundToInt (juce::jlimit (0.0, 100.0, z.velToVol)));
        set (l, "trigger", z.trigger);
        set (l, "releaseDecay", juce::roundToInt (juce::jmin (10000.0, z.releaseDecayMs)));
        set (l, "choke", z.choke);
        set (l, "polyphony", juce::jlimit (1, 128, z.polyphony));
        set (l, "keyswitch", z.keyswitch);
        set (l, "articulation", z.articulation);

        const int tune = juce::jlimit (-24, 24, (int) z.semitones);
        auto e = juce::JSON::parse (R"({ "own": true, "stretch_mode": 0, "time_speed": 100, "formant": 0, "grn_pos": 50, "grn_size": 80,
            "grn_density": 20, "grn_spray": 10, "grn_pitchrnd": 0, "grn_freeze": false, "tempo_sync": false })");
        set (e, "play_mode", z.loops ? 1 : 0);
        set (e, "loop_xfade", juce::jlimit (0.0, 500.0, z.loopFadeMs));
        set (e, "tune", tune);
        set (e, "fine", std::round (juce::jlimit (-100.0, 100.0, (z.semitones - tune) * 100.0)));
        set (l, "engine", e);

        auto envs = juce::JSON::parse (R"({ "own": true, "env2_attack": 0.002, "env2_decay": 0.5, "env2_sustain": 0, "env2_release": 0.3,
            "env3_attack": 0.002, "env3_decay": 0.5, "env3_sustain": 0, "env3_release": 0.3 })");
        set (envs, "env1_attack", juce::jlimit (0.001, 10.0, z.attack));
        set (envs, "env1_decay", juce::jlimit (0.001, 10.0, z.decay));
        set (envs, "env1_sustain", juce::jlimit (0.0, 100.0, z.sustain));
        set (envs, "env1_release", juce::jlimit (0.005, 20.0, z.release));
        set (l, "envs", envs);

        if (z.cutoff > 0 && z.cutoff < 19000)
        {
            auto f = juce::JSON::parse (R"({ "own": true, "flt_drive": 0, "flt_envamt": 0 })");
            set (f, "flt_type", z.filterType);
            set (f, "flt_cutoff", juce::jlimit (20.0, 20000.0, z.cutoff));
            set (f, "flt_reso", juce::jlimit (0.0, 80.0, z.resonance * 2.5));
            set (l, "filter", f);
        }
        return l;
    }

    // Zones that only differ in their round-robin position become one layer
    juce::Array<juce::var> toLayers (std::vector<Zone>& zones, Files& files)
    {
        struct Group { juce::var layer; std::vector<std::pair<double, juce::var>> samples; juce::String name; bool random; };
        std::vector<Group> groups;
        std::map<juce::String, size_t> byKey;
        for (auto& z : zones)
        {
            auto layer = toLayer (z);
            const auto entry = toEntry (z, files.get (z.file));
            const auto name = z.name.isNotEmpty() ? z.name : z.file.getFileNameWithoutExtension();
            if (z.seqLength > 1 || z.random)
            {
                const auto key = juce::JSON::toString (layer, true) + (z.random ? "|r" : "|s" + juce::String (z.seqLength));
                if (auto it = byKey.find (key); it != byKey.end())
                {
                    groups[it->second].samples.push_back ({ z.order, entry });
                    continue;
                }
                byKey[key] = groups.size();
            }
            groups.push_back ({ layer, { { z.order, entry } }, name, z.random });
        }

        juce::Array<juce::var> out;
        auto id = juce::Time::currentTimeMillis() % 1000000000;
        for (auto& g : groups)
        {
            std::stable_sort (g.samples.begin(), g.samples.end(), [] (const auto& a, const auto& b) { return a.first < b.first; });
            juce::Array<juce::var> samples;
            for (auto& s : g.samples)
                samples.add (s.second);
            set (g.layer, "id", id++);
            set (g.layer, "name", g.name);
            set (g.layer, "samples", samples);
            if (samples.size() > 1)
                set (g.layer, "rrMode", g.random ? "random" : "cycle");
            out.add (g.layer);
        }
        return out;
    }

    juce::String count (int n, const char* what) { return juce::String (n) + " " + what + (n == 1 ? "" : "s"); }

    Result finish (std::vector<Zone>& zones, Files& files, const juce::String& name, int missing, const std::set<juce::String>& ignored)
    {
        Result r;
        r.name = name;
        if (zones.empty())
        {
            r.message = missing > 0 ? "None of its samples were found next to " + name : "No playable zones found in " + name;
            return r;
        }
        r.layers = toLayers (zones, files);
        r.ok = true;
        r.message = "Imported " + name + ": " + count (r.layers.size(), "layer");
        if (missing > 0)
            r.message << " (" << count (missing, "sample") << " not found)";
        if (! ignored.empty())
        {
            juce::StringArray list;
            for (const auto& o : ignored)
                if (list.size() < 4)
                    list.add (o);
            r.message << ". Not supported, left out: " << list.joinIntoString (", ") << (ignored.size() > 4 ? "…" : "");
        }
        return r;
    }

    // Finds a sample although the file was made on a system that ignores upper and lower case
    juce::File findFile (const juce::File& folder, juce::String path)
    {
        path = path.replaceCharacter ('\\', '/').trim();
        if (path.isEmpty())
            return {};
        const auto direct = juce::File::isAbsolutePath (path) ? juce::File (path) : folder.getChildFile (path);
        if (direct.existsAsFile())
            return direct;
        auto here = folder;
        for (const auto& part : juce::StringArray::fromTokens (path, "/", ""))
        {
            if (part.isEmpty() || part == ".")
                continue;
            if (part == "..") { here = here.getParentDirectory(); continue; }
            auto next = here.getChildFile (part);
            if (! next.exists())
                for (const auto& entry : juce::RangedDirectoryIterator (here, false, "*", juce::File::findFilesAndDirectories))
                    if (entry.getFile().getFileName().equalsIgnoreCase (part))
                        next = entry.getFile();
            if (! next.exists())
                return {};
            here = next;
        }
        return here.existsAsFile() ? here : juce::File();
    }

    // =====================================================================================
    // SFZ
    // =====================================================================================
    int sfzNote (const juce::String& text)
    {
        const auto t = text.trim().toLowerCase();
        if (t.isEmpty())
            return -1;
        if (t.containsOnly ("-0123456789"))
            return t.getIntValue();
        static const int steps[] = { 9, 11, 0, 2, 4, 5, 7 };
        if (t[0] < 'a' || t[0] > 'g')
            return -1;
        int note = steps[t[0] - 'a'], i = 1;
        if (t[i] == '#') { ++note; ++i; }
        else if (t[i] == 'b') { --note; ++i; }
        return note + (t.substring (i).getIntValue() + 1) * 12;   // c4 = 60
    }

    // The text with comments gone, #include files put in and #define names replaced
    juce::String sfzText (const juce::File& file, const juce::File& root, std::vector<std::pair<juce::String, juce::String>>& defines, int depth)
    {
        auto text = file.loadFileAsString();
        for (int a; (a = text.indexOf ("/*")) >= 0;)
        {
            const int b = text.indexOf (a + 2, "*/");
            text = text.substring (0, a) + (b >= 0 ? text.substring (b + 2) : juce::String());
        }
        juce::String out;
        for (auto line : juce::StringArray::fromLines (text))
        {
            if (const int c = line.indexOf ("//"); c >= 0)
                line = line.substring (0, c);
            const auto trimmed = line.trim();
            if (trimmed.startsWith ("#include"))
            {
                const auto name = trimmed.fromFirstOccurrenceOf ("\"", false, false).upToFirstOccurrenceOf ("\"", false, false);
                if (depth < 16)
                    if (const auto f = findFile (root, name); f.existsAsFile())
                        out << sfzText (f, root, defines, depth + 1) << "\n";
                continue;
            }
            if (trimmed.startsWith ("#define"))
            {
                const auto parts = juce::StringArray::fromTokens (trimmed, " \t", "");
                if (parts.size() >= 3)
                {
                    defines.erase (std::remove_if (defines.begin(), defines.end(), [&] (const auto& d) { return d.first == parts[1]; }), defines.end());
                    defines.push_back ({ parts[1], parts[2] });
                    std::sort (defines.begin(), defines.end(), [] (const auto& a, const auto& b) { return a.first.length() > b.first.length(); });
                }
                continue;
            }
            if (line.containsChar ('$'))
                for (const auto& [name, value] : defines)
                    line = line.replace (name, value);
            out << line << "\n";
        }
        return out;
    }

    // Splits a line's "name=value name=value"; values may contain spaces
    void readOpcodes (const juce::String& line, Opcodes& into)
    {
        auto isName = [] (juce::juce_wchar c) { return juce::CharacterFunctions::isLetterOrDigit (c) || c == '_' || c == '#'; };
        std::vector<std::pair<int, int>> names;   // start, position of '='
        for (int i = 0; i < line.length(); ++i)
            if (line[i] == '=')
            {
                int a = i;
                while (a > 0 && isName (line[a - 1]))
                    --a;
                if (a < i && (a == 0 || juce::CharacterFunctions::isWhitespace (line[a - 1])))
                    names.push_back ({ a, i });
            }
        for (size_t k = 0; k < names.size(); ++k)
        {
            const int end = k + 1 < names.size() ? names[k + 1].first : line.length();
            into[line.substring (names[k].first, names[k].second).toLowerCase()] = line.substring (names[k].second + 1, end).trim();
        }
    }

    Result loadSfz (const juce::File& file)
    {
        std::vector<std::pair<juce::String, juce::String>> defines;
        const auto folder = file.getParentDirectory();
        const auto text = sfzText (file, folder, defines, 0);

        // Walk through the headers; each kind clears the ones below it
        Opcodes control, levels[4];   // global, master, group, region
        std::vector<Opcodes> regions;
        int level = -1;               // -1 = control or something we don't use
        bool inControl = false;
        auto closeRegion = [&]
        {
            if (level == 3)
            {
                auto all = levels[0];
                for (int i = 1; i < 4; ++i)
                    for (const auto& [k, v] : levels[i])
                        all[k] = v;
                all["#path"] = control["default_path"];
                all["#offset"] = juce::String (control["note_offset"].getIntValue() + 12 * control["octave_offset"].getIntValue());
                regions.push_back (all);
            }
        };
        for (const auto& line : juce::StringArray::fromLines (text))
        {
            int pos = 0;
            while (pos < line.length())
            {
                const int open = line.indexOfChar (pos, '<');
                const auto part = open < 0 ? line.substring (pos) : line.substring (pos, open);
                if (part.isNotEmpty() && (inControl || level >= 0))
                    readOpcodes (part, inControl ? control : levels[level]);
                if (open < 0)
                    break;
                const int close = line.indexOfChar (open, '>');
                if (close < 0)
                    break;
                closeRegion();
                const auto header = line.substring (open + 1, close).trim().toLowerCase();
                inControl = header == "control";
                level = header == "global" ? 0 : header == "master" ? 1 : header == "group" ? 2 : header == "region" ? 3 : -1;
                if (level >= 0)
                    for (int i = level; i < 4; ++i)
                        levels[i].clear();
                pos = close + 1;
            }
        }
        closeRegion();

        static const std::set<juce::String> understood {
            "sample", "key", "lokey", "hikey", "pitch_keycenter", "lovel", "hivel", "volume", "pan", "tune", "pitch", "transpose", "pitch_keytrack",
            "seq_length", "seq_position", "lorand", "hirand", "trigger", "loop_mode", "loopmode", "loop_start", "loopstart", "loop_end", "loopend",
            "loop_crossfade", "offset", "end", "ampeg_attack", "ampeg_decay", "ampeg_sustain", "ampeg_release", "group", "off_by", "amp_veltrack",
            "sw_last", "sw_lokey", "sw_hikey", "sw_default", "sw_label", "xfin_lovel", "xfin_hivel", "xfout_lovel", "xfout_hivel", "xfin_lokey",
            "xfin_hikey", "xfout_lokey", "xfout_hikey", "cutoff", "resonance", "fil_type", "polyphony", "note_polyphony", "rt_decay", "amplitude",
            "group_label", "region_label", "master_label", "global_label", "group_volume", "master_volume", "global_volume", "ampeg_hold", "ampeg_delay",
            "off_mode", "#path", "#offset" };

        Files files;
        std::vector<Zone> zones;
        std::set<juce::String> ignored;
        std::map<juce::String, int> chokes;
        int missing = 0;
        for (auto& o : regions)
        {
            auto has = [&o] (const char* k) { return o.count (k) > 0; };
            auto num = [&o] (const char* k, double fallback) { const auto it = o.find (k); return it != o.end() ? it->second.getDoubleValue() : fallback; };
            auto note = [&o] (const char* k, int fallback)
            {
                const auto it = o.find (k);
                const int n = it != o.end() ? sfzNote (it->second) : -2;
                return n == -2 ? fallback : n < 0 ? -1 : juce::jlimit (0, 127, n + o["#offset"].getIntValue());
            };
            for (const auto& [name, value] : o)
                if (understood.count (name) == 0 && ! name.startsWith ("label_") && ! name.startsWith ("set_"))
                    ignored.insert (name);

            const auto sample = o["sample"];
            if (sample.isEmpty() || sample.startsWithChar ('*'))   // *sine and the like: made by the player, not a file
                continue;
            Zone z;
            z.file = findFile (folder, o["#path"].replaceCharacter ('\\', '/') + sample);
            if (z.file == juce::File())
            {
                ++missing;
                continue;
            }
            const auto& info = files.get (z.file);

            if (has ("key"))
                z.lo = z.hi = z.root = note ("key", 60);
            z.lo = note ("lokey", z.lo);
            z.hi = note ("hikey", z.hi);
            if (z.lo < 0 && z.hi < 0)
                continue;   // only triggered by controllers
            z.lo = juce::jmax (0, z.lo);
            z.hi = juce::jmax (0, z.hi);
            z.root = o["pitch_keycenter"] == "sample" && info.root >= 0 ? info.root : note ("pitch_keycenter", z.root);
            if (z.root < 0) z.root = 60;
            z.vlo = (int) num ("lovel", 0);
            z.vhi = (int) num ("hivel", 127);

            // Crossfades: ours are centred on the edge of the zone
            if (has ("xfin_hivel"))  { const int a = (int) num ("xfin_lovel", 0), b = (int) num ("xfin_hivel", 0); z.velFade = juce::jmax (z.velFade, b - a); z.vlo = (a + b) / 2 + 1; }
            if (has ("xfout_lovel")) { const int a = (int) num ("xfout_lovel", 127), b = (int) num ("xfout_hivel", 127); z.velFade = juce::jmax (z.velFade, b - a); z.vhi = (a + b) / 2; }
            if (has ("xfin_hikey"))  { const int a = note ("xfin_lokey", 0), b = note ("xfin_hikey", 0); z.keyFade = juce::jmax (z.keyFade, b - a); z.lo = (a + b) / 2 + 1; }
            if (has ("xfout_lokey")) { const int a = note ("xfout_lokey", 127), b = note ("xfout_hikey", 127); z.keyFade = juce::jmax (z.keyFade, b - a); z.hi = (a + b) / 2; }

            z.keyTrack = num ("pitch_keytrack", 100);
            z.semitones = num ("transpose", 0) + num (has ("tune") ? "tune" : "pitch", 0) * 0.01;
            z.volume = num ("volume", 0) + num ("group_volume", 0) + num ("master_volume", 0) + num ("global_volume", 0);
            if (has ("amplitude"))
                z.volume += juce::Decibels::gainToDecibels (num ("amplitude", 100) * 0.01, -60.0);
            z.pan = num ("pan", 0) * 0.5;
            z.velToVol = num ("amp_veltrack", 100);

            const auto mode = has ("loop_mode") ? o["loop_mode"] : o["loopmode"];
            z.loopStart = (juce::int64) num (has ("loop_start") ? "loop_start" : "loopstart", (double) info.loopStart);
            z.loopEnd = (juce::int64) num (has ("loop_end") ? "loop_end" : "loopend", (double) info.loopEnd);
            if (mode.startsWith ("loop") && z.loopEnd <= 0)
            {
                z.loopStart = juce::jmax ((juce::int64) 0, z.loopStart);
                z.loopEnd = info.length - 1;
            }
            z.loops = mode.isEmpty() ? info.loopEnd > info.loopStart && info.loopStart >= 0 : mode.startsWith ("loop");
            z.loopFadeMs = num ("loop_crossfade", 0) * 1000.0;
            z.start = (juce::int64) num ("offset", 0);
            z.end = (juce::int64) num ("end", -1);
            if (has ("end") && z.end < 0)
                continue;   // end=-1 switches the region off

            z.attack = num ("ampeg_attack", 0) + num ("ampeg_delay", 0);
            z.decay = num ("ampeg_decay", 0) + num ("ampeg_hold", 0);
            z.sustain = num ("ampeg_sustain", 100);
            z.release = num ("ampeg_release", 0.02);
            if (mode == "one_shot")
                z.release = 20.0;   // plays on after the key comes up

            const auto trigger = o["trigger"];
            z.trigger = trigger.startsWith ("release") ? "release" : trigger == "legato" ? "legato" : trigger == "first" ? "first" : "attack";
            z.releaseDecayMs = num ("rt_decay", 0) > 0 ? 8686.0 / num ("rt_decay", 1) : 0.0;
            if (const auto by = o["off_by"]; by.isNotEmpty() && by == o["group"])
                z.choke = chokes.emplace (by, (int) chokes.size() % 16 + 1).first->second;
            if (has ("polyphony"))
                z.polyphony = juce::jmax (1, (int) num ("polyphony", 32));

            if (has ("sw_last"))
            {
                z.keyswitch = note ("sw_last", -1);
                z.articulation = o["sw_label"].isNotEmpty() ? o["sw_label"] : "Keyswitch " + SampleTools::noteName (juce::jmax (0, z.keyswitch));
            }
            if (has ("cutoff"))
            {
                z.cutoff = num ("cutoff", 0);
                z.resonance = num ("resonance", 0);
                const auto type = o["fil_type"];
                z.filterType = type.startsWith ("hpf") ? 3 : type.startsWith ("bpf") ? 2 : type == "lpf_4p" || type == "lpf_6p" ? 0 : 1;
            }
            z.seqLength = (int) num ("seq_length", 1);
            z.seqPosition = (int) num ("seq_position", 1);
            z.random = has ("lorand") || has ("hirand");
            z.order = z.random ? num ("lorand", 0) : z.seqPosition;

            z.name = o["region_label"];
            const auto label = o["group_label"].isNotEmpty() ? o["group_label"] : o["master_label"];
            z.group = label.isNotEmpty() ? label : z.trigger == "release" ? file.getFileNameWithoutExtension() + " releases" : file.getFileNameWithoutExtension();
            zones.push_back (z);
        }
        return finish (zones, files, file.getFileNameWithoutExtension(), missing, ignored);
    }

    // =====================================================================================
    // DecentSampler
    // =====================================================================================
    Result loadDspreset (const juce::File& file, const juce::String& name)
    {
        Result fail;
        fail.name = name;
        const auto xml = juce::parseXML (file);
        const auto* groupsXml = xml != nullptr ? xml->getChildByName ("groups") : nullptr;
        if (groupsXml == nullptr)
        {
            fail.message = file.getFileName() + " isn't a DecentSampler preset";
            return fail;
        }

        auto gainDb = [] (const juce::String& v) { return v.trim().toLowerCase().endsWith ("db") ? v.getDoubleValue() : juce::Decibels::gainToDecibels (v.getDoubleValue(), -60.0); };
        Files files;
        std::vector<Zone> zones;
        std::map<juce::String, int> chokes;
        int missing = 0, groupNumber = 0;
        for (const auto* g : groupsXml->getChildWithTagNameIterator ("group"))
        {
            ++groupNumber;
            if (! g->getBoolAttribute ("enabled", true))
                continue;
            for (const auto* s : g->getChildWithTagNameIterator ("sample"))
            {
                // Settings can stand on the sample, its group or all groups
                auto text = [&] (const char* k, const juce::String& fallback = {})
                {
                    for (const auto* e : { s, g, groupsXml })
                        if (e->hasAttribute (k))
                            return e->getStringAttribute (k);
                    return fallback;
                };
                auto num = [&] (const char* k, double fallback) { const auto t = text (k); return t.isEmpty() ? fallback : t.getDoubleValue(); };

                Zone z;
                z.file = findFile (file.getParentDirectory(), s->getStringAttribute ("path"));
                if (z.file == juce::File())
                {
                    ++missing;
                    continue;
                }
                const auto& info = files.get (z.file);
                z.root = (int) num ("rootNote", 60);
                z.lo = (int) num ("loNote", 0);
                z.hi = (int) num ("hiNote", 127);
                z.vlo = (int) num ("loVel", 0);
                z.vhi = (int) num ("hiVel", 127);
                z.keyTrack = num ("pitchKeyTrack", 1) * 100.0;
                z.semitones = s->getDoubleAttribute ("tuning", 0) + g->getDoubleAttribute ("groupTuning", g->getDoubleAttribute ("tuning", 0))
                              + groupsXml->getDoubleAttribute ("globalTuning", 0);
                for (const auto* e : { s, g, groupsXml })
                    if (e->hasAttribute ("volume"))
                        z.volume += gainDb (e->getStringAttribute ("volume"));
                z.pan = num ("pan", 0) * 0.5;
                z.velToVol = num ("ampVelTrack", 1) * 100.0;
                z.start = (juce::int64) num ("start", 0);
                z.end = (juce::int64) num ("end", -1);
                z.loops = text ("loopEnabled").getIntValue() != 0 || text ("loopEnabled") == "true"
                          || (text ("loopEnabled").isEmpty() && info.loopEnd > info.loopStart && info.loopStart >= 0);
                z.loopStart = (juce::int64) num ("loopStart", (double) juce::jmax ((juce::int64) 0, info.loopStart));
                z.loopEnd = (juce::int64) num ("loopEnd", (double) (info.loopEnd > 0 ? info.loopEnd : info.length - 1));
                z.loopFadeMs = num ("loopCrossfade", 0) * 1000.0 / juce::jmax (1.0, info.rate);
                z.attack = num ("attack", 0);
                z.decay = num ("decay", 0);
                z.sustain = num ("sustain", 1) * 100.0;
                z.release = num ("release", 0.02);
                const auto trigger = text ("trigger", "attack");
                z.trigger = trigger == "release" || trigger == "first" || trigger == "legato" ? trigger : "attack";
                const auto mode = text ("seqMode", "always");
                z.random = mode == "random" || mode == "true_random";
                z.seqLength = mode == "round_robin" ? juce::jmax (2, (int) num ("seqLength", 2)) : 1;
                z.order = num ("seqPosition", 1);
                if (const auto by = text ("silencedByTags"); by.isNotEmpty() && text ("tags").isNotEmpty())
                {
                    const auto mine = juce::StringArray::fromTokens (text ("tags"), ",", "");
                    for (const auto& tag : juce::StringArray::fromTokens (by, ",", ""))
                        if (mine.contains (tag.trim()) || mine.contains (tag))
                            z.choke = chokes.emplace (tag.trim(), (int) chokes.size() % 16 + 1).first->second;
                }
                z.group = g->getStringAttribute ("name", g->getStringAttribute ("tags", name + (groupsXml->getNumChildElements() > 1 ? " " + juce::String (groupNumber) : juce::String())));
                zones.push_back (z);
            }
        }
        std::set<juce::String> ignored;
        if (xml->getChildByName ("effects") != nullptr) ignored.insert ("effects");
        if (xml->getChildByName ("modulators") != nullptr) ignored.insert ("modulators");
        return finish (zones, files, name, missing, ignored);
    }

    // =====================================================================================
    // SoundFont 2
    // =====================================================================================
    class SoundFont
    {
    public:
        explicit SoundFont (const juce::File& f) : stream (f)
        {
            if (! stream.openedOk() || id() != "RIFF") return;
            stream.readInt();
            if (id() != "sfbk") return;
            readChunks (stream.getTotalLength());
            valid = smplPosition > 0 && presets.size() > 1 && instruments.size() > 1 && samples.size() > 1;
        }

        struct Header { juce::String name; int number = 0, bank = 0, bag = 0; };
        struct Sample { juce::String name; juce::int64 start = 0, end = 0, loopStart = 0, loopEnd = 0; int rate = 44100, pitch = 60, correction = 0, link = 0, type = 1; };
        struct Generator { int op = 0, amount = 0; };   // amount as unsigned 16 bits
        using Values = std::map<int, int>;

        bool valid = false;
        std::vector<Header> presets, instruments;
        std::vector<int> presetBags, instrumentBags;
        std::vector<Generator> presetGenerators, instrumentGenerators;
        std::vector<Sample> samples;

        // The zones of a preset or instrument: its generators, with the global zone's filled in
        static std::vector<Values> zonesOf (const std::vector<Header>& headers, const std::vector<int>& bags, const std::vector<Generator>& generators, int index, int terminal)
        {
            std::vector<Values> out;
            Values global;
            if (index < 0 || index + 1 >= (int) headers.size())
                return out;
            const int first = headers[(size_t) index].bag, last = headers[(size_t) index + 1].bag;
            for (int b = first; b < last && b + 1 < (int) bags.size(); ++b)
            {
                Values v;
                for (int g = bags[(size_t) b]; g < bags[(size_t) b + 1] && g < (int) generators.size(); ++g)
                    v[generators[(size_t) g].op] = generators[(size_t) g].amount;
                if (v.count (terminal) == 0)
                {
                    if (b == first)
                        global = v;
                    continue;
                }
                for (const auto& [op, amount] : global)
                    v.emplace (op, amount);
                out.push_back (v);
            }
            return out;
        }

        // Writes a sample (two for stereo) as a WAV file
        bool write (const juce::File& file, const Sample& left, const Sample* right)
        {
            const int length = (int) (left.end - left.start);
            if (length <= 0)
                return false;
            juce::AudioBuffer<float> audio (right != nullptr ? 2 : 1, length);
            audio.clear();
            read (left, audio, 0);
            if (right != nullptr)
                read (*right, audio, 1);
            juce::WavAudioFormat wav;
            std::unique_ptr<juce::OutputStream> out (file.createOutputStream().release());
            if (out == nullptr)
                return false;
            auto writer = wav.createWriterFor (out, juce::AudioFormatWriterOptions{}.withSampleRate (left.rate).withNumChannels (audio.getNumChannels())
                                                                                      .withBitsPerSample (sm24Position > 0 ? 24 : 16));
            return writer != nullptr && writer->writeFromAudioSampleBuffer (audio, 0, length);
        }

    private:
        juce::FileInputStream stream;
        juce::int64 smplPosition = 0, smplBytes = 0, sm24Position = 0;

        juce::String id()
        {
            char c[5] {};
            stream.read (c, 4);
            return juce::String::fromUTF8 (c);
        }
        juce::String fixedName()
        {
            char c[21] {};
            stream.read (c, 20);
            for (auto& x : c)
                if (x != 0 && (x < 32 || x > 126)) x = '_';
            return juce::String (c).trim();
        }

        void readChunks (juce::int64 end)
        {
            while (stream.getPosition() + 8 <= end)
            {
                const auto name = id();
                const auto size = (juce::int64) (juce::uint32) stream.readInt();
                const auto next = stream.getPosition() + size + (size & 1);
                if (name == "LIST")
                {
                    id();
                    readChunks (juce::jmin (end, next));
                }
                else if (name == "smpl") { smplPosition = stream.getPosition(); smplBytes = size; }
                else if (name == "sm24") sm24Position = stream.getPosition();
                else if (name == "phdr")
                    for (int i = 0; i < size / 38; ++i)
                    {
                        Header h;
                        h.name = fixedName();
                        h.number = u16(); h.bank = u16(); h.bag = u16();
                        stream.skipNextBytes (12);
                        presets.push_back (h);
                    }
                else if (name == "inst")
                    for (int i = 0; i < size / 22; ++i)
                    {
                        Header h;
                        h.name = fixedName();
                        h.bag = u16();
                        instruments.push_back (h);
                    }
                else if (name == "pbag" || name == "ibag")
                    for (int i = 0; i < size / 4; ++i)
                    {
                        (name == "pbag" ? presetBags : instrumentBags).push_back (u16());
                        u16();
                    }
                else if (name == "pgen" || name == "igen")
                    for (int i = 0; i < size / 4; ++i)
                    {
                        Generator g;
                        g.op = u16(); g.amount = u16();
                        (name == "pgen" ? presetGenerators : instrumentGenerators).push_back (g);
                    }
                else if (name == "shdr")
                    for (int i = 0; i < size / 46; ++i)
                    {
                        Sample s;
                        s.name = fixedName();
                        s.start = u32(); s.end = u32(); s.loopStart = u32(); s.loopEnd = u32();
                        s.rate = juce::jlimit (400, 400000, (int) u32());
                        s.pitch = (juce::uint8) stream.readByte();
                        s.correction = (signed char) stream.readByte();
                        s.link = u16(); s.type = u16();
                        samples.push_back (s);
                    }
                if (! stream.setPosition (next))
                    return;
            }
        }
        int u16() { return (juce::uint16) stream.readShort(); }
        juce::int64 u32() { return (juce::uint32) stream.readInt(); }

        void read (const Sample& s, juce::AudioBuffer<float>& into, int channel)
        {
            const int num = (int) juce::jmin (s.end - s.start, (juce::int64) into.getNumSamples(), smplBytes / 2 - s.start);
            if (num <= 0)
                return;
            std::vector<juce::int16> high ((size_t) num);
            stream.setPosition (smplPosition + s.start * 2);
            stream.read (high.data(), num * 2);
            std::vector<juce::uint8> low;
            if (sm24Position > 0)
            {
                low.resize ((size_t) num);
                stream.setPosition (sm24Position + s.start);
                stream.read (low.data(), num);
            }
            auto* d = into.getWritePointer (channel);
            for (int i = 0; i < num; ++i)
                d[i] = (float) ((int) (juce::int16) juce::ByteOrder::swapIfBigEndian ((juce::uint16) high[(size_t) i]) * 256 + (low.empty() ? 0 : low[(size_t) i])) / 8388608.0f;
        }
    };

    Result loadSf2 (const juce::File& file, const juce::File& outputFolder, int choice)
    {
        Result r;
        r.name = file.getFileNameWithoutExtension();
        SoundFont sf (file);
        if (! sf.valid)
        {
            r.message = file.getFileName() + " isn't a SoundFont 2 file";
            return r;
        }

        // In bank and program order, as their players list them
        std::vector<int> order;
        for (int i = 0; i + 1 < (int) sf.presets.size(); ++i)
            order.push_back (i);
        std::stable_sort (order.begin(), order.end(), [&] (int a, int b)
        {
            const auto &x = sf.presets[(size_t) a], &y = sf.presets[(size_t) b];
            return std::tie (x.bank, x.number) < std::tie (y.bank, y.number);
        });
        if (choice < 0 && order.size() > 1)
        {
            for (const int i : order)
            {
                const auto& p = sf.presets[(size_t) i];
                r.choices.add ((p.bank > 0 ? juce::String (p.bank) + ":" : juce::String()) + juce::String (p.number + 1) + " " + p.name);
            }
            r.ok = true;
            r.message = "Choose a sound";
            return r;
        }
        const int preset = order[(size_t) juce::jlimit (0, (int) order.size() - 1, choice)];
        const auto presetName = sf.presets[(size_t) preset].name;

        enum { startOffset = 0, endOffset = 1, loopStartOffset = 2, loopEndOffset = 3, startCoarse = 4, filterFc = 8, filterQ = 9, endCoarse = 12, panGen = 17,
               attack = 34, hold = 35, decay = 36, sustain = 37, release = 38, instrument = 41, keyRange = 43, velRange = 44, loopStartCoarse = 45,
               attenuation = 48, loopEndCoarse = 50, coarse = 51, fine = 52, sampleId = 53, sampleModes = 54, scale = 56, exclusive = 57, rootKey = 58 };
        auto signed16 = [] (int v) { return (int) (juce::int16) (juce::uint16) v; };

        const auto folder = outputFolder.getChildFile (juce::File::createLegalFileName (r.name + " - " + presetName)).getNonexistentSibling (false);
        if (folder.createDirectory().failed())
        {
            r.message = "Couldn't create " + folder.getFullPathName();
            return r;
        }

        Files files;
        std::vector<Zone> zones;
        std::map<std::pair<int, int>, juce::File> written;
        for (const auto& pz : SoundFont::zonesOf (sf.presets, sf.presetBags, sf.presetGenerators, preset, instrument))
        {
            const auto inst = SoundFont::zonesOf (sf.instruments, sf.instrumentBags, sf.instrumentGenerators, pz.at (instrument), sampleId);
            std::vector<bool> used (inst.size(), false);
            for (size_t n = 0; n < inst.size(); ++n)
            {
                const auto& iz = inst[n];
                if (used[n])
                    continue;
                // The instrument's value (or the format's default) plus the preset's offset
                auto value = [&] (int op, int fallback)
                {
                    const auto a = iz.find (op), b = pz.find (op);
                    return (a != iz.end() ? signed16 (a->second) : fallback) + (b != pz.end() ? signed16 (b->second) : 0);
                };
                auto own = [&] (int op, int fallback) { const auto a = iz.find (op); return a != iz.end() ? signed16 (a->second) : fallback; };
                auto range = [&] (int op, int& lo, int& hi)
                {
                    for (const auto* v : { &iz, &pz })
                        if (const auto it = v->find (op); it != v->end())
                        {
                            lo = juce::jmax (lo, it->second & 0xff);
                            hi = juce::jmin (hi, it->second >> 8);
                        }
                };
                auto seconds = [] (int timecents) { return timecents <= -11000 ? 0.0 : std::exp2 (timecents / 1200.0); };

                Zone z;
                range (keyRange, z.lo, z.hi);
                range (velRange, z.vlo, z.vhi);
                const int index = iz.at (sampleId);
                if (z.lo > z.hi || z.vlo > z.vhi || index + 1 >= (int) sf.samples.size())
                    continue;
                const auto& s = sf.samples[(size_t) index];
                if ((s.type & 0x8000) != 0)
                    continue;   // in the ROM of a sound card
                if ((s.type & 0x10) != 0)
                {
                    r.message = "This SoundFont's samples are compressed (SF3), which isn't supported";
                    return r;
                }

                // The other half of a stereo sample is in a zone of its own, with the same range
                const SoundFont::Sample* other = nullptr;
                int otherIndex = -1;
                if (s.type == 2 || s.type == 4)
                    for (size_t m = n + 1; m < inst.size() && other == nullptr; ++m)
                        if (! used[m] && inst[m].at (sampleId) == s.link && s.link + 1 < (int) sf.samples.size()
                            && inst[m].count (keyRange) == iz.count (keyRange) && inst[m].count (velRange) == iz.count (velRange)
                            && (iz.count (keyRange) == 0 || inst[m].at (keyRange) == iz.at (keyRange))
                            && (iz.count (velRange) == 0 || inst[m].at (velRange) == iz.at (velRange)))
                        {
                            const auto& o = sf.samples[(size_t) s.link];
                            if (o.rate == s.rate && o.pitch == s.pitch)
                            {
                                other = &o;
                                otherIndex = s.link;
                                used[m] = true;
                            }
                        }
                const bool swapped = other != nullptr && s.type == 2;   // 2 = this is the right half
                const auto& left = swapped ? *other : s;
                const auto* right = other == nullptr ? nullptr : swapped ? &s : other;

                auto& wav = written[{ index, otherIndex }];
                if (wav == juce::File())
                {
                    wav = folder.getNonexistentChildFile (juce::File::createLegalFileName (s.name.isNotEmpty() ? s.name : "Sample"), ".wav", false);
                    if (! sf.write (wav, left, right))
                    {
                        r.message = "Couldn't write samples to " + folder.getFullPathName();
                        return r;
                    }
                }
                z.file = wav;
                z.name = s.name;
                z.group = presetName;
                z.start = own (startOffset, 0) + own (startCoarse, 0) * 32768;
                const auto length = s.end - s.start;
                z.end = length - 1 + own (endOffset, 0) + own (endCoarse, 0) * 32768;
                z.loopStart = s.loopStart - s.start + own (loopStartOffset, 0) + own (loopStartCoarse, 0) * 32768;
                z.loopEnd = s.loopEnd - s.start - 1 + own (loopEndOffset, 0) + own (loopEndCoarse, 0) * 32768;
                z.loops = (own (sampleModes, 0) & 1) != 0 && z.loopEnd > z.loopStart;
                const int root = own (rootKey, -1);
                z.root = root >= 0 ? root : s.pitch <= 127 ? s.pitch : 60;
                z.semitones = value (coarse, 0) + (value (fine, 0) + s.correction) * 0.01;
                z.keyTrack = value (scale, 100);
                z.pan = other != nullptr ? 0.0 : value (panGen, 0) * 0.1;
                z.volume = -value (attenuation, 0) * 0.04;   // players use 0.4 of the written amount, as the original hardware did
                z.attack = seconds (value (attack, -12000));
                z.decay = seconds (value (decay, -12000)) + seconds (value (hold, -12000));
                z.sustain = 100.0 * std::pow (10.0, -juce::jlimit (0, 1440, value (sustain, 0)) / 200.0);
                z.release = juce::jmax (0.02, seconds (value (release, -12000)));
                z.cutoff = 8.176 * std::exp2 (value (filterFc, 13500) / 1200.0);
                z.resonance = value (filterQ, 0) * 0.1;
                z.choke = juce::jlimit (0, 16, own (exclusive, 0) == 0 ? 0 : (own (exclusive, 0) - 1) % 16 + 1);
                zones.push_back (z);
            }
        }
        r = finish (zones, files, presetName, 0, {});
        if (! r.ok)
            folder.deleteFile();   // still empty
        return r;
    }

    // =====================================================================================
    // packed files
    // =====================================================================================
    bool unpack (const juce::File& file, const juce::File& folder, juce::String& error)
    {
        juce::ZipFile zip (file);
        if (zip.getNumEntries() == 0)
        {
            error = file.getFileName() + " can't be opened";
            return false;
        }
        if (folder.createDirectory().failed())
        {
            error = "Couldn't create " + folder.getFullPathName();
            return false;
        }
        if (const auto done = zip.uncompressTo (folder, true); done.failed())
        {
            error = done.getErrorMessage();
            return false;
        }
        return true;
    }

    Result loadLibrary (const juce::File& file, const juce::File& outputFolder, int choice)
    {
        Result r;
        r.name = file.getFileNameWithoutExtension();

        // Which presets it holds can be read without unpacking it
        juce::StringArray presets;
        {
            juce::ZipFile zip (file);
            for (int i = 0; i < zip.getNumEntries(); ++i)
                if (const auto name = zip.getEntry (i)->filename; name.endsWithIgnoreCase (".dspreset") && ! name.contains ("__MACOSX"))
                    presets.add (name);
        }
        presets.sortNatural();
        if (presets.isEmpty())
        {
            r.message = "No DecentSampler presets in " + file.getFileName();
            return r;
        }
        auto title = [] (const juce::String& path) { return path.fromLastOccurrenceOf ("/", false, false).upToLastOccurrenceOf (".", false, false); };
        if (choice < 0 && presets.size() > 1)
        {
            for (const auto& p : presets)
                r.choices.add (title (p));
            r.ok = true;
            r.message = "Choose a sound";
            return r;
        }
        const auto wanted = presets[juce::jlimit (0, presets.size() - 1, choice)];

        // Unpacked once; another preset of the same library uses the same files
        const auto folder = outputFolder.getChildFile (juce::File::createLegalFileName (r.name));
        if (! folder.getChildFile (wanted).existsAsFile() && ! unpack (file, folder, r.message))
            return r;
        return loadDspreset (folder.getChildFile (wanted), title (wanted));
    }

    Result loadKit (const juce::File& file, const juce::File& outputFolder)
    {
        Result r;
        r.name = file.getFileNameWithoutExtension();
        const auto folder = outputFolder.getChildFile (juce::File::createLegalFileName (r.name)).getNonexistentSibling (false);
        if (! unpack (file, folder, r.message))
            return r;
        r.preset = juce::JSON::parse (folder.getChildFile ("kit.json"));
        auto* layers = r.preset["instrument"]["layers"].getArray();
        if (layers == nullptr)
        {
            r.message = file.getFileName() + " isn't an mtyaSampler kit";
            return r;
        }
        int missing = 0;
        for (auto& l : *layers)
            if (auto* samples = l["samples"].getArray())
                for (auto& s : *samples)
                {
                    const auto name = SampleTools::fileOf (s);
                    if (! name.startsWith ("samples/"))
                        continue;
                    const auto f = folder.getChildFile (name);
                    missing += f.existsAsFile() && f.isAChildOf (folder) ? 0 : 1;
                    if (s.isObject())
                        set (s, "file", f.getFullPathName());
                    else
                        s = f.getFullPathName();
                }
        r.ok = true;
        r.message = "Loaded " + r.name + (missing > 0 ? " (" + count (missing, "sample") + " missing)" : juce::String());
        return r;
    }
}

bool canLoad (const juce::File& f) { return f.hasFileExtension ("sfz;dspreset;dslibrary;sf2;mtyakit"); }

Result load (const juce::File& file, const juce::File& outputFolder, int choice)
{
    if (file.existsAsFile())
    {
        if (file.hasFileExtension ("sfz"))       return loadSfz (file);
        if (file.hasFileExtension ("dspreset"))  return loadDspreset (file, file.getFileNameWithoutExtension());
        if (file.hasFileExtension ("dslibrary")) return loadLibrary (file, outputFolder, choice);
        if (file.hasFileExtension ("sf2"))       return loadSf2 (file, outputFolder, choice);
        if (file.hasFileExtension ("mtyakit"))   return loadKit (file, outputFolder);
    }
    Result r;
    r.message = file.existsAsFile() ? "That kind of file can't be imported" : file.getFileName() + " wasn't found";
    return r;
}

juce::String saveKit (const juce::File& destination, const juce::var& preset, int& numSamples)
{
    numSamples = 0;
    auto copy = preset.clone();
    auto* layers = copy["instrument"]["layers"].getArray();
    if (layers == nullptr)
        return "There's no instrument to save";
    const auto sampleFolder = copy["instrument"]["sampleFolder"].toString();

    juce::ZipFile::Builder zip;
    std::map<juce::String, juce::String> packed;   // file on disk → name in the kit
    juce::StringArray names;
    for (auto& l : *layers)
        if (auto* samples = l["samples"].getArray())
            for (auto& s : *samples)
            {
                const auto name = SampleTools::fileOf (s);
                const auto f = SampleTools::locate (name, sampleFolder);
                if (! f.existsAsFile())
                    continue;
                auto& inKit = packed[f.getFullPathName()];
                if (inKit.isEmpty())
                {
                    // Two files from different folders can have the same name
                    auto unique = f.getFileName();
                    for (int n = 2; names.contains (unique, true); ++n)
                        unique = f.getFileNameWithoutExtension() + "_" + juce::String (n) + f.getFileExtension();
                    names.add (unique);
                    inKit = "samples/" + unique;
                    zip.addFile (f, f.hasFileExtension ("wav;aif;aiff") ? 6 : 0, inKit);
                    ++numSamples;
                }
                if (s.isObject())
                    set (s, "file", inKit);
                else
                    s = inKit;
            }
    copy["instrument"].getDynamicObject()->removeProperty ("sampleFolder");

    const auto json = juce::JSON::toString (copy);
    zip.addEntry (std::make_unique<juce::MemoryInputStream> (json.toRawUTF8(), json.getNumBytesAsUTF8(), true),
                  9, "kit.json", juce::Time::getCurrentTime());
    juce::TemporaryFile temp (destination);
    {
        juce::FileOutputStream out (temp.getFile());
        if (! out.openedOk() || ! zip.writeToStream (out, nullptr))
            return "Couldn't write " + destination.getFullPathName();
    }
    return temp.overwriteTargetFileWithTemporary() ? juce::String() : "Couldn't write " + destination.getFullPathName();
}
}
