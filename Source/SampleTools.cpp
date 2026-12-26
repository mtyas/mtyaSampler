#include <set>
#include "SampleTools.h"
#include "InstrumentMap.h"
#include <map>

namespace SampleTools
{
    juce::File locate (const juce::String& nameIn, const juce::String& sampleFolder)
    {
        const auto name = nameIn.trim();
        if (name.isEmpty() || name.startsWith ("("))
            return {};
        if (juce::File::isAbsolutePath (name))
            return juce::File (name).existsAsFile() ? juce::File (name) : juce::File();

        if (juce::File::isAbsolutePath (sampleFolder))
        {
            const auto f = juce::File (sampleFolder).getChildFile (name);
            if (f.existsAsFile())
                return f;
        }
        const auto fileName = juce::File::createFileWithoutCheckingPath (name).getFileName();
        for (const auto& folder : SampleCache::defaultSearchFolders())
            if (folder.isDirectory())
            {
                juce::RangedDirectoryIterator it (folder, true, fileName, juce::File::findFiles);
                if (it != juce::RangedDirectoryIterator())
                    return it->getFile();
            }
        return {};
    }

    Audio read (const juce::File& file)
    {
        Audio a;
        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (reader == nullptr || reader->lengthInSamples <= 0)
            return a;
        const auto length = (int) juce::jmin (reader->lengthInSamples, (juce::int64) (reader->sampleRate * 600.0));
        const auto channels = (int) juce::jlimit (1u, 2u, reader->numChannels);
        a.buffer.setSize (channels, length);
        reader->read (&a.buffer, 0, length, 0, true, channels > 1);
        a.sampleRate = reader->sampleRate;
        a.bitsPerSample = (int) reader->bitsPerSample;
        a.formatName = reader->getFormatName();
        return a;
    }

    juce::var peaks (const juce::AudioBuffer<float>& b, int pairs)
    {
        juce::Array<juce::var> out;
        const int n = b.getNumSamples();
        if (n == 0)
            return out;
        pairs = juce::jmin (pairs, n);
        for (int i = 0; i < pairs; ++i)
        {
            const int a = (int) ((juce::int64) i * n / pairs), e = juce::jmax (a + 1, (int) ((juce::int64) (i + 1) * n / pairs));
            float mn = 0, mx = 0;
            for (int ch = 0; ch < b.getNumChannels(); ++ch)
            {
                const auto r = b.findMinMax (ch, a, e - a);
                mn = juce::jmin (mn, r.getStart());
                mx = juce::jmax (mx, r.getEnd());
            }
            out.add (juce::Array<juce::var> { std::round (mn * 1000.0f) / 1000.0f, std::round (mx * 1000.0f) / 1000.0f });
        }
        return out;
    }

    double detectPitchHz (const juce::AudioBuffer<float>& b, double sr)
    {
        // YIN on a window from the steady part (after the loudest point, skipping the attack)
        const int n = b.getNumSamples();
        const int window = (int) juce::jmin (4096.0, sr * 0.09);
        if (n < window * 2)
            return 0;
        int peakAt = 0;
        float peak = 0;
        const auto* d = b.getReadPointer (0);
        for (int i = 0; i < juce::jmin (n, (int) sr); ++i)
            if (std::abs (d[i]) > peak) { peak = std::abs (d[i]); peakAt = i; }
        const int start = juce::jmin (n - window * 2, peakAt + (int) (sr * 0.05));

        const int minTau = (int) (sr / 2000.0), maxTau = juce::jmin (window - 1, (int) (sr / 27.0));
        std::vector<float> diff ((size_t) maxTau + 1, 0.0f);
        for (int tau = 1; tau <= maxTau; ++tau)
        {
            float s = 0;
            for (int i = 0; i < window; ++i)
            {
                const auto x = d[start + i] - d[start + i + tau];
                s += x * x;
            }
            diff[(size_t) tau] = s;
        }
        // Cumulative mean normalised difference
        float running = 0;
        diff[0] = 1;
        for (int tau = 1; tau <= maxTau; ++tau)
        {
            running += diff[(size_t) tau];
            diff[(size_t) tau] = running > 0 ? diff[(size_t) tau] * (float) tau / running : 1.0f;
        }
        int best = -1;
        for (int tau = minTau; tau < maxTau; ++tau)
            if (diff[(size_t) tau] < 0.15f)
            {
                while (tau + 1 < maxTau && diff[(size_t) tau + 1] < diff[(size_t) tau])
                    ++tau;
                best = tau;
                break;
            }
        if (best < 0)
        {
            // No clear dip: take the global minimum if it's reasonably periodic
            best = minTau;
            for (int tau = minTau; tau < maxTau; ++tau)
                if (diff[(size_t) tau] < diff[(size_t) best]) best = tau;
            if (diff[(size_t) best] > 0.4f)
                return 0;
        }
        // Parabolic interpolation around the dip
        double t = best;
        if (best > 1 && best < maxTau)
        {
            const double a = diff[(size_t) best - 1], c = diff[(size_t) best], e = diff[(size_t) best + 1];
            const double denom = a - 2 * c + e;
            if (std::abs (denom) > 1e-12)
                t += 0.5 * (a - e) / denom;
        }
        return sr / t;
    }

    int nearestZeroCrossing (const juce::AudioBuffer<float>& b, int position)
    {
        const int n = b.getNumSamples();
        if (n < 2)
            return 0;
        position = juce::jlimit (0, n - 1, position);
        const auto* d = b.getReadPointer (0);
        auto crossesAt = [d] (int i) { return (d[i - 1] <= 0.0f && d[i] > 0.0f) || (d[i - 1] >= 0.0f && d[i] < 0.0f) || d[i] == 0.0f; };
        for (int off = 0; off < n; ++off)
        {
            if (position - off >= 1 && crossesAt (position - off)) return position - off;
            if (position + off < n && position + off >= 1 && crossesAt (position + off)) return position + off;
            if (position - off < 1 && position + off >= n) break;
        }
        return position;
    }

    int nearestRisingZeroCrossing (const juce::AudioBuffer<float>& b, int position)
    {
        const int n = b.getNumSamples();
        if (n < 2)
            return 0;
        position = juce::jlimit (1, n - 1, position);
        const auto* d = b.getReadPointer (0);
        auto rising = [d] (int i) { return d[i - 1] < 0.0f && d[i] >= 0.0f; };
        const int reach = juce::jmin (n, 4800);   // within ~0.1 s; otherwise keep the position
        for (int off = 0; off < reach; ++off)
        {
            if (position - off >= 1 && rising (position - off)) return position - off;
            if (position + off < n && rising (position + off)) return position + off;
        }
        return position;
    }

    Layer::Region findRegion (const juce::AudioBuffer<float>& b, double sr, float thresholdDb)
    {
        Layer::Region r;
        const int n = b.getNumSamples();
        if (n < 16)
            return r;
        auto level = [&b] (int i)
        {
            float a = 0;
            for (int ch = 0; ch < b.getNumChannels(); ++ch)
                a = juce::jmax (a, std::abs (b.getSample (ch, i)));
            return a;
        };
        float peak = 0;
        int peakAt = 0;
        for (int i = 0; i < n; ++i)
            if (const auto a = level (i); a > peak) { peak = a; peakAt = i; }
        if (peak <= 0.0f)
            return r;

        const auto startThreshold = peak * juce::Decibels::decibelsToGain (thresholdDb);
        const auto endThreshold = peak * juce::Decibels::decibelsToGain (thresholdDb - 20.0f);
        int first = 0, last = n - 1;
        while (first < n - 1 && level (first) < startThreshold) ++first;
        while (last > first && level (last) < endThreshold) --last;

        int start = juce::jmax (0, first - (int) (0.002 * sr));
        start = juce::jmin (nearestZeroCrossing (b, start), first);
        int end = juce::jmin (n - 1, last + (int) (0.01 * sr));
        end = juce::jmax (nearestZeroCrossing (b, end), last);
        if (end <= start)
            end = n - 1;

        // Loop in the steady part: after the attack peak, between 35 % and 85 % of the sound
        const int active = end - start;
        int ls = juce::jmax (start + (int) (0.35 * active), juce::jmin (peakAt, start + active / 2) + (int) (0.05 * sr));
        int le = start + (int) (0.85 * active);
        if (le - ls < (int) (0.05 * sr))
        {
            ls = start + (int) (0.4 * active);
            le = start + (int) (0.85 * active);
        }
        ls = nearestRisingZeroCrossing (b, ls);
        le = nearestRisingZeroCrossing (b, le);
        if (le <= ls)
            le = juce::jmin (end, ls + juce::jmax (32, active / 4));

        const auto len = (float) n;
        r.start = (float) start / len;
        r.end = (float) end / len;
        r.loopStart = juce::jlimit (r.start, r.end, (float) ls / len);
        r.loopEnd = juce::jlimit (r.loopStart, r.end, (float) le / len);
        return r;
    }

    Layer::Region snapRegion (const juce::AudioBuffer<float>& b, const Layer::Region& in)
    {
        const auto len = (float) b.getNumSamples();
        auto at = [len] (float f) { return (int) (f * len); };
        Layer::Region r = in;
        r.start = (float) nearestZeroCrossing (b, at (in.start)) / len;
        r.end = juce::jmax (r.start, (float) nearestZeroCrossing (b, at (in.end)) / len);
        r.loopStart = juce::jlimit (r.start, r.end, (float) nearestRisingZeroCrossing (b, at (in.loopStart)) / len);
        r.loopEnd = juce::jlimit (r.loopStart, r.end, (float) nearestRisingZeroCrossing (b, at (in.loopEnd)) / len);
        return r;
    }

    std::vector<int> findTransients (const juce::AudioBuffer<float>& b, double sr, const Layer::Region& region, float sensitivity)
    {
        // How much louder each short step is than the ones just before it, in three bands, so a hi-hat is
        // heard over a ringing bass
        const int hop = juce::jmax (16, (int) (sr * 0.0029));
        const int from = juce::jlimit (0, b.getNumSamples(), (int) (region.start * (float) b.getNumSamples()));
        const int to = juce::jlimit (from, b.getNumSamples(), (int) (region.end * (float) b.getNumSamples()));
        const int steps = (to - from) / hop;
        std::vector<int> out { from };
        if (steps < 8)
            return out;
        std::vector<float> onset ((size_t) steps, 0.0f);
        const auto lowCoefficient = (float) (1.0 - std::exp (-juce::MathConstants<double>::twoPi * 250.0 / sr));
        const auto highCoefficient = (float) (1.0 - std::exp (-juce::MathConstants<double>::twoPi * 2500.0 / sr));
        float low = 0, mid = 0, before[3] { -90, -90, -90 };
        for (int s = 0; s < steps; ++s)
        {
            float energy[3] {};
            for (int i = from + s * hop; i < from + (s + 1) * hop; ++i)
            {
                float x = 0;
                for (int ch = 0; ch < b.getNumChannels(); ++ch)
                    x += b.getSample (ch, i);
                low += lowCoefficient * (x - low);
                mid += highCoefficient * (x - mid);
                const float bands[3] { low, mid - low, x - mid };
                for (int k = 0; k < 3; ++k)
                    energy[k] += bands[k] * bands[k];
            }
            for (int k = 0; k < 3; ++k)
            {
                const auto db = juce::jmax (-70.0f, 10.0f * std::log10 (energy[k] / (float) hop + 1.0e-9f));
                onset[(size_t) s] += juce::jmax (0.0f, db - juce::jmax (before[k], -60.0f));
                before[k] = db > before[k] ? db : before[k] + 0.25f * (db - before[k]);   // falls slowly, so ripples don't count
            }
        }

        // Peaks that stand out from their surroundings
        const auto threshold = juce::jmap (juce::jlimit (0.0f, 1.0f, sensitivity), 60.0f, 6.0f);
        const int gap = juce::jmax (2, (int) (0.05 * sr / hop)), around = (int) (0.25 * sr / hop);
        int last = -gap;
        for (int s = 1; s < steps; ++s)
        {
            const auto value = onset[(size_t) s];
            if (value < threshold || s - last < gap)
                continue;
            bool highest = true;
            float sum = 0;
            int num = 0;
            for (int k = juce::jmax (0, s - around); k < juce::jmin (steps, s + around); ++k)
            {
                if (std::abs (k - s) <= 2 && onset[(size_t) k] > value)
                    highest = false;
                sum += onset[(size_t) k];
                ++num;
            }
            if (! highest || value < 2.5f * sum / (float) num)
                continue;
            last = s;

            // The exact place: where the sound starts to rise towards this step's peak
            const int a = juce::jmax (from, from + (s - 1) * hop), e = juce::jmin (to, from + (s + 1) * hop);
            float peak = 0;
            for (int i = a; i < e; ++i)
                peak = juce::jmax (peak, std::abs (b.getSample (0, i)));
            int at = a;
            while (at < e && std::abs (b.getSample (0, at)) < 0.2f * peak)
                ++at;
            at = juce::jmax (from, nearestZeroCrossing (b, juce::jmax (from, at - (int) (0.001 * sr))));
            if (at - out.back() > (int) (0.03 * sr) && out.size() < 128)
                out.push_back (at);
        }
        return out;
    }

    Loop findLoop (const juce::AudioBuffer<float>& b, double sr, const Layer::Region& region)
    {
        Loop best;
        const int n = b.getNumSamples();
        const int from = (int) (region.start * (float) n), to = juce::jmin (n, (int) (region.end * (float) n));
        const int window = (int) (0.03 * sr);        // how much is compared either side of the seam
        const int shortest = (int) (0.15 * sr);
        const int first = juce::jmax (from, from + (to - from) / 5) + window;   // after the attack
        if (to - first < shortest + 2 * window)
            return best;

        // Rising zero crossings, evenly thinned out, as possible points
        const auto* d = b.getReadPointer (0);
        auto crossings = [&] (int a, int e, int most)
        {
            std::vector<int> all;
            for (int i = juce::jmax (1, a); i < e; ++i)
                if (d[i - 1] < 0.0f && d[i] >= 0.0f)
                    all.push_back (i);
            std::vector<int> some;
            const auto step = juce::jmax (1.0, (double) all.size() / most);
            for (double k = 0; k < (double) all.size(); k += step)
                some.push_back (all[(size_t) k]);
            return some;
        };
        auto likeness = [&] (int s, int e, int stride)
        {
            double dot = 0, a2 = 1.0e-12, b2 = 1.0e-12;
            for (int ch = 0; ch < b.getNumChannels(); ++ch)
            {
                const auto* x = b.getReadPointer (ch);
                for (int k = -window; k < window; k += stride)
                {
                    const double p = x[s + k], q = x[e + k];
                    dot += p * q; a2 += p * p; b2 += q * q;
                }
            }
            // Alike in shape, and about as loud
            return dot / std::sqrt (a2 * b2) - 0.5 * std::abs (std::log10 (a2 / b2));
        };

        const int lastEnd = to - window;
        struct Pair { double score; int s, e; };
        std::vector<Pair> top;
        const auto starts = crossings (first, juce::jmin (lastEnd - shortest, from + (to - from) * 7 / 10), 220);
        const auto ends = crossings (juce::jmax (first + shortest, from + (to - from) / 2), lastEnd, 220);
        for (const int e : ends)
            for (const int s : starts)
                if (e - s >= shortest)
                {
                    // Longer loops sound less mechanical: a small preference
                    const auto score = likeness (s, e, 8) + 0.04 * (double) (e - s) / (to - from);
                    if (top.size() < 24 || score > top.back().score)
                    {
                        top.insert (std::upper_bound (top.begin(), top.end(), score, [] (double x, const Pair& p) { return x > p.score; }), { score, s, e });
                        if (top.size() > 24)
                            top.pop_back();
                    }
                }
        // The best few again with every sample, moving the end a little
        double bestScore = -10;
        for (const auto& p : top)
            for (int shift = -24; shift <= 24; ++shift)
            {
                const int e = p.e + shift;
                if (e + window >= n || e - p.s < shortest)
                    continue;
                const auto exact = likeness (p.s, e, 1), score = exact + 0.04 * (double) (e - p.s) / (to - from);
                if (score > bestScore)
                {
                    bestScore = score;
                    best = { p.s, e, (float) juce::jlimit (0.0, 1.0, exact) };
                }
            }
        return best;
    }

    double guessTempo (double seconds)
    {
        if (seconds <= 0.05)
            return 0;
        double beats = 1;
        while (beats * 60.0 / seconds < 80.0 && beats < 1024)
            beats *= 2;
        const auto bpm = beats * 60.0 / seconds;
        return std::abs (bpm - std::round (bpm)) < 0.15 ? std::round (bpm) : std::round (bpm * 100.0) / 100.0;
    }

    juce::var warpToGrid (const Layer::Region& r, double totalSeconds, double bpm, float strength)
    {
        juce::Array<juce::var> out;
        if (bpm <= 0 || totalSeconds <= 0)
            return out;
        double lastBeat = -1;
        auto add = [&] (double place, double beat)
        {
            if (beat <= lastBeat + 0.02)
                return;
            out.add (juce::Array<juce::var> { std::round (place * 1.0e6) / 1.0e6, std::round (beat * 1.0e4) / 1.0e4 });
            lastBeat = beat;
        };
        auto beatOf = [&] (double place) { return (place - r.start) * totalSeconds * bpm / 60.0; };
        for (const auto s : r.slices)
        {
            const auto beat = beatOf (s), grid = std::round (beat * 4.0) / 4.0;
            add (s, juce::jmax (0.0, beat + strength * (grid - beat)));
        }
        const auto end = beatOf (r.end);
        add (r.end, end + strength * (std::round (end * 4.0) / 4.0 - end));
        return out;
    }

    bool writeSliceMidi (const juce::File& file, const Layer::Region& r, double totalSeconds, double bpm, int root)
    {
        constexpr int ticks = 960;
        auto slices = r.slices;
        if (slices.empty())
            for (int i = 0; i < 16; ++i)
                slices.push_back (r.start + (r.end - r.start) * (float) i / 16.0f);
        if (bpm <= 0)
            bpm = 120;
        auto tick = [&] (double place)
        {
            // Warped recordings play at their markers' beats
            double beat = (place - r.start) * totalSeconds * bpm / 60.0;
            for (size_t i = 1; i < r.warp.size(); ++i)
                if (place <= r.warp[i].first || i + 1 == r.warp.size())
                {
                    const auto &a = r.warp[i - 1], &c = r.warp[i];
                    beat = a.second + (place - a.first) / juce::jmax (1.0e-9, (double) c.first - a.first) * (c.second - a.second);
                    break;
                }
            return std::round (juce::jmax (0.0, beat) * ticks);
        };
        juce::MidiMessageSequence track;
        track.addEvent (juce::MidiMessage::tempoMetaEvent ((int) (60000000.0 / bpm)));
        track.addEvent (juce::MidiMessage::timeSignatureMetaEvent (4, 4));
        for (size_t i = 0; i < slices.size() && root + (int) i < 128; ++i)
        {
            const auto on = tick (slices[i]), off = tick (i + 1 < slices.size() ? slices[i + 1] : r.end);
            track.addEvent (juce::MidiMessage::noteOn (1, root + (int) i, (juce::uint8) 100), on);
            track.addEvent (juce::MidiMessage::noteOff (1, root + (int) i), juce::jmax (on + 1, off - 1));
        }
        track.updateMatchedPairs();
        track.addEvent (juce::MidiMessage::endOfTrack(), tick (r.end));
        juce::MidiFile midi;
        midi.setTicksPerQuarterNote (ticks);
        midi.addTrack (track);
        file.deleteFile();
        juce::FileOutputStream out (file);
        return out.openedOk() && midi.writeTo (out);
    }

    juce::String fileOf (const juce::var& entry)
    {
        return entry.isObject() ? entry["file"].toString() : entry.toString();
    }

    Layer::Region regionOf (const juce::var& entry)
    {
        Layer::Region r;
        if (! entry.isObject())
            return r;
        auto f = [&entry] (const char* k, float fallback) { return entry[k].isVoid() ? fallback : (float) (double) entry[k]; };
        r.start = f ("start", r.start);
        r.end = f ("end", r.end);
        r.loopStart = f ("loopStart", r.loopStart);
        r.loopEnd = f ("loopEnd", r.loopEnd);
        if (const auto* slices = entry["slices"].getArray())
            for (const auto& s : *slices)
                r.slices.push_back ((float) (double) s);
        r.bpm = f ("bpm", 0);
        if (const auto* warp = entry["warp"].getArray())
            for (const auto& w : *warp)
                r.warp.push_back ({ (float) (double) w[0], (float) (double) w[1] });
        return r;
    }

    juce::var withRegion (const juce::var& entry, const Layer::Region& r)
    {
        auto round6 = [] (float x) { return std::round ((double) x * 1.0e6) / 1.0e6; };
        // Slices, tempo and warp markers stay as they are
        auto* o = new juce::DynamicObject();
        for (const auto* keep : { "slices", "bpm", "warp" })
            if (entry.isObject() && entry.hasProperty (keep))
                o->setProperty (keep, entry[keep]);
        o->setProperty ("file", fileOf (entry));
        o->setProperty ("start", round6 (r.start));
        o->setProperty ("end", round6 (r.end));
        o->setProperty ("loopStart", round6 (r.loopStart));
        o->setProperty ("loopEnd", round6 (r.loopEnd));
        return juce::var (o);
    }

    juce::String noteName (int note)
    {
        static const char* names[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
        return juce::String (names[((note % 12) + 12) % 12]) + juce::String (note / 12 - 2);
    }

    NameInfo parseName (const juce::String& fileName)
    {
        NameInfo info;
        const auto base = juce::File::createFileWithoutCheckingPath (fileName).getFileNameWithoutExtension();
        juce::StringArray tokens;
        tokens.addTokens (base, "_- .", "");
        tokens.removeEmptyStrings();

        static const juce::StringArray dynamics { "ppp", "pp", "p", "mp", "mf", "f", "ff", "fff" };
        for (const auto& t : tokens)
        {
            const auto lower = t.toLowerCase();
            if (lower.startsWith ("rr") && lower.substring (2).containsOnly ("0123456789") && lower.length() > 2)
            {
                info.rr = lower.substring (2).getIntValue();
                continue;
            }
            if (dynamics.contains (lower))
            {
                info.dynamic = dynamics.indexOf (lower);
                continue;
            }
            for (const auto* prefix : { "vel", "v" })
                if (lower.startsWith (prefix) && lower.length() > (int) strlen (prefix) && lower.substring ((int) strlen (prefix)).containsOnly ("0123456789"))
                    info.dynamic = 100 + lower.substring ((int) strlen (prefix)).getIntValue();   // after the named dynamics

            // Note names: C3, F#2, Db4, Ds2 (s = sharp), C-1. C3 = 60.
            if (info.note < 0 && t.length() >= 2 && t.length() <= 4)
            {
                const auto letter = juce::CharacterFunctions::toUpperCase (t[0]);
                const int pcs[] = { 9, 11, 0, 2, 4, 5, 7 };   // A B C D E F G
                if (letter < 'A' || letter > 'G')
                    continue;
                int pc = pcs[letter - 'A'];
                int i = 1;
                if (t[i] == '#' || t[i] == 's' || t[i] == 'S' || t[i] == 0x266F) { ++pc; ++i; }
                else if ((t[i] == 'b' || t[i] == 0x266D) && t.length() > 2 && (juce::CharacterFunctions::isDigit (t[2]) || t[2] == '-')) { --pc; ++i; }
                const auto octave = t.substring (i);
                if (octave.isEmpty() || ! (octave.containsOnly ("0123456789-")) || octave == "-")
                    continue;
                const int note = (octave.getIntValue() + 2) * 12 + pc;
                if (note >= 0 && note <= 127)
                    info.note = note;
            }
        }
        return info;
    }

    static constexpr const char* audioExtensions = "wav;wave;bwf;aif;aiff;flac;ogg;mp3";
    juce::String audioWildcard() { return "*." + juce::String (audioExtensions).replace (";", ";*."); }

    juce::Array<juce::File> audioFilesIn (const juce::File& folder)
    {
        juce::Array<juce::File> files;
        for (const auto& entry : juce::RangedDirectoryIterator (folder, true, "*", juce::File::findFiles))
            if (entry.getFile().hasFileExtension (audioExtensions))
                files.add (entry.getFile());
        files.sort();
        return files;
    }

    // ---------------- instrument edits ----------------
    namespace
    {
        juce::Array<juce::var>* layersOf (juce::var& instrument)
        {
            if (! instrument.isObject())
                instrument = juce::var (new juce::DynamicObject());
            if (! instrument["layers"].isArray())
                instrument.getDynamicObject()->setProperty ("layers", juce::Array<juce::var>());
            return instrument["layers"].getArray();
        }

        void set (juce::var& o, const juce::Identifier& k, const juce::var& v) { o.getDynamicObject()->setProperty (k, v); }

        // Spreads velocity tiers over 0–127 and key zones between neighbouring roots, per group.
        void spreadZones (juce::Array<juce::var>& layers, const std::vector<int>& which, const std::map<int, int>& tierOf)
        {
            // tierOf: layer index → velocity ordering key (or -1)
            std::map<juce::String, std::vector<int>> groups;
            for (auto i : which)
                groups[layers.getReference (i)["group"].toString()].push_back (i);

            for (auto& [groupName, members] : groups)
            {
                juce::ignoreUnused (groupName);
                std::vector<int> tiers;
                for (auto i : members)
                {
                    const auto t = tierOf.at (i);
                    if (std::find (tiers.begin(), tiers.end(), t) == tiers.end())
                        tiers.push_back (t);
                }
                std::sort (tiers.begin(), tiers.end());
                const int numTiers = (int) tiers.size();

                for (int k = 0; k < numTiers; ++k)
                {
                    const int vlo = k == 0 ? 0 : juce::roundToInt (k * 128.0 / numTiers);
                    const int vhi = k == numTiers - 1 ? 127 : juce::roundToInt ((k + 1) * 128.0 / numTiers) - 1;
                    std::vector<int> tier;
                    for (auto i : members)
                        if (tierOf.at (i) == tiers[(size_t) k])
                            tier.push_back (i);
                    std::sort (tier.begin(), tier.end(), [&] (int a, int b) { return (int) layers.getReference (a)["root"] < (int) layers.getReference (b)["root"]; });

                    for (size_t j = 0; j < tier.size(); ++j)
                    {
                        auto& l = layers.getReference (tier[j]);
                        const int root = l["root"];
                        const int lo = j == 0 ? juce::jmax (0, root - 12) : ((int) layers.getReference (tier[j - 1])["root"] + root) / 2 + 1;
                        const int hi = j + 1 == tier.size() ? juce::jmin (127, root + 12) : (root + (int) layers.getReference (tier[j + 1])["root"]) / 2;
                        set (l, "lo", juce::jmin (lo, root));
                        set (l, "hi", juce::jmax (hi, root));
                        set (l, "vlo", vlo);
                        set (l, "vhi", vhi);
                    }
                }
            }
        }

        juce::var newLayer (int id, const juce::String& name, const juce::String& group, int root, const juce::Array<juce::var>& samples)
        {
            auto l = juce::JSON::parse (R"({ "keyFade": 0, "velFade": 0, "keyTrack": 100, "rrMode": "off", "rrGroup": "", "rrReset": "idle",
                "volume": 0, "pan": 0, "output": "Main", "muted": false, "solo": false, "trigger": "attack", "releaseVolume": -6,
                "releaseDecay": 600, "velToVol": 80, "polyphony": 16, "choke": 0, "steal": "oldest", "voiceMode": "poly", "glide": 0,
                "keyswitch": -1, "articulation": "All" })");
            set (l, "id", id);
            set (l, "name", name);
            set (l, "group", group);
            set (l, "root", root);
            set (l, "lo", root);
            set (l, "hi", root);
            set (l, "vlo", 0);
            set (l, "vhi", 127);
            set (l, "samples", samples);
            if (samples.size() > 1)
            {
                set (l, "rrMode", "cycle");
                set (l, "rrGroup", "RR-" + group);
            }
            return l;
        }
    }

    juce::String autoMap (juce::var& instrument)
    {
        auto& layers = *layersOf (instrument);
        std::vector<int> mapped;
        std::map<int, int> tierOf;
        for (int i = 0; i < layers.size(); ++i)
        {
            auto& l = layers.getReference (i);
            const auto* samples = l["samples"].getArray();
            if (samples == nullptr || samples->isEmpty())
                continue;
            const auto info = parseName (fileOf ((*samples)[0]));
            if (info.note < 0)
                continue;
            set (l, "root", info.note);
            mapped.push_back (i);
            tierOf[i] = info.dynamic;
        }
        spreadZones (layers, mapped, tierOf);
        return mapped.empty() ? juce::String ("No note names found in the sample names (like C3, F#2 or Ds2)")
                              : "Mapped " + juce::String ((int) mapped.size()) + " layer" + (mapped.size() == 1 ? "" : "s") + " by name";
    }

    juce::String fillGaps (juce::var& instrument)
    {
        auto& layers = *layersOf (instrument);
        // Bands: same group and same velocity range
        std::map<juce::String, std::vector<int>> bands;
        for (int i = 0; i < layers.size(); ++i)
        {
            const auto& l = layers.getReference (i);
            bands[l["group"].toString() + "|" + l["vlo"].toString() + "|" + l["vhi"].toString()].push_back (i);
        }
        int closed = 0;
        for (auto& [key, members] : bands)
        {
            juce::ignoreUnused (key);
            std::sort (members.begin(), members.end(), [&] (int a, int b) { return (int) layers.getReference (a)["lo"] < (int) layers.getReference (b)["lo"]; });
            for (size_t j = 0; j + 1 < members.size(); ++j)
            {
                auto& a = layers.getReference (members[j]);
                auto& b = layers.getReference (members[j + 1]);
                const int aHi = a["hi"], bLo = b["lo"];
                if (bLo - aHi <= 1)
                    continue;
                // Split the gap between the two roots (or in the middle when the roots are outside it)
                const int ra = a["root"], rb = b["root"];
                int split = (juce::jlimit (aHi, bLo, ra) + juce::jlimit (aHi, bLo, rb)) / 2;
                split = juce::jlimit (aHi, bLo - 1, split);
                set (a, "hi", split);
                set (b, "lo", split + 1);
                ++closed;
            }
        }
        return closed == 0 ? juce::String ("No gaps to fill") : "Filled " + juce::String (closed) + " gap" + (closed == 1 ? "" : "s");
    }

    juce::String importFiles (juce::var& instrument, const juce::Array<juce::File>& files, const juce::String& group)
    {
        auto& layers = *layersOf (instrument);
        if (files.isEmpty())
            return "No audio files found";

        // Group files by (note, dynamic): each pair becomes one layer, its files the round robins
        struct Key { int note, dynamic; bool operator< (const Key& o) const { return std::tie (note, dynamic) < std::tie (o.note, o.dynamic); } };
        std::map<Key, std::vector<std::pair<int, juce::File>>> byZone;
        int unpitched = 0;
        for (const auto& f : files)
        {
            auto info = parseName (f.getFileName());
            if (info.note < 0)
                info.note = -1 - unpitched++;   // one layer each; placed on consecutive keys below
            byZone[{ info.note, info.dynamic }].push_back ({ info.rr, f });
        }

        int nextId = (int) (juce::Time::currentTimeMillis() % 1000000000);
        // Files without a note in the name go on consecutive keys from C1, as a drum kit does; one alone goes over the whole keyboard
        std::set<int> taken;
        for (const auto& l : layers)
            if ((int) l["lo"] == (int) l["hi"])
                taken.insert ((int) l["lo"]);
        int drumKey = 35;
        const auto nextDrumKey = [&] { do ++drumKey; while (drumKey < 127 && taken.count (drumKey) > 0); return juce::jmin (127, drumKey); };
        const bool alone = files.size() == 1 && unpitched == 1;
        int numRead = 0, numLayers = 0;
        std::vector<int> pitched;
        std::map<int, int> tierOf;
        for (auto& [key, list] : byZone)
        {
            std::sort (list.begin(), list.end(), [] (const auto& a, const auto& b) { return a.first < b.first; });
            juce::Array<juce::var> samples;
            for (const auto& [rr, f] : list)
            {
                juce::ignoreUnused (rr);
                // Start/end found from the sound level (skipped for very large imports, which would take a while)
                juce::var entry (f.getFullPathName());
                if (files.size() <= 300)
                {
                    const auto audio = read (f);
                    if (! audio.ok())
                        continue;
                    entry = withRegion (entry, findRegion (audio.buffer, audio.sampleRate));
                }
                samples.add (entry);
            }
            if (samples.isEmpty())
                continue;
            numRead += samples.size();
            ++numLayers;
            const bool hasNote = key.note >= 0;
            const int root = hasNote ? key.note : alone ? 60 : nextDrumKey();
            auto name = list.front().second.getFileNameWithoutExtension();
            if (list.size() > 1)
                name = name.upToLastOccurrenceOf ("_rr", false, true);
            layers.add (newLayer (nextId++, name, group, root, samples));
            if (hasNote)
            {
                pitched.push_back (layers.size() - 1);
                tierOf[layers.size() - 1] = key.dynamic;
            }
            else if (alone)
            {
                set (layers.getReference (layers.size() - 1), "lo", 0);
                set (layers.getReference (layers.size() - 1), "hi", 127);
            }
            else
                set (layers.getReference (layers.size() - 1), "keyTrack", 0);
        }
        if (numLayers == 0)
            return files.size() == 1 ? "Couldn't read " + files[0].getFileName() : juce::String ("None of these files could be read as audio");
        spreadZones (layers, pitched, tierOf);
        return "Imported " + juce::String (numRead) + " file" + (numRead == 1 ? "" : "s") + " into " + juce::String (numLayers) + " layer" + (numLayers == 1 ? "" : "s")
               + (alone ? ", over the whole keyboard" : "")
               + (numRead < files.size() ? " (" + juce::String (files.size() - numRead) + " could not be read)" : juce::String());
    }
}
