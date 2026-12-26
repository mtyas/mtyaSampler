#include "PresetManager.h"
#include "PluginProcessor.h"
#include "UiResources.h"

/** Moves a file to the bin. On Linux, JUCE does so only if there is a bin, and an account that never threw anything away has none yet */
static bool moveToBin(const juce::File& file)
{
   #if JUCE_LINUX
    if (! juce::File("~/.Trash").isDirectory())
        juce::File("~/.local/share/Trash/files").createDirectory();
   #endif
    return file.moveToTrash();
}

PresetManager::PresetManager (MtyaSamplerProcessor& p) : proc (p) {}

juce::File PresetManager::folder()
{
    return juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("mtyaSampler").getChildFile ("Presets");
}

juce::var PresetManager::result (bool ok, const juce::String& message)
{
    auto* r = new juce::DynamicObject();
    r->setProperty ("ok", ok);
    r->setProperty ("message", message);
    return juce::var (r);
}

void PresetManager::setCurrent (const juce::String& newName, const juce::String& newCategory, const juce::String& newPath)
{
    name = newName;
    category = newCategory;
    path = newPath;
    if (onChange)
        onChange();
}

juce::var PresetManager::list() const
{
    juce::Array<juce::File> files;
    const auto root = folder();
    if (root.isDirectory())
        for (const auto& entry : juce::RangedDirectoryIterator (root, true, juce::String ("*") + extension, juce::File::findFiles))
            files.add (entry.getFile());

    struct Item { juce::String category, name, path; };
    std::vector<Item> items;
    for (const auto& f : files)
    {
        const auto parent = f.getParentDirectory();
        items.push_back ({ parent == root ? juce::String() : parent.getRelativePathFrom (root), f.getFileNameWithoutExtension(), f.getFullPathName() });
    }
    std::sort (items.begin(), items.end(), [] (const Item& a, const Item& b)
    {
        const auto c = a.category.compareNatural (b.category);
        return c != 0 ? c < 0 : a.name.compareNatural (b.name) < 0;
    });

    juce::Array<juce::var> out;
    for (const auto& i : items)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("name", i.name);
        o->setProperty ("category", i.category);
        o->setProperty ("path", i.path);
        o->setProperty ("favourite", favourites.contains (keyOf (juce::File (i.path))));
        o->setProperty ("used", recent.indexOf (keyOf (juce::File (i.path))));
        out.add (juce::var (o));
    }
    return out;
}

juce::var PresetManager::toJson (const juce::String& presetName, const juce::String& presetCategory) const
{
    auto* params = new juce::DynamicObject();
    for (auto* p : proc.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (p))
            params->setProperty (ranged->getParameterID(), ranged->convertFrom0to1 (ranged->getValue()));

    auto* preset = new juce::DynamicObject();
    preset->setProperty ("format", "mtyaSampler preset");
    preset->setProperty ("version", 1);
    preset->setProperty ("name", presetName);
    preset->setProperty ("category", presetCategory);
    preset->setProperty ("params", juce::var (params));
    preset->setProperty ("instrument", juce::JSON::parse (proc.getInstrumentJson()));
    return juce::var (preset);
}

juce::var PresetManager::save (const juce::String& newName, const juce::String& newCategory)
{
    const auto cleanName = juce::File::createLegalFileName (newName.trim());
    if (cleanName.isEmpty())
        return result (false, "Give the preset a name");
    const auto cleanCategory = juce::File::createLegalFileName (newCategory.trim());

    auto dir = cleanCategory.isEmpty() ? folder() : folder().getChildFile (cleanCategory);
    if (! dir.createDirectory())
        return result (false, "Couldn't create " + dir.getFullPathName());
    const auto file = dir.getChildFile (cleanName + extension);
    if (! file.replaceWithText (juce::JSON::toString (toJson (newName.trim(), newCategory.trim()))))
        return result (false, "Couldn't write " + file.getFullPathName());

    setCurrent (newName.trim(), newCategory.trim(), file.getFullPathName());
    recent.toFront (keyOf (file));
    return result (true, "Saved “" + newName.trim() + "”");
}

juce::var PresetManager::load (const juce::File& file)
{
    const auto json = juce::JSON::parse (file.loadFileAsString());
    if (! json.isObject() || ! json["instrument"].isObject())
        return result (false, "“" + file.getFileName() + "” isn't an mtyaSampler preset");
    if (file.isAChildOf (folder()) && group != lastUsed)   // stepping through those leaves their order alone
        recent.toFront (keyOf (file));
    const auto rel = file.getParentDirectory() == folder() ? juce::String() : file.getParentDirectory().getRelativePathFrom (folder());
    return apply (json, json["name"].toString().isNotEmpty() ? json["name"].toString() : file.getFileNameWithoutExtension(),
                  json["category"].isVoid() ? rel : json["category"].toString(), file.getFullPathName());
}

juce::var PresetManager::apply (const juce::var& json, const juce::String& newName, const juce::String& newCategory, const juce::String& newPath)
{
    // Parameters the preset doesn't mention go back to their defaults, so every preset sounds the same each time.
    const auto& values = json["params"];
    for (auto* p : proc.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (p))
        {
            const auto& v = values[juce::Identifier (ranged->getParameterID())];
            const auto norm = v.isVoid() ? ranged->getDefaultValue() : ranged->convertTo0to1 ((float) (double) v);
            ranged->beginChangeGesture();
            ranged->setValueNotifyingHost (norm);
            ranged->endChangeGesture();
        }

    proc.setInstrumentJson (juce::JSON::toString (json["instrument"]), true);
    setCurrent (newName, newCategory, newPath);
    return result (true, "Loaded “" + name + "”");
}

juce::StringArray PresetManager::shown() const
{
    const auto all = list();
    juce::StringArray inGroup, every;
    if (const auto* items = all.getArray())
        for (const auto& p : *items)
        {
            every.add (p["path"].toString());
            if (group == everything || (group == favouriteOnes ? (bool) p["favourite"] : group == lastUsed ? (int) p["used"] >= 0 : p["category"].toString() == group))
                inGroup.add (p["path"].toString());
        }
    if (group == lastUsed)
        std::sort (inGroup.begin(), inGroup.end(), [this] (const juce::String& a, const juce::String& b)
                   { return recent.indexOf (keyOf (juce::File (a))) < recent.indexOf (keyOf (juce::File (b))); });
    return inGroup.isEmpty() ? every : inGroup;
}

juce::var PresetManager::step (int delta)
{
    const auto paths = shown();
    if (paths.isEmpty())
        return result (false, "No presets yet: press Save to make one");
    const int index = paths.indexOf (path), n = paths.size();
    return load (juce::File (paths[index < 0 ? (delta > 0 ? 0 : n - 1) : ((index + delta) % n + n) % n]));
}

juce::var PresetManager::random()
{
    auto paths = shown();
    if (paths.isEmpty())
        return result (false, "No presets yet: press Save to make one");
    if (paths.size() > 1)
        paths.removeString (path);
    return load (juce::File (paths[juce::Random::getSystemRandom().nextInt (paths.size())]));
}

juce::var PresetManager::toggleFavourite (const juce::File& file)
{
    if (! isOurs (file))
        return result (false, "Preset not found");
    favourites.toggle (keyOf (file));
    return result (true, {});
}

juce::var PresetManager::rename (const juce::File& file, const juce::String& newName, const juce::String& newCategory)
{
    const auto cleanName = juce::File::createLegalFileName (newName.trim()), cleanCategory = juce::File::createLegalFileName (newCategory.trim());
    if (! isOurs (file))
        return result (false, "Preset not found");
    if (cleanName.isEmpty())
        return result (false, "Give the preset a name");
    const auto dir = cleanCategory.isEmpty() ? folder() : folder().getChildFile (cleanCategory);
    const auto target = dir.getChildFile (cleanName + extension);
    if (target != file && target.existsAsFile())
        return result (false, "There is already a preset called “" + newName.trim() + "” there");
    const auto json = juce::JSON::parse (file.loadFileAsString());
    auto* o = json.getDynamicObject();
    if (o == nullptr)
        return result (false, "Couldn't read " + file.getFileName());
    o->setProperty ("name", newName.trim());
    o->setProperty ("category", newCategory.trim());
    if (! dir.createDirectory() || ! target.replaceWithText (juce::JSON::toString (json)))
        return result (false, "Couldn't write " + target.getFullPathName());
    if (target != file)
        file.deleteFile();
    favourites.rename (keyOf (file), keyOf (target));
    recent.rename (keyOf (file), keyOf (target));
    if (path == file.getFullPathName())
        setCurrent (newName.trim(), newCategory.trim(), target.getFullPathName());
    return result (true, "Renamed to “" + newName.trim() + "”");
}

juce::var PresetManager::remove (const juce::File& file)
{
    if (! isOurs (file))
        return result (false, "Preset not found");
    if (! moveToBin(file))
        return result (false, "Couldn't move it to the bin");
    favourites.rename (keyOf (file), {});
    recent.rename (keyOf (file), {});
    if (path == file.getFullPathName())
        setCurrent (name, category, {});   // the sound stays, unsaved
    return result (true, "“" + file.getFileNameWithoutExtension() + "” is in the bin");
}

juce::var PresetManager::init (const juce::String& newName, const juce::String& instrumentJson)
{
    const auto clean = juce::JSON::parse (UiResources::getText ("clean-init.json"));
    const auto& values = clean["params"];
    for (auto* p : proc.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (p))
        {
            const auto& v = values[juce::Identifier (ranged->getParameterID())];
            ranged->beginChangeGesture();
            ranged->setValueNotifyingHost (v.isVoid() ? ranged->getDefaultValue() : ranged->convertTo0to1 ((float) (double) v));
            ranged->endChangeGesture();
        }
    const auto given = juce::JSON::parse (instrumentJson);
    const auto instrument = juce::JSON::toString (given.isObject() ? given : clean["instrument"]);
    proc.setInstrumentJson (instrument, true);
    setCurrent (newName.isNotEmpty() ? newName : juce::String ("Init"), {}, {});

    auto r = result (true, newName == "Init" ? juce::String ("Clean Init sound: no effects, no layers") : "New instrument “" + newName + "”");
    r.getDynamicObject()->setProperty ("instrument", instrument);
    return r;
}
