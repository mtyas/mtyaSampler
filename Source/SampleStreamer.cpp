#include "SampleData.h"

// ---------------- PagedAudio ----------------
PagedAudio::PagedAudio (int numPages, int numChannels, std::shared_ptr<std::atomic<juce::int64>> bytesInUse)
    : count (numPages), channels (numChannels),
      pages (std::make_unique<std::atomic<float*>[]> ((size_t) numPages)),
      state (std::make_unique<std::atomic<juce::uint8>[]> ((size_t) numPages)),
      lastUsed (std::make_unique<std::atomic<juce::uint32>[]> ((size_t) numPages)),
      keep (std::make_unique<std::atomic<bool>[]> ((size_t) numPages)),
      bytes (std::move (bytesInUse))
{
    for (int i = 0; i < count; ++i)
    {
        pages[(size_t) i] = nullptr;
        state[(size_t) i] = empty;
        lastUsed[(size_t) i] = 0;
        keep[(size_t) i] = false;
    }
}

PagedAudio::~PagedAudio()
{
    // The last user is gone (no voice, map or thread holds this sample), so nothing can be reading the pages
    for (int i = 0; i < count; ++i)
        if (auto* p = pages[(size_t) i].load())
        {
            delete[] p;
            bytes->fetch_sub (bytesPerPage());
        }
}

void PagedAudio::install (int page, float* data)
{
    float* expected = nullptr;
    if (pages[(size_t) page].compare_exchange_strong (expected, data))
    {
        bytes->fetch_add (bytesPerPage());
        state[(size_t) page] = ready;
    }
    else
        delete[] data;
}

// ---------------- SampleData ----------------
bool SampleData::copy (int channel, int start, int num, float* dest) const noexcept
{
    const int ch = juce::jmin (channel, channels - 1);
    bool complete = true;
    int done = 0;
    while (done < num)
    {
        const int at = start + done;
        if (at < 0 || at >= length)
        {
            dest[done++] = 0.0f;
            continue;
        }
        if (paged == nullptr)
        {
            const int n = juce::jmin (num - done, length - at);
            juce::FloatVectorOperations::copy (dest + done, audio.getReadPointer (ch) + at, n);
            done += n;
            continue;
        }
        const int page = at / PagedAudio::pageFrames, offset = at % PagedAudio::pageFrames;
        const int n = juce::jmin (num - done, PagedAudio::pageFrames - offset, length - at);
        if (const auto* p = paged->pages[(size_t) page].load())
            juce::FloatVectorOperations::copy (dest + done, p + ch * PagedAudio::stride + PagedAudio::guard + offset, n);
        else
        {
            juce::FloatVectorOperations::clear (dest + done, n);
            complete = false;
        }
        done += n;
    }
    return complete;
}

// ---------------- SampleStreamer ----------------
SampleStreamer::SampleStreamer() : juce::Thread ("mtyaSampler disk")
{
    formats.registerBasicFormats();
    startThread (juce::Thread::Priority::high);
}

SampleStreamer::~SampleStreamer()
{
    stopThread (4000);
    freeRetired (true);
}

void SampleStreamer::add (const SamplePtr& s)
{
    const std::lock_guard<std::mutex> guard (lock);
    samples[s.get()] = s;
}

void SampleStreamer::request (const SampleData& s, int page) noexcept
{
    auto& paged = *s.paged;
    if (page < 0 || page >= paged.count)
        return;
    paged.lastUsed[(size_t) page].store (now(), std::memory_order_relaxed);
    auto expected = (juce::uint8) PagedAudio::empty;
    if (! paged.state[(size_t) page].compare_exchange_strong (expected, PagedAudio::wanted))
        return;   // there, or on its way
    bool queued = false;
    fifo.write (1).forEach ([&] (int i) { queue[(size_t) i] = { &s, page }; queued = true; });
    if (! queued)
        paged.state[(size_t) page] = PagedAudio::empty;   // asked for again next time
}

void SampleStreamer::waitFor (const SampleData& s, int page)
{
    if (page < 0 || page >= s.paged->count)
        return;
    for (int tries = 0; tries < 10000 && s.paged->pages[(size_t) page].load() == nullptr; ++tries)
    {
        request (s, page);
        notify();
        juce::Thread::sleep (1);
    }
}

void SampleStreamer::load (const SampleData& s, int page, juce::AudioFormatReader& reader)
{
    auto& paged = *s.paged;
    if (paged.pages[(size_t) page].load() != nullptr)
        return;
    constexpr int stride = PagedAudio::stride, guard = PagedAudio::guard;
    auto* data = new float[(size_t) (stride * paged.channels)]();
    float* channels[2] { data, paged.channels > 1 ? data + stride : nullptr };

    // The page with its guard frames. Outside the file, the first and last samples are held.
    const auto first = (juce::int64) page * PagedAudio::pageFrames - guard;
    const int from = (int) juce::jmax ((juce::int64) 0, -first);
    const int to = (int) juce::jmin ((juce::int64) stride, (juce::int64) s.length - first);
    if (to > from)
    {
        juce::AudioBuffer<float> view (channels, paged.channels, stride);
        reader.read (&view, from, to - from, first + from, true, paged.channels > 1);
        for (int ch = 0; ch < paged.channels; ++ch)
        {
            std::fill (channels[ch], channels[ch] + from, channels[ch][from]);
            std::fill (channels[ch] + to, channels[ch] + stride, channels[ch][to - 1]);
        }
    }

    paged.install (page, data);
}

juce::AudioFormatReader* SampleStreamer::readerFor (const SampleData& s)
{
    auto it = files.find (s.path);
    if (it == files.end())
    {
        // Systems limit how many files a program may have open
        if (files.size() >= 32)
            files.erase (std::min_element (files.begin(), files.end(), [] (const auto& a, const auto& b) { return a.second.lastUse < b.second.lastUse; }));
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (juce::File (s.path)));
        it = files.emplace (s.path, OpenFile { std::move (reader), 0 }).first;
    }
    it->second.lastUse = ++fileClock;
    return it->second.reader.get();
}

void SampleStreamer::read (const SamplePtr& s, int page)
{
    auto& paged = *s->paged;
    if (paged.pages[(size_t) page].load() != nullptr)
        return;
    if (auto* reader = readerFor (*s))
        load (*s, page, *reader);
    else
        paged.install (page, new float[(size_t) (PagedAudio::stride * paged.channels)]());   // the file has gone: silence, so nothing waits for it
}

bool SampleStreamer::serve()
{
    bool any = false;
    for (;;)
    {
        Request r;
        bool got = false;
        fifo.read (1).forEach ([&] (int i) { r = queue[(size_t) i]; got = true; });
        if (! got || threadShouldExit())
            return any;
        SamplePtr s;
        {
            const std::lock_guard<std::mutex> guard (lock);
            if (auto it = samples.find (r.sample); it != samples.end())
                s = it->second.lock();
        }
        if (s != nullptr && r.page < s->paged->count)
        {
            read (s, r.page);
            any = true;
        }
    }
}

bool SampleStreamer::readAhead()
{
    if (bytes->load() > limit.load() - (juce::int64) 32 * 1024 * 1024)
        return false;

    // The next missing page, starting with the file we were in
    SamplePtr s;
    int page = -1;
    {
        const std::lock_guard<std::mutex> guard (lock);
        auto it = samples.lower_bound (fillCursor);
        for (size_t n = 0; n < samples.size() && page < 0; ++n, ++it)
        {
            if (it == samples.end())
                it = samples.begin();
            auto candidate = it->second.lock();
            if (candidate == nullptr)
                continue;
            for (int i = 0; i < candidate->paged->count; ++i)
                if (candidate->paged->state[(size_t) i].load() == PagedAudio::empty)
                {
                    page = i;
                    s = candidate;
                    fillCursor = it->first;
                    break;
                }
        }
    }
    if (page < 0)
        return false;
    auto expected = (juce::uint8) PagedAudio::empty;
    if (s->paged->state[(size_t) page].compare_exchange_strong (expected, PagedAudio::wanted))
        read (s, page);
    return true;
}

void SampleStreamer::trim()
{
    // Forget samples that are gone
    {
        const std::lock_guard<std::mutex> guard (lock);
        for (auto it = samples.begin(); it != samples.end();)
            it = it->second.expired() ? samples.erase (it) : std::next (it);
    }

    const auto max = limit.load();
    if (bytes->load() <= max)
        return;

    struct Candidate { juce::uint32 age; SamplePtr sample; int page; };
    std::vector<Candidate> candidates;
    // The audio thread goes on meanwhile: a page used since `clock` was read is 0 old, not 4 billion
    const auto clock = now();
    auto ageOf = [clock] (const PagedAudio& paged, int page)
    {
        const auto age = clock - paged.lastUsed[(size_t) page].load();
        return (juce::int32) age < 0 ? 0u : age;
    };
    {
        const std::lock_guard<std::mutex> guard (lock);
        for (auto& [key, weak] : samples)
            if (auto s = weak.lock())
                for (int i = 0; i < s->paged->count; ++i)
                    if (s->paged->state[(size_t) i].load() == PagedAudio::ready && ! s->paged->keep[(size_t) i].load())
                        candidates.push_back ({ ageOf (*s->paged, i), s, i });
    }
    std::sort (candidates.begin(), candidates.end(), [] (const Candidate& a, const Candidate& b) { return a.age > b.age; });
    auto target = bytes->load();
    for (const auto& c : candidates)
    {
        if (target <= max - max / 10 || c.age < 64)   // never what has just been played
            break;
        auto& paged = *c.sample->paged;
        if (ageOf (paged, c.page) < 64)   // asked for since the list was made
            continue;
        auto* data = paged.pages[(size_t) c.page].exchange (nullptr);
        paged.state[(size_t) c.page] = PagedAudio::empty;
        if (data != nullptr)
        {
            retired.push_back ({ data, epoch.load(), paged.bytesPerPage() });
            target -= paged.bytesPerPage();
        }
    }
}

void SampleStreamer::freeRetired (bool all)
{
    // A page taken out while a block was being worked on is only free once that block has finished
    const auto clock = epoch.load();
    retired.erase (std::remove_if (retired.begin(), retired.end(), [&] (const Retired& r)
    {
        if (! all && (r.epoch & 1u) != 0 && r.epoch == clock)
            return false;
        delete[] r.data;
        bytes->fetch_sub (r.size);
        return true;
    }), retired.end());
}

void SampleStreamer::run()
{
    int quiet = 0;
    while (! threadShouldExit())
    {
        const bool served = serve();
        freeRetired (false);
        const auto clock = juce::Time::getMillisecondCounter();
        if (clock - lastTrim > 100)
        {
            lastTrim = clock;
            trim();
        }
        quiet = served ? 0 : juce::jmin (quiet + 1, 1000);
        if (served || readAhead())
            continue;
        wait (quiet < 200 ? 5 : 20);
    }
}
