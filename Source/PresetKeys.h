#pragma once

#include <juce_core/juce_core.h>
#include <vector>

/**
    A list of preset keys in a small text file, one per line: the last used presets (newest first), or favourites.
    Read again before every change, since another window of the plugin may have changed the file.
*/
class PresetKeys
{
public:
    explicit PresetKeys (juce::File f) : file (std::move (f)) { read(); }

    void read()
    {
        keys = juce::StringArray::fromLines (file.loadFileAsString());
        keys.removeEmptyStrings();
    }
    const juce::StringArray& get() const noexcept    { return keys; }
    bool contains (const juce::String& key) const    { return keys.contains (key); }
    int indexOf (const juce::String& key) const      { return keys.indexOf (key); }

    void toggle (const juce::String& key)
    {
        read();
        if (keys.contains (key)) keys.removeString (key);
        else keys.add (key);
        write();
    }
    /** For the last used presets */
    void toFront (const juce::String& key, int most = 24)
    {
        read();
        if (keys[0] == key) return;
        keys.removeString (key);
        keys.insert (0, key);
        keys.removeRange (most, keys.size());
        write();
    }
    /** A preset got another name; an empty one means that it's gone */
    void rename (const juce::String& from, const juce::String& to)
    {
        read();
        const int i = keys.indexOf (from);
        if (i < 0) return;
        if (to.isEmpty()) keys.remove (i);
        else keys.set (i, to);
        write();
    }

    /** The preset the arrows go to: the next of these (in the order shown), or the nearest one in the library's own order
        if the current preset isn't among them. -1 if there is none. */
    static int step (const std::vector<int>& shown, int current, int delta)
    {
        if (shown.empty()) return -1;
        const int n = (int) shown.size();
        for (int i = 0; i < n; ++i)
            if (shown[(size_t) i] == current) return shown[(size_t) (((i + delta) % n + n) % n)];
        int best = -1;
        for (int i : shown)
            if (delta > 0 ? i > current && (best < 0 || i < best) : i < current && i > best) best = i;
        return best >= 0 ? best : delta > 0 ? shown.front() : shown.back();
    }
    /** Any of these but the current one, unless it's the only one */
    static int random (std::vector<int> shown, int current)
    {
        if (shown.size() > 1) shown.erase (std::remove (shown.begin(), shown.end(), current), shown.end());
        return shown.empty() ? -1 : shown[(size_t) juce::Random::getSystemRandom().nextInt ((int) shown.size())];
    }

private:
    void write() const
    {
        file.getParentDirectory().createDirectory();
        file.replaceWithText (keys.joinIntoString ("\n"));
    }
    juce::File file;
    juce::StringArray keys;
};
