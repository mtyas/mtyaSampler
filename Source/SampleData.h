#pragma once
#include <juce_audio_formats/juce_audio_formats.h>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

// The audio of a long file, in pages that come from disk when they're needed (see SampleStreamer).
// The audio thread only reads the atomics; pages are put in and taken out by the streamer's thread.
struct PagedAudio
{
    static constexpr int pageFrames = 16384;
    static constexpr int guard = 40;                       // frames repeated on both sides, so one read stays in one page
    static constexpr int stride = pageFrames + 2 * guard;  // frames stored per channel

    enum State : juce::uint8 { empty, wanted, ready };

    PagedAudio (int numPages, int numChannels, std::shared_ptr<std::atomic<juce::int64>> bytesInUse);
    ~PagedAudio();

    // Puts a page in place and counts it; deletes `data` if another thread was faster. Streamer and loader threads.
    void install (int page, float* data);
    juce::int64 bytesPerPage() const noexcept { return (juce::int64) stride * channels * (juce::int64) sizeof (float); }

    const int count, channels;
    std::unique_ptr<std::atomic<float*>[]> pages;
    std::unique_ptr<std::atomic<juce::uint8>[]> state;
    std::unique_ptr<std::atomic<juce::uint32>[]> lastUsed;   // the engine's block counter
    std::unique_ptr<std::atomic<bool>[]> keep;               // where notes start: stays in memory

private:
    std::shared_ptr<std::atomic<juce::int64>> bytes;
};

// One audio file, at its own sample rate (1 or 2 channels): all of it in `audio`, or in `paged`.
struct SampleData
{
    juce::AudioBuffer<float> audio;
    std::unique_ptr<PagedAudio> paged;
    int length = 0, channels = 1;   // frames in the file
    double sampleRate = 44100.0;
    juce::String path;
    float periodSamples = 0; // detected pitch period (in the file's samples) for Formant mode; 0 = unknown
    bool missing = false;    // the file wasn't found: this is the stand-in tone (see SampleCache)

    // Largest absolute sample value, for non-destructive normalize. 0 = not measured yet (long files)
    mutable std::atomic<float> peak { 0.0f };

    // `num` frames from `start` on, copied into `dest`; false when some of them aren't in memory (left silent)
    bool copy (int channel, int start, int num, float* dest) const noexcept;
};
using SamplePtr = std::shared_ptr<const SampleData>;

// Reads the pages of long files from disk, on its own thread.
//
// Pages a voice will need soon are asked for by the audio thread (request) and come first. When there's
// nothing to do and the memory limit allows it, the rest of each file is read too, so instruments
// that fit end up fully in memory. Over the limit, the pages that were used longest ago go.
class SampleStreamer final : private juce::Thread
{
public:
    SampleStreamer();
    ~SampleStreamer() override;

    // Loader thread
    void add (const SamplePtr&);
    std::shared_ptr<std::atomic<juce::int64>> counter() const { return bytes; }

    // Audio thread. `begin` and `end` go around every block, so pages are only freed when it can't be reading them.
    void begin() noexcept { epoch.fetch_add (1); }
    void end() noexcept { epoch.fetch_add (1); }
    juce::uint32 now() const noexcept { return epoch.load (std::memory_order_relaxed); }
    void request (const SampleData&, int page) noexcept;
    // Offline rendering only: waits until the page is there
    void waitFor (const SampleData&, int page);

    // How much audio may stay in memory (long files only; short ones always do)
    void setMemoryLimit (juce::int64 numBytes) noexcept { limit = numBytes; }
    juce::int64 getMemoryLimit() const noexcept { return limit.load(); }
    juce::int64 getBytesInUse() const noexcept { return bytes->load(); }
    std::atomic<int> underruns { 0 };       // reads that found nothing, for the display

    // Fills one page from an open reader and puts it in place. Also used by the loader for the start of each file.
    static void load (const SampleData&, int page, juce::AudioFormatReader&);

private:
    void run() override;
    bool serve();                 // requests from the audio thread; true if there were any
    bool readAhead();             // fills memory in quiet moments; true if it read a page
    void trim();
    void freeRetired (bool all);
    void read (const SamplePtr&, int page);
    juce::AudioFormatReader* readerFor (const SampleData&);

    struct Request { const SampleData* sample = nullptr; int page = 0; };
    static constexpr int queueSize = 1024;
    std::array<Request, queueSize> queue;
    juce::AbstractFifo fifo { queueSize };

    std::mutex lock;              // protects `samples`
    std::map<const SampleData*, std::weak_ptr<const SampleData>> samples;

    struct OpenFile { std::unique_ptr<juce::AudioFormatReader> reader; juce::uint32 lastUse = 0; };
    std::map<juce::String, OpenFile> files;   // the few most recently used
    juce::uint32 fileClock = 0;
    juce::AudioFormatManager formats;

    struct Retired { float* data; juce::uint32 epoch; juce::int64 size; };
    std::vector<Retired> retired;

    std::shared_ptr<std::atomic<juce::int64>> bytes = std::make_shared<std::atomic<juce::int64>> (0);
    std::atomic<juce::int64> limit { (juce::int64) 1024 * 1024 * 1024 };
    std::atomic<juce::uint32> epoch { 0 };    // odd while the audio thread is working
    juce::uint32 lastTrim = 0;
    const SampleData* fillCursor = nullptr;
};
