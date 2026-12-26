#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_audio_basics/juce_audio_basics.h>
#include "SampleRecorder.h"
#include "SamplerEngine.h"
#include "SampleLoader.h"
#include "FxChain.h"
#include "PresetManager.h"
#include "ABCompare.h"

// mtyaSampler audio processor.
//
// Two kinds of state:
//  * Automatable parameters: built from ui/params.json into `apvts`. Hosts see and automate these.
//  * The instrument: layers, mapping, round robin etc. Not automatable. Kept as JSON (schema in
//    docs/ui-spec.md), edited by the Layers page, saved with the plugin state.
//
// Signal flow: SamplerEngine (voices, filter, envelopes, LFOs, modulation; its instrument maps are
// built by SampleLoader on a background thread) → FxChain (in the instrument's order) → Master →
// Create-page guide audio. Layers routed to Bus 2–4 skip the FX and Master when the host has
// those outputs switched on. See CLAUDE.md.
class MtyaSamplerProcessor final : public juce::AudioProcessor,
                                   public juce::ChangeBroadcaster
{
public:
    MtyaSamplerProcessor();
    ~MtyaSamplerProcessor() override = default;

    // AudioProcessor
    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }   // Create page: auto-sampling a MIDI instrument
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return FxChain::tailSeconds; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    // Parameters (order matters: the spec must exist before apvts is built)
    const juce::var paramSpec;
    juce::AudioProcessorValueTreeState apvts;

    // Instrument JSON (layers + global settings). Thread-safe.
    juce::String getInstrumentJson() const;
    // notifyUi = false when the change came from the UI itself.
    void setInstrumentJson (const juce::String& json, bool notifyUi);

    // Notes and wheels played on the on-screen keyboard (message thread → audio thread).
    juce::MidiMessageCollector uiMidi;

    // Create page: the sample-recording assistant. It records from the plugin's audio input.
    SampleRecorder recorder;

    // The sampler, its effects and the thread that loads its samples (declared after apvts: they read its parameters)
    SamplerEngine engine;
    FxChain fx;
    SampleLoader loader;

    PresetManager presets { *this };

    // Two versions of the sound to compare. The settings and the window size stay as they are
    ABCompare abCompare { *this, {} };
    void toggleCompare();

    // Plays a file through the output once (Create page "listen back"). Message thread → audio thread.
    class ClipPlayer
    {
    public:
        ~ClipPlayer();
        void play (juce::AudioBuffer<float>&& audio, double sampleRate);   // message thread
        void stop() { stopRequest = true; }                              // any thread
        void process (juce::AudioBuffer<float>& out, double hostRate) noexcept;   // audio thread
        void collectGarbage();                                           // message thread
        bool isPlaying() const noexcept { return playing.load(); }
    private:
        struct Clip { juce::AudioBuffer<float> audio; double rate = 44100; };
        std::atomic<Clip*> pending { nullptr }, retired { nullptr };
        Clip* current = nullptr;
        double pos = 0;
        std::atomic<bool> stopRequest { false }, playing { false };
    };
    ClipPlayer clipPlayer;

    // Settings of this copy of the plugin that aren't part of the sound: MPE, bend range, tuning, memory for
    // long samples. A JSON object, saved with the project. Message thread.
    juce::var getSettings() const;
    void setSettings (const juce::var&);

    // Resampling: writes the main output to a file while it's on. Message thread, except process().
    class OutputRecorder
    {
    public:
        OutputRecorder() { thread.startThread(); }
        ~OutputRecorder() { stop(); thread.stopThread (4000); }
        bool start (const juce::File&, double sampleRate);
        juce::File stop();                                   // the finished file, or none if nothing was recorded
        bool isActive() const noexcept { return active.load(); }
        double seconds() const noexcept { return (double) frames.load() / rate; }
        void process (const juce::AudioBuffer<float>&) noexcept;   // audio thread
    private:
        juce::TimeSliceThread thread { "mtyaSampler resampling" };
        std::unique_ptr<juce::AudioFormatWriter::ThreadedWriter> writer;
        juce::SpinLock lock;                                 // the audio thread only tries it
        juce::File file;
        double rate = 44100;
        std::atomic<bool> active { false };
        std::atomic<juce::int64> frames { 0 };
    };
    OutputRecorder outputRecorder;

    // Note-ons from the host and the on-screen keyboard, for "Learn key range". Audio → message thread.
    bool popLearnedNote (int& note);

    // Window size, remembered with the plugin state
    std::atomic<int> editorWidth { 0 }, editorHeight { 0 };
    juce::File lastSampleFolder;   // where samples were chosen last

    // Read by the editor's timer for meters/stats.
    std::atomic<float> meterL { 0.0f }, meterR { 0.0f };
    std::atomic<int> activeVoices { 0 };
    std::atomic<float> cpuLoad { 0.0f };

private:
    mutable juce::CriticalSection instrumentLock;
    juce::String instrumentJson;

    juce::AudioBuffer<float> inputCopy;   // input saved before the buffer is cleared
    juce::AbstractFifo learnFifo { 64 };
    std::array<int, 64> learnNotes {};
    juce::AudioProcessLoadMeasurer loadMeasurer;
    std::atomic<float>* masterVol = nullptr;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MtyaSamplerProcessor)
};
