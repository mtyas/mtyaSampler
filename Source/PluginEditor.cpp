#include "PluginEditor.h"
#include "UiResources.h"
#include "SampleTools.h"
#include "InstrumentImport.h"

namespace
{
    juce::var result (bool ok, const juce::String& message = {})
    {
        auto* r = new juce::DynamicObject();
        r->setProperty ("ok", ok);
        if (message.isNotEmpty())
            r->setProperty ("message", message);
        return juce::var (r);
    }

    // The layer a command is about: by id, or (older UI) by index
    int findLayer (const juce::var& instrument, const juce::var& key)
    {
        const auto* layers = instrument["layers"].getArray();
        if (layers == nullptr)
            return -1;
        for (int i = 0; i < layers->size(); ++i)
            if ((*layers)[i]["id"].toString() == key.toString())
                return i;
        const int index = (int) key;
        return key.isInt() || key.isDouble() ? (index >= 0 && index < layers->size() ? index : -1) : -1;
    }
}

static constexpr int designWidth = 1280, designHeight = 920;

MtyaSamplerEditor::MtyaSamplerEditor (MtyaSamplerProcessor& p)
    : AudioProcessorEditor (p), proc (p), browser (buildOptions())
{
    // Bind every relay to its parameter (relay names == parameter ids from params.json)
    for (size_t i = 0; i < sliderRelays.size(); ++i)
        sliderAttachments.push_back (std::make_unique<juce::WebSliderParameterAttachment> (
            *proc.apvts.getParameter (sliderIds[(int) i]), *sliderRelays[i], nullptr));
    for (size_t i = 0; i < toggleRelays.size(); ++i)
        toggleAttachments.push_back (std::make_unique<juce::WebToggleButtonParameterAttachment> (
            *proc.apvts.getParameter (toggleIds[(int) i]), *toggleRelays[i], nullptr));
    for (size_t i = 0; i < comboRelays.size(); ++i)
        comboAttachments.push_back (std::make_unique<juce::WebComboBoxParameterAttachment> (
            *proc.apvts.getParameter (comboIds[(int) i]), *comboRelays[i], nullptr));

    addAndMakeVisible (browser);

   #if MTYA_UI_DEV_SERVER
    browser.goToURL ("http://localhost:8765/");
   #else
    browser.goToURL (juce::WebBrowserComponent::getResourceProviderRoot());
   #endif

    // The UI is drawn at 1280×920 and scales itself to the window; keep the aspect ratio.
    const int lastWidth = proc.editorWidth, lastHeight = proc.editorHeight; // setResizeLimits calls resized(), which stores the smallest size
    setResizable (true, true);
    getConstrainer()->setFixedAspectRatio ((double) designWidth / designHeight);
    setResizeLimits (designWidth / 2, designHeight / 2, designWidth * 3 / 2, designHeight * 3 / 2);
    if (lastWidth > 0 && lastHeight > 0)
        setSize (lastWidth, lastHeight);   // the size it had last time
    else
        setSize (designWidth * 7 / 8, designHeight * 7 / 8);

    proc.addChangeListener (this);
    proc.presets.onChange = [this] { emitPreset(); };
    proc.recorder.onTake = [this] (const juce::var& take) { browser.emitEventIfBrowserIsVisible ("recorderTake", take); };
    startTimerHz (30);
}

MtyaSamplerEditor::~MtyaSamplerEditor()
{
    proc.removeChangeListener (this);
    proc.presets.onChange = nullptr;
    if (learn.active && learn.done)
        learn.done (result (false, "Closed"));
    // The UI fills the layer map as takes arrive, so a session cannot run without it.
    proc.recorder.onTake = nullptr;
    proc.recorder.command ("pause", {});
}

void MtyaSamplerEditor::resized()
{
    browser.setBounds (getLocalBounds());
    proc.editorWidth = getWidth();
    proc.editorHeight = getHeight();
}

void MtyaSamplerEditor::emitPreset()
{
    auto* o = new juce::DynamicObject();
    o->setProperty ("name", proc.presets.name);
    o->setProperty ("category", proc.presets.category);
    o->setProperty ("path", proc.presets.path);
    browser.emitEventIfBrowserIsVisible ("preset", juce::var (o));
}

juce::WebBrowserComponent::Options MtyaSamplerEditor::buildOptions()
{
    using Options = juce::WebBrowserComponent::Options;
    using Completion = juce::WebBrowserComponent::NativeFunctionCompletion;

    auto options = Options{};
   #if JUCE_WINDOWS
    // WebView2 needs a writable data folder; the default (next to the host .exe) often is not.
    options = options.withBackend (Options::Backend::webview2)
                     .withWinWebView2Options (Options::WinWebView2{}
                         .withUserDataFolder (juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("mtyaSampler_WebView2")));
   #endif
    options = options
        .withNativeIntegrationEnabled()
        .withResourceProvider ([this] (const auto& url) { return getResource (url); },
                               juce::URL ("http://localhost:8765/").getOrigin())

        // ---- instrument (layers) ----
        .withNativeFunction ("getInstrument", [this] (const juce::Array<juce::var>&, Completion done)
        {
            done (proc.getInstrumentJson());
        })
        .withNativeFunction ("setInstrument", [this] (const juce::Array<juce::var>& args, Completion done)
        {
            if (args.size() > 0)
                proc.setInstrumentJson (args[0].toString(), false);
            done (true);
        })

        // ---- on-screen keyboard and wheels ----
        .withNativeFunction ("noteOn", [this] (const juce::Array<juce::var>& args, Completion done)
        {
            if (args.size() >= 2)
                proc.uiMidi.addMessageToQueue (juce::MidiMessage::noteOn (1, (int) args[0], (juce::uint8) (int) args[1])
                                                   .withTimeStamp (juce::Time::getMillisecondCounterHiRes() * 0.001));
            done ({});
        })
        .withNativeFunction ("noteOff", [this] (const juce::Array<juce::var>& args, Completion done)
        {
            if (args.size() >= 1)
                proc.uiMidi.addMessageToQueue (juce::MidiMessage::noteOff (1, (int) args[0])
                                                   .withTimeStamp (juce::Time::getMillisecondCounterHiRes() * 0.001));
            done ({});
        })
        .withNativeFunction ("wheel", [this] (const juce::Array<juce::var>& args, Completion done)
        {
            if (args.size() >= 2)
            {
                const auto v = juce::jlimit (0.0, 1.0, (double) args[1]);
                auto msg = args[0].toString() == "pitch"
                    ? juce::MidiMessage::pitchWheel (1, juce::roundToInt (v * 16383.0))
                    : juce::MidiMessage::controllerEvent (1, 1, juce::roundToInt (v * 127.0));
                proc.uiMidi.addMessageToQueue (msg.withTimeStamp (juce::Time::getMillisecondCounterHiRes() * 0.001));
            }
            done ({});
        })

        // ---- Create page: sample-recording assistant ----
        .withNativeFunction ("recorder", [this] (const juce::Array<juce::var>& args, Completion done)
        {
            const auto name = args.size() > 0 ? args[0].toString() : juce::String();
            const auto arg = args.size() > 1 && args[1].toString().isNotEmpty() ? juce::JSON::parse (args[1].toString()) : juce::var();
            done (proc.recorder.command (name, arg));
        })

        // ---- everything that needs native dialogs or file access ----
        .withNativeFunction ("command", [this] (const juce::Array<juce::var>& args, Completion done)
        {
            const auto name = args.size() > 0 ? args[0].toString() : juce::String();
            if (name == "chooseFolder")
            {
                // Async: the completion is called when the user closes the dialog
                auto start = args.size() > 1 && juce::File::isAbsolutePath (args[1].toString()) ? juce::File (args[1].toString())
                                                                                                  : SampleRecorder::defaultRecordingFolder();
                folderChooser = std::make_unique<juce::FileChooser> ("Where should the recorded samples go?", start);
                folderChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                                            [done] (const juce::FileChooser& fc)
                                            {
                                                auto* r = new juce::DynamicObject();
                                                const auto dir = fc.getResult();
                                                r->setProperty ("ok", dir != juce::File());
                                                r->setProperty ("path", dir.getFullPathName());
                                                done (juce::var (r));
                                            });
                return;
            }
            juce::Array<juce::var> rest;
            for (int i = 1; i < args.size(); ++i) rest.add (args[i]);
            if (! handleAsyncCommand (name, rest, done))
                done (handleCommand (name, rest));
        });

    // One relay per parameter, named by its id
    if (auto* params = proc.paramSpec["params"].getArray())
    {
        for (const auto& p : *params)
        {
            const auto id = p["id"].toString();
            const auto type = p["type"].toString();

            if (type == "bool")
            {
                toggleRelays.push_back (std::make_unique<juce::WebToggleButtonRelay> (id));
                toggleIds.add (id);
                options = options.withOptionsFrom (*toggleRelays.back());
            }
            else if (type == "choice")
            {
                comboRelays.push_back (std::make_unique<juce::WebComboBoxRelay> (id));
                comboIds.add (id);
                options = options.withOptionsFrom (*comboRelays.back());
            }
            else
            {
                sliderRelays.push_back (std::make_unique<juce::WebSliderRelay> (id));
                sliderIds.add (id);
                options = options.withOptionsFrom (*sliderRelays.back());
            }
        }
    }

    return options;
}

std::optional<juce::WebBrowserComponent::Resource> MtyaSamplerEditor::getResource (const juce::String& url)
{
    // url looks like "/" or "/js/main.js"; files are embedded by file name.
    auto path = url.upToFirstOccurrenceOf ("?", false, false);
    auto fileName = path == "/" ? juce::String ("index.html") : path.fromLastOccurrenceOf ("/", false, false);

    auto block = UiResources::get (fileName);
    if (block.isEmpty())
        return std::nullopt;

    const auto* bytes = static_cast<const std::byte*> (block.getData());
    return juce::WebBrowserComponent::Resource { std::vector<std::byte> (bytes, bytes + block.getSize()),
                                                 UiResources::mimeTypeFor (fileName) };
}

bool MtyaSamplerEditor::handleAsyncCommand (const juce::String& name, const juce::Array<juce::var>& args,
                                            juce::WebBrowserComponent::NativeFunctionCompletion& done)
{
    if (name == "importSamples")
    {
        // Pick a folder; every audio file in it (and below) becomes layers, mapped by name
        importChooser = std::make_unique<juce::FileChooser> ("Import a folder of samples", SampleCache::defaultSearchFolders()[1]);
        importChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                                    [this, done] (const juce::FileChooser& fc)
                                    {
                                        const auto dir = fc.getResult();
                                        if (dir == juce::File())
                                            return done (result (false, "Import cancelled"));
                                        auto inst = juce::JSON::parse (proc.getInstrumentJson());
                                        const auto message = SampleTools::importFiles (inst, SampleTools::audioFilesIn (dir), dir.getFileName());
                                        proc.setInstrumentJson (juce::JSON::toString (inst), true);
                                        done (result (true, message));
                                    });
        return true;
    }

    if (name == "importSampleFiles")   // with a layer id, the files become that layer's samples
    {
        const auto last = proc.lastSampleFolder.isDirectory() ? proc.lastSampleFolder : SampleCache::defaultSearchFolders()[1];
        importChooser = std::make_unique<juce::FileChooser> ("Import samples", last, SampleTools::audioWildcard());
        importChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::canSelectMultipleItems,
                                    [this, done, layer = args.size() > 0 ? args[0] : juce::var()] (const juce::FileChooser& fc)
                                    {
                                        const auto files = fc.getResults();
                                        if (files.isEmpty())
                                            return done (result (false, "Import cancelled"));
                                        proc.lastSampleFolder = files[0].getParentDirectory();
                                        done (addSamples (files, proc.lastSampleFolder.getFileName(), layer));
                                    });
        return true;
    }

    // ---- instruments of other samplers, and kits ----
    if (name == "importInstrument")
    {
        importChooser = std::make_unique<juce::FileChooser> ("Import an instrument (SFZ, DecentSampler, SoundFont 2 or mtyaSampler kit)",
                                                             juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), InstrumentImport::wildcard);
        importChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                    [this, done] (const juce::FileChooser& fc)
                                    {
                                        if (fc.getResult() == juce::File())
                                            return done (result (false, "Import cancelled"));
                                        importInstrument (fc.getResult(), -1, done);
                                    });
        return true;
    }
    if (name == "importChoice")
    {
        importInstrument (juce::File (args[0].toString()), (int) args[1], done);
        return true;
    }
    if (name == "exportKit")
    {
        const auto title = proc.presets.name.isNotEmpty() && proc.presets.name != "Init" ? proc.presets.name : juce::String ("My Kit");
        importChooser = std::make_unique<juce::FileChooser> ("Save the sound and all its samples in one file",
                                                             juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
                                                                 .getChildFile (juce::File::createLegalFileName (title) + ".mtyakit"), "*.mtyakit");
        importChooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting,
                                    [this, done, title] (const juce::FileChooser& fc)
                                    {
                                        if (fc.getResult() == juce::File())
                                            return done (result (false, "Not saved"));
                                        const auto file = fc.getResult().withFileExtension ("mtyakit");
                                        const auto preset = proc.presets.toJson (title, proc.presets.category);
                                        juce::Component::SafePointer<MtyaSamplerEditor> self (this);
                                        juce::Thread::launch ([self, done, file, preset]
                                        {
                                            int num = 0;
                                            const auto error = InstrumentImport::saveKit (file, preset, num);
                                            juce::MessageManager::callAsync ([self, done, error, num, file]
                                            {
                                                if (self != nullptr)
                                                    done (result (error.isEmpty(), error.isNotEmpty() ? error : "Saved " + file.getFileName() + " with "
                                                                                       + juce::String (num) + " sample" + (num == 1 ? "" : "s")));
                                            });
                                        });
                                    });
        return true;
    }
    if (name == "loadTuning")
    {
        importChooser = std::make_unique<juce::FileChooser> ("Load a Scala scale or keyboard map",
                                                             juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.scl;*.kbm");
        importChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                    [this, done] (const juce::FileChooser& fc)
                                    {
                                        const auto f = fc.getResult();
                                        if (f == juce::File())
                                            return done (result (false, "Tuning unchanged"));
                                        auto& tuning = proc.engine.tuning;
                                        const auto error = f.hasFileExtension ("kbm") ? tuning.setKeyboardMap (f.loadFileAsString())
                                                                                       : tuning.setScale (f.loadFileAsString(), f.getFileNameWithoutExtension());
                                        done (result (error.isEmpty(), error.isEmpty() ? "Tuning: " + tuning.getName() : error));
                                    });
        return true;
    }

    if (name == "learnRange")
    {
        if (learn.active && learn.done)
            learn.done (result (false, "Cancelled"));
        int dummy;
        while (proc.popLearnedNote (dummy)) {}
        learn = { true, args[0], {}, juce::Time::getMillisecondCounter() + 15000, done };
        return true;
    }

    return false;
}

juce::var MtyaSamplerEditor::addSamples (const juce::Array<juce::File>& files, const juce::String& group, const juce::var& layerId)
{
    auto inst = juce::JSON::parse (proc.getInstrumentJson());
    const int layer = layerId.isVoid() || layerId.isUndefined() ? -1 : findLayer (inst, layerId);
    juce::String message;
    if (layer >= 0)
    {
        juce::Array<juce::var> samples;
        for (const auto& f : files)
            if (SampleTools::read (f).ok())
                samples.add (f.getFullPathName());
        if (samples.isEmpty())
            return result (false, "Couldn't read " + files[0].getFileName());
        message = juce::String (samples.size()) + (samples.size() == 1 ? " sample" : " samples") + " added to the layer";
        (*inst["layers"].getArray())[layer].getDynamicObject()->setProperty ("samples", samples);
    }
    else
    {
        const int before = inst["layers"].size();
        message = SampleTools::importFiles (inst, files, group);
        if (inst["layers"].size() == before)
            return result (false, message);
    }
    proc.setInstrumentJson (juce::JSON::toString (inst), true);
    return result (true, message);
}

void MtyaSamplerEditor::importInstrument (const juce::File& file, int choice, juce::WebBrowserComponent::NativeFunctionCompletion done)
{
    // Unpacking a library can take a while, so it happens on a thread of its own
    juce::Component::SafePointer<MtyaSamplerEditor> self (this);
    const auto folder = SampleCache::defaultSearchFolders()[1].getChildFile ("Imported");
    juce::Thread::launch ([self, file, folder, choice, done]
    {
        const auto r = InstrumentImport::load (file, folder, choice);
        juce::MessageManager::callAsync ([self, file, r, done]
        {
            if (self == nullptr)
                return;
            auto answer = result (r.ok, r.message);
            auto* o = answer.getDynamicObject();
            if (! r.choices.isEmpty())
            {
                juce::Array<juce::var> list;
                for (const auto& c : r.choices)
                    list.add (c);
                o->setProperty ("choices", list);
                o->setProperty ("path", file.getFullPathName());
            }
            else if (r.ok && r.preset.isObject())
                self->proc.presets.apply (r.preset, r.preset["name"].toString().isNotEmpty() ? r.preset["name"].toString() : r.name, r.preset["category"].toString(), {});
            else if (r.ok)
            {
                // A clean start (no effects, open filter), as the instrument was made for
                auto* inst = new juce::DynamicObject();
                inst->setProperty ("version", 1);
                inst->setProperty ("velocityCurve", "linear");
                inst->setProperty ("modRoutes", juce::Array<juce::var>());
                inst->setProperty ("layers", r.layers);
                self->proc.presets.init (r.name, juce::JSON::toString (juce::var (inst)));
            }
            done (answer);
        });
    });
}

juce::var MtyaSamplerEditor::tuningCommand (const juce::Array<juce::var>& args)
{
    // "standard", "mts" with on/off, or the name of a built-in scale
    auto& tuning = proc.engine.tuning;
    const auto what = args[0].toString();
    if (what == "mts")
        tuning.setFollowsMts ((bool) args[1]);
    else if (what == "standard")
        tuning.setStandard();
    else
        for (const auto& scale : NoteTuning::getBuiltIns())
            if (what == scale.name)
                tuning.setScale (NoteTuning::toScale (scale), scale.name);
    return result (true, "Tuning: " + tuning.getName());
}

void MtyaSamplerEditor::pollLearn()
{
    if (! learn.active)
        return;
    int note;
    while (learn.notes.size() < 2 && proc.popLearnedNote (note))
        learn.notes.add (note);

    if (learn.notes.size() >= 2)
    {
        auto inst = juce::JSON::parse (proc.getInstrumentJson());
        const auto i = findLayer (inst, learn.layerId);
        if (i >= 0)
        {
            auto& l = inst["layers"].getArray()->getReference (i);
            const int lo = juce::jmin (learn.notes[0], learn.notes[1]), hi = juce::jmax (learn.notes[0], learn.notes[1]);
            l.getDynamicObject()->setProperty ("lo", lo);
            l.getDynamicObject()->setProperty ("hi", hi);
            proc.setInstrumentJson (juce::JSON::toString (inst), true);
            learn.done (result (true, "Key range " + SampleTools::noteName (lo) + "–" + SampleTools::noteName (hi)));
        }
        else
            learn.done (result (false, "That layer no longer exists"));
        learn.active = false;
    }
    else if (juce::Time::getMillisecondCounter() > learn.deadline)
    {
        learn.done (result (false, "No keys played: try again and play the lowest, then the highest key"));
        learn.active = false;
    }
}

juce::var MtyaSamplerEditor::handleCommand (const juce::String& name, const juce::Array<juce::var>& args)
{
    auto& presets = proc.presets;

    // ---- presets ----
    if (name == "presetList")   return presets.list();
    if (name == "presetLoad")   return presets.load (juce::File (args[0].toString()));
    if (name == "presetSave")   return presets.save (args[0].toString(), args[1].toString());
    if (name == "presetFavourite") return presets.toggleFavourite (juce::File (args[0].toString()));
    if (name == "presetRandom") return presets.random();
    if (name == "presetRename") return presets.rename (juce::File (args[0].toString()), args[1].toString(), args[2].toString());
    if (name == "presetDelete") return presets.remove (juce::File (args[0].toString()));
    if (name == "presetGroup")  // with a name, chooses it; always answers with the chosen one
    {
        if (! args[0].isVoid()) presets.group = args[0].toString();
        return presets.group;
    }
    if (name == "presetPrev")   return presets.step (-1);
    if (name == "presetNext")   return presets.step (1);
    if (name == "presetInit")   return presets.init();
    if (name == "presetNew")    return presets.init (args[0].toString().trim().isNotEmpty() ? args[0].toString().trim() : juce::String ("New Instrument"),
                                                     args.size() > 1 ? args[1].toString() : juce::String());
    if (name == "presetCurrent")
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("name", presets.name);
        o->setProperty ("category", presets.category);
        o->setProperty ("path", presets.path);
        return juce::var (o);
    }
    if (name == "presetShow")   // undo brought back another preset's sound
    {
        presets.name = args[0].toString();
        presets.category = args[1].toString();
        presets.path = args[2].toString();
        if (presets.onChange)
            presets.onChange();
        return true;
    }
    if (name == "compare")
    {
        auto& ab = proc.abCompare;
        auto* o = new juce::DynamicObject();
        if (args[0].toString() == "toggle")
            proc.toggleCompare();
        else if (args[0].toString() == "copy")
        {
            ab.copyToOther();
            o->setProperty ("message", ab.isB() ? "Copied B to A" : "Copied A to B");
        }
        o->setProperty ("b", ab.isB());
        return juce::var (o);
    }
    if (name == "about")
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("version", JucePlugin_VersionString);
        o->setProperty ("format", juce::AudioProcessor::getWrapperTypeDescription (proc.wrapperType));
        return juce::var (o);
    }
    if (name == "openUrl")
    {
        // Only the About dialog's links: the page can't send the plugin anywhere else
        static const juce::StringArray allowed { "https://github.com/mtyas", "https://github.com/mtyas/mtyaSampler",
                                                 "https://mtyas.com", "https://ko-fi.com/mtyas" };
        const auto url = args[0].toString();
        if (! allowed.contains (url))
            return result (false, "That link isn't allowed");
        juce::URL (url).launchInDefaultBrowser();
        return result (true);
    }
    if (name == "presetReveal")
    {
        PresetManager::folder().createDirectory();
        PresetManager::folder().revealToUser();
        return result (true);
    }

    // ---- settings, tuning ----
    if (name == "getSettings")
    {
        auto s = proc.getSettings();
        juce::Array<juce::var> scales;
        for (const auto& b : NoteTuning::getBuiltIns())
            scales.add (b.name);
        s.getDynamicObject()->setProperty ("scales", scales);
        s.getDynamicObject()->setProperty ("mtsConnected", proc.engine.tuning.isMtsConnected());
        s.getDynamicObject()->setProperty ("tuningName", proc.engine.tuning.isStandardTuning() ? juce::String ("Standard") : proc.engine.tuning.getName());
        s.getDynamicObject()->setProperty ("followsMts", proc.engine.tuning.followsMts());
        return s;
    }
    if (name == "setSettings")
    {
        proc.setSettings (juce::JSON::parse (args[0].toString()));
        return result (true);
    }
    if (name == "tuning")
        return tuningCommand (args);

    // ---- resampling: the plugin's own output becomes a new layer ----
    if (name == "resample")
    {
        if (! proc.outputRecorder.isActive())
        {
            const auto file = SampleCache::defaultSearchFolders()[1].getChildFile ("Resampled")
                                  .getChildFile ("Resampled " + juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H.%M.%S") + ".wav");
            return proc.outputRecorder.start (file, proc.getSampleRate()) ? result (true, "Recording what you play. Press again to stop.")
                                                                           : result (false, "Couldn't write to " + file.getParentDirectory().getFullPathName());
        }
        const auto file = proc.outputRecorder.stop();
        if (file == juce::File())
            return result (false, "Nothing was played, so nothing was recorded");
        auto inst = juce::JSON::parse (proc.getInstrumentJson());
        SampleTools::importFiles (inst, { file }, "Resampled");
        if (auto* layers = inst["layers"].getArray())
        {
            // Plays at its own pitch on C3 and follows the keys; heard alone until the other layers are switched on again
            auto& l = layers->getReference (layers->size() - 1);
            for (const auto& [key, value] : std::initializer_list<std::pair<const char*, juce::var>> { { "root", 60 }, { "lo", 0 }, { "hi", 127 }, { "keyTrack", 100 }, { "solo", true } })
                l.getDynamicObject()->setProperty (key, value);
        }
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (true, "Added “" + file.getFileNameWithoutExtension() + "” as a new layer, playing solo");
    }

    // The page cannot tell where a dropped file is, so it sends what is in it, as base64
    if (name == "saveDropped")
    {
        const auto dir = SampleCache::defaultSearchFolders()[1].getChildFile ("Dropped");
        const auto given = juce::File::createLegalFileName (args[0].toString());
        juce::MemoryOutputStream data;
        if (! juce::Base64::convertFromBase64 (data, args[1].toString()) || data.getDataSize() == 0 || dir.createDirectory().failed())
            return result (false, "Couldn't save " + given);
        // The same file again: use the copy that is there
        auto file = dir.getChildFile (given);
        juce::MemoryBlock there;
        if (! (file.getSize() == (juce::int64) data.getDataSize() && file.loadFileAsData (there) && there.matches (data.getData(), data.getDataSize())))
        {
            file = file.getNonexistentSibling (false);
            if (! file.replaceWithData (data.getData(), data.getDataSize()))
                return result (false, "Couldn't save " + given);
        }
        auto r = result (true);
        r.getDynamicObject()->setProperty ("path", file.getFullPathName());
        return r;
    }

    // ---- listen back (Create page) ----
    if (name == "previewFile")
    {
        auto audio = SampleTools::read (juce::File (args[0].toString()));
        if (! audio.ok())
            return result (false, "Couldn't read that file");
        proc.clipPlayer.play (std::move (audio.buffer), audio.sampleRate);
        return result (true);
    }
    if (name == "stopPreview")
    {
        proc.clipPlayer.stop();
        return result (true);
    }

    auto inst = juce::JSON::parse (proc.getInstrumentJson());

    // ---- whole-instrument edits ----
    if (name == "autoMap" || name == "fillGaps")
    {
        const auto message = name == "autoMap" ? SampleTools::autoMap (inst) : SampleTools::fillGaps (inst);
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (true, message);
    }
    if (name == "importDropped")
    {
        const auto list = juce::JSON::parse (args[0].toString());
        juce::Array<juce::File> files;
        for (int i = 0; i < list.size(); ++i)
            files.add (juce::File (list[i].toString()));
        return addSamples (files, "Dropped", args.size() > 1 ? args[1] : juce::var());
    }

    // ---- auto start/end from the sound level: one sample, one layer, or every sample ----
    if (name == "autoRegion")
    {
        // args: layer id (or none for "all"), variation (-1 = every variation), scope ("sample" | "layer" | "all"), threshold dB
        const auto scope = args[2].toString();
        const auto threshold = args.size() > 3 && ! args[3].isVoid() ? (float) (double) args[3] : -40.0f;
        const int only = scope == "all" ? -1 : findLayer (inst, args[0]);
        if (scope != "all" && only < 0)
            return result (false, "Select a layer first");
        int found = 0, missing = 0;
        auto& layers = *inst["layers"].getArray();
        for (int li = 0; li < layers.size(); ++li)
        {
            if (only >= 0 && li != only)
                continue;
            auto* entries = layers.getReference (li)["samples"].getArray();
            if (entries == nullptr)
                continue;
            for (int vi = 0; vi < entries->size(); ++vi)
            {
                if (scope == "sample" && vi != (int) args[1])
                    continue;
                auto& entry = entries->getReference (vi);
                const auto f = SampleTools::locate (SampleTools::fileOf (entry), inst["sampleFolder"].toString());
                const auto audio = f.existsAsFile() ? SampleTools::read (f) : SampleTools::Audio();
                if (! audio.ok()) { ++missing; continue; }
                entry = SampleTools::withRegion (entry, SampleTools::findRegion (audio.buffer, audio.sampleRate, threshold));
                ++found;
            }
        }
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (found > 0, found == 0 ? juce::String ("No sample files found to analyse")
                                             : "Found start and end for " + juce::String (found) + " sample" + (found == 1 ? "" : "s")
                                                   + (missing > 0 ? " (" + juce::String (missing) + " not found)" : juce::String()));
    }

    // ---- commands on one layer (args[0] = layer id) and one of its samples (args[1] = variation, default 0) ----
    const int index = findLayer (inst, args[0]);
    if (index < 0)
        return result (false, "Select a layer first");
    auto& layer = inst["layers"].getArray()->getReference (index);
    auto* samples = layer["samples"].getArray();
    const int variation = samples != nullptr && ! samples->isEmpty() ? juce::jlimit (0, samples->size() - 1, args.size() > 1 ? (int) args[1] : 0) : 0;
    const auto sampleName = samples != nullptr && ! samples->isEmpty() ? SampleTools::fileOf ((*samples)[variation]) : juce::String();
    const auto file = SampleTools::locate (sampleName, inst["sampleFolder"].toString());

    if (name == "peaks")
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("ok", file.existsAsFile());
        o->setProperty ("file", sampleName.isNotEmpty() ? juce::File::createFileWithoutCheckingPath (sampleName).getFileName() : layer["name"].toString());
        if (file.existsAsFile())
        {
            const auto audio = SampleTools::read (file);
            if (audio.ok())
            {
                o->setProperty ("peaks", SampleTools::peaks (audio.buffer));
                o->setProperty ("seconds", audio.buffer.getNumSamples() / audio.sampleRate);
                o->setProperty ("meta", juce::String (audio.sampleRate / 1000.0, 1) + " kHz · " + juce::String (audio.bitsPerSample) + "-bit · "
                                          + juce::String (audio.buffer.getNumSamples() / audio.sampleRate, 2) + " s"
                                          + (audio.buffer.getNumChannels() > 1 ? " · stereo" : " · mono"));
            }
        }
        else
            o->setProperty ("meta", sampleName.isEmpty() || sampleName.startsWith ("(") ? "No sample yet" : "File not found: plays a stand-in tone");
        return juce::var (o);
    }

    if (! file.existsAsFile())
        return result (false, "The layer's sample file wasn't found");
    const auto audio = SampleTools::read (file);
    if (! audio.ok())
        return result (false, "Couldn't read " + file.getFileName());

    if (name == "detectRoot")
    {
        const auto hz = SampleTools::detectPitchHz (audio.buffer, audio.sampleRate);
        if (hz <= 0)
            return result (false, "No clear pitch found in " + file.getFileName());
        const auto midi = 69.0 + 12.0 * std::log2 (hz / 440.0);
        const int root = juce::jlimit (0, 127, juce::roundToInt (midi));
        const int cents = juce::roundToInt ((midi - root) * 100.0);
        layer.getDynamicObject()->setProperty ("root", root);
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (true, "Root " + SampleTools::noteName (root) + (cents != 0 ? " (" + juce::String (cents > 0 ? "+" : "") + juce::String (cents) + " ct)" : juce::String())
                                 + " · " + juce::String (hz, 1) + " Hz");
    }

    if (name == "normalize")
    {
        // Non-destructive: the engine applies a gain so the loudest sample of the layer reaches 0 dBFS
        const bool on = ! (bool) layer["normalize"];
        layer.getDynamicObject()->setProperty ("normalize", on);
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        const auto peak = audio.buffer.getMagnitude (0, audio.buffer.getNumSamples());
        return result (true, on ? "Normalize on (" + juce::String (juce::Decibels::gainToDecibels (1.0f / juce::jmax (1.0e-6f, peak)), 1) + " dB)"
                                : juce::String ("Normalize off"));
    }

    const auto seconds = audio.buffer.getNumSamples() / audio.sampleRate;
    auto entryRef = [&]() -> juce::var& { return samples->getReference (variation); };
    auto change = [&] (const char* key, const juce::var& value)
    {
        auto entry = SampleTools::withRegion (entryRef(), SampleTools::regionOf (entryRef()));
        entry.getDynamicObject()->setProperty (key, value);
        entryRef() = entry;
    };

    if (name == "slice")
    {
        // args[2]: "transients" with a sensitivity (0-100), "equal" with a number, or "clear"
        const auto how = args[2].toString();
        const auto region = SampleTools::regionOf (entryRef());
        juce::Array<juce::var> list;
        auto add = [&list] (double place) { list.add (std::round (place * 1.0e6) / 1.0e6); };
        if (how == "transients")
            for (const int at : SampleTools::findTransients (audio.buffer, audio.sampleRate, region, (float) (double) args[3] * 0.01f))
                add ((double) at / audio.buffer.getNumSamples());
        else if (how == "equal")
            for (int i = 0, n = juce::jlimit (2, 128, (int) args[3]); i < n; ++i)
                add (region.start + (region.end - region.start) * (double) i / n);
        change ("slices", list);
        change ("warp", juce::Array<juce::var>());   // it was made from the old slices
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (true, how == "clear" ? juce::String ("16 equal slices") : juce::String (list.size()) + " slice" + (list.size() == 1 ? "" : "s"));
    }

    if (name == "findLoop")
    {
        const auto region = SampleTools::regionOf (entryRef());
        const auto loop = SampleTools::findLoop (audio.buffer, audio.sampleRate, region);
        if (loop.end <= loop.start)
            return result (false, "Too short for a loop");
        auto next = region;
        next.loopStart = (float) loop.start / (float) audio.buffer.getNumSamples();
        next.loopEnd = (float) loop.end / (float) audio.buffer.getNumSamples();
        entryRef() = SampleTools::withRegion (entryRef(), next);
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (true, "Loop of " + juce::String ((loop.end - loop.start) / audio.sampleRate, 2) + " s, " + juce::String (juce::roundToInt (loop.match * 100.0f)) + " % match");
    }

    if (name == "tempo")
    {
        // args[2]: "guess", "set" with a BPM, "warp" with a strength (0-100), or "straight" (no warping)
        const auto how = args[2].toString();
        auto region = SampleTools::regionOf (entryRef());
        const auto regionSeconds = (region.end - region.start) * seconds;
        if (how == "guess" || how == "set")
        {
            region.bpm = (float) (how == "set" ? juce::jlimit (0.0, 999.0, (double) args[3]) : SampleTools::guessTempo (regionSeconds));
            change ("bpm", region.bpm);
        }
        juce::String message = region.bpm > 0 ? juce::String (region.bpm, 2) + " BPM, " + juce::String (regionSeconds * region.bpm / 60.0, 1) + " beats" : juce::String ("No tempo");
        if (how == "warp")
        {
            if (region.slices.size() < 2)
                return result (false, "Slice the sample first: warping moves the slices");
            if (region.bpm <= 0)
            {
                region.bpm = (float) SampleTools::guessTempo (regionSeconds);
                change ("bpm", region.bpm);
            }
            change ("warp", SampleTools::warpToGrid (region, seconds, region.bpm, (float) (double) args[3] * 0.01f));
            message = "Slices moved to 16th notes at " + juce::String (region.bpm, 2) + " BPM";
        }
        else if (! region.warp.empty())
            change ("warp", juce::Array<juce::var>());
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (true, message);
    }

    if (name == "sliceMidi")
    {
        // args[2]: "drag" (while the mouse is down) or "save"
        const auto region = SampleTools::regionOf (entryRef());
        const auto bpm = region.bpm > 0 ? (double) region.bpm : SampleTools::guessTempo ((region.end - region.start) * seconds);
        const bool drag = args[2].toString() == "drag";
        const auto folder = drag ? juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("mtyaSampler")
                                 : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("mtyaSampler").getChildFile ("MIDI");
        folder.createDirectory();
        const auto base = file.getFileNameWithoutExtension() + " slices";
        const auto midi = drag ? folder.getChildFile (base + ".mid") : folder.getNonexistentChildFile (base, ".mid");
        if (! SampleTools::writeSliceMidi (midi, region, seconds, bpm, layer["root"]))
            return result (false, "Couldn't write " + midi.getFullPathName());
        if (drag)
        {
            juce::DragAndDropContainer::performExternalDragDropOfFiles ({ midi.getFullPathName() }, false, this);
            return result (true);
        }
        midi.revealToUser();
        return result (true, "Saved " + midi.getFileName());
    }

    if (name == "snapZero")
    {
        // Move this sample's start, end and loop points to the nearest zero crossings
        auto& entry = samples->getReference (variation);
        entry = SampleTools::withRegion (entry, SampleTools::snapRegion (audio.buffer, SampleTools::regionOf (entry)));
        proc.setInstrumentJson (juce::JSON::toString (inst), true);
        return result (true, "Snapped to zero crossings");
    }

    return result (false, "“" + name + "” isn't a command");
}

void MtyaSamplerEditor::changeListenerCallback (juce::ChangeBroadcaster*)
{
    // Instrument changed from C++ (state recall, sample import...) → tell the UI
    browser.emitEventIfBrowserIsVisible ("instrumentChanged", proc.getInstrumentJson());
}

void MtyaSamplerEditor::timerCallback()
{
    proc.clipPlayer.collectGarbage();
    pollLearn();

    // With nothing sounding or moving, five updates a second are plenty. One more goes out when it stops.
    const auto recorder = proc.recorder.getState();
    float moved = 0;
    for (int i = 0; i < proc.engine.paramIds().size(); ++i)
        moved += (float) (i + 1) * proc.engine.getParamOffset (i);
    const auto keysDown = proc.engine.getKeysDown();
    for (const auto word : keysDown)
        moved += (float) (word % 100003);
    const bool busy = proc.activeVoices.load() > 0 || proc.meterL.load() > 1.0e-4f || proc.meterR.load() > 1.0e-4f || std::abs (moved - lastMoved) > 1.0e-4f
                      || proc.clipPlayer.isPlaying() || proc.outputRecorder.isActive()
                      || recorder["status"].toString() != "idle" || (double) recorder["inDb"] > -70.0;
    lastMoved = moved;
    const bool send = busy || wasBusy || ++quietTicks >= 6;
    wasBusy = busy;
    if (! send)
        return;
    quietTicks = 0;

    auto* m = new juce::DynamicObject();
    m->setProperty ("l", proc.meterL.load());
    m->setProperty ("r", proc.meterR.load());
    m->setProperty ("voices", proc.activeVoices.load());
    m->setProperty ("cpu", proc.cpuLoad.load() * 100.0f);
    m->setProperty ("samples", proc.loader.loadedSamples.load());
    m->setProperty ("missing", proc.loader.missingSamples.load());
    m->setProperty ("rr", proc.loader.rrPositions());
    m->setProperty ("previewing", proc.clipPlayer.isPlaying());
    m->setProperty ("memory", (double) proc.loader.streamer.getBytesInUse() / (1024.0 * 1024.0));
    m->setProperty ("gaps", proc.loader.streamer.underruns.load());
    m->setProperty ("resampling", proc.outputRecorder.isActive() ? proc.outputRecorder.seconds() : -1.0);
    SamplerEngine::Playhead heads[SamplerEngine::maxPlayheads];
    juce::Array<juce::var> playheads;
    for (int k = 0, n = proc.engine.getPlayheads (heads, SamplerEngine::maxPlayheads); k < n; ++k)
        playheads.add (juce::Array<juce::var> { heads[k].layerId, heads[k].variation, heads[k].position });
    m->setProperty ("playheads", playheads);
    juce::Array<juce::var> held;
    for (int k = 0; k < 128; ++k)
        if ((keysDown[(size_t) k / 32] >> (k % 32) & 1u) != 0)
            held.add (k);
    m->setProperty ("keys", held);
    if (const auto [note, velocity] = proc.engine.getLastPlayed(); velocity > 0)
        m->setProperty ("last", juce::Array<juce::var> { note, velocity });

    // For the moving marks: the newest note, and how far modulation moves the shared knobs
    if (const auto live = proc.engine.getLiveNote(); live.playing)
    {
        auto list = [] (const auto& values)
        {
            juce::Array<juce::var> a;
            for (const auto v : values)
                a.add (v);
            return juce::var (a);
        };
        auto* note = new juce::DynamicObject();
        note->setProperty ("layer", live.layerId);
        note->setProperty ("down", live.keyDown);
        note->setProperty ("seconds", live.seconds);
        note->setProperty ("env", list (live.env));
        note->setProperty ("lfo", list (live.lfo));
        note->setProperty ("cycles", list (live.lfoCycles));
        auto* knobs = new juce::DynamicObject();
        for (size_t i = 0; i < live.knob.size(); ++i)
            knobs->setProperty (SamplerEngine::LiveNote::knobIds[i], live.knob[i]);
        note->setProperty ("knobs", juce::var (knobs));
        m->setProperty ("note", juce::var (note));
    }
    auto* offsets = new juce::DynamicObject();
    const auto& ids = proc.engine.paramIds();
    for (int i = 0; i < ids.size(); ++i)
        if (const auto o = proc.engine.getParamOffset (i); std::abs (o) > 0.001f)
            offsets->setProperty (ids[i], o);
    m->setProperty ("offsets", juce::var (offsets));
    browser.emitEventIfBrowserIsVisible ("meters", juce::var (m));
    browser.emitEventIfBrowserIsVisible ("recorderState", recorder);
}
