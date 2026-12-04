/*
    Diagnostic logging for the FL Studio "output 1 silent until the editor opens" investigation.

    Disabled by default: with HISE_FL_DIAG undefined or 0 this header only defines an empty macro.
    To enable it, add HISE_FL_DIAG=1 to the project's extra preprocessor definitions and re-export.
    HISE_FL_DIAG_PERIOD_MS sets the periodic snapshot interval (default 1000 ms).

    Producers (including the audio thread) only copy a fixed-size record into a bounded lock-free
    queue: no allocation, no lock, no I/O. A background thread drains the queue into one file per
    plugin instance: %TEMP%\DreadDrumz_FLDiag_<date>_<time>_inst<nn>_<address>.log
*/

#pragma once

#ifndef HISE_FL_DIAG
 #define HISE_FL_DIAG 0
#endif

#if HISE_FL_DIAG

#define JUCE_FL_DIAG_LOG(...) juce::fldiag::log(__VA_ARGS__)

#ifndef HISE_FL_DIAG_PERIOD_MS
 #define HISE_FL_DIAG_PERIOD_MS 1000
#endif

#include <atomic>
#include <initializer_list>
#include <memory>
#include <vector>

namespace juce
{
namespace fldiag
{

struct Record
{
    double timeMs;
    const void* instance;
    void* threadId;
    char name[80];
    int64 ints[6];
    float floats[4];
    uint8 numInts;
    uint8 numFloats;
};

/** Bounded multi-producer queue (Vyukov). Pushing never blocks: a full queue drops the record. */
class RecordQueue
{
public:
    RecordQueue() noexcept
    {
        for (size_t i = 0; i < capacity; ++i)
            cells[i].sequence.store (i, std::memory_order_relaxed);
    }

    bool push (const Record& record) noexcept
    {
        auto pos = enqueuePos.load (std::memory_order_relaxed);

        for (;;)
        {
            auto& cell = cells[pos & (capacity - 1)];
            auto seq = cell.sequence.load (std::memory_order_acquire);
            auto diff = (intptr_t) seq - (intptr_t) pos;

            if (diff == 0)
            {
                if (enqueuePos.compare_exchange_weak (pos, pos + 1, std::memory_order_relaxed))
                {
                    cell.record = record;
                    cell.sequence.store (pos + 1, std::memory_order_release);
                    return true;
                }
            }
            else if (diff < 0)
            {
                return false;
            }
            else
            {
                pos = enqueuePos.load (std::memory_order_relaxed);
            }
        }
    }

    bool pop (Record& record) noexcept
    {
        auto pos = dequeuePos.load (std::memory_order_relaxed);
        auto& cell = cells[pos & (capacity - 1)];

        if ((intptr_t) cell.sequence.load (std::memory_order_acquire) - (intptr_t) (pos + 1) < 0)
            return false;

        dequeuePos.store (pos + 1, std::memory_order_relaxed);
        record = cell.record;
        cell.sequence.store (pos + capacity, std::memory_order_release);
        return true;
    }

private:
    static constexpr size_t capacity = 16384; // must be a power of two

    struct Cell
    {
        std::atomic<size_t> sequence;
        Record record;
    };

    Cell cells[capacity];
    std::atomic<size_t> enqueuePos { 0 };
    std::atomic<size_t> dequeuePos { 0 };
};

inline RecordQueue& getQueue() noexcept
{
    static RecordQueue queue;
    return queue;
}

inline std::atomic<int64> droppedRecords { 0 };
inline std::atomic<double> fastWindowEndMs { 0.0 };

static constexpr double fastPeriodMs = 50.0;

/** Logs two text fragments plus numbers. Safe on the audio thread: the strings are copied into the record. */
inline void logWithSuffix (const void* instance, const char* prefix, const char* suffix,
                           std::initializer_list<int64> ints = {},
                           std::initializer_list<float> floats = {}) noexcept
{
    Record r;
    r.timeMs = Time::getMillisecondCounterHiRes();
    r.instance = instance;
    r.threadId = Thread::getCurrentThreadId();

    size_t pos = 0;

    for (auto* text : { prefix, suffix })
        if (text != nullptr)
            while (*text != 0 && pos < sizeof (r.name) - 1)
                r.name[pos++] = *text++;

    r.name[pos] = 0;

    r.numInts = 0;
    for (auto v : ints)
        if (r.numInts < 6)
            r.ints[r.numInts++] = v;

    r.numFloats = 0;
    for (auto v : floats)
        if (r.numFloats < 4)
            r.floats[r.numFloats++] = v;

    if (! getQueue().push (r))
        droppedRecords.fetch_add (1, std::memory_order_relaxed);
}

inline void log (const void* instance, const char* name,
                 std::initializer_list<int64> ints = {},
                 std::initializer_list<float> floats = {}) noexcept
{
    logWithSuffix (instance, name, nullptr, ints, floats);
}

/** Raises the snapshot rate for a while, to see what changes right after an event. */
inline void startFastWindow (double durationMs = 3000.0) noexcept
{
    fastWindowEndMs.store (Time::getMillisecondCounterHiRes() + durationMs, std::memory_order_relaxed);
}

/** True when the caller should emit its periodic snapshot. lastEmitMs is owned by the caller's thread. */
inline bool shouldEmit (double& lastEmitMs) noexcept
{
    const auto now = Time::getMillisecondCounterHiRes();
    const auto period = now < fastWindowEndMs.load (std::memory_order_relaxed) ? fastPeriodMs
                                                                               : (double) HISE_FL_DIAG_PERIOD_MS;
    if (now - lastEmitMs < period)
        return false;

    lastEmitMs = now;
    return true;
}

//==============================================================================
/** Peak accumulators filled on the audio thread and flushed with the periodic snapshot.
    Slots are only registered from prepareToPlay.
*/
class ProbeTable
{
public:
    int registerSlot (const String& name)
    {
        const auto numUsed = numSlots.load (std::memory_order_acquire);

        for (int i = 0; i < numUsed; ++i)
            if (name == slots[i].name)
                return i;

        if (numUsed == maxSlots)
            return -1;

        name.copyToUTF8 (slots[numUsed].name, sizeof (slots[numUsed].name));
        numSlots.store (numUsed + 1, std::memory_order_release);
        return numUsed;
    }

    const char* getName (int slot) const noexcept
    {
        return isPositiveAndBelow (slot, maxSlots) ? slots[slot].name : "?";
    }

    /** Adds a stereo pair. Non-finite samples are counted, because they would otherwise hide from the peak. */
    void addStereo (int slot, const float* left, const float* right, int numSamples) noexcept
    {
        if (! isPositiveAndBelow (slot, numSlots.load (std::memory_order_acquire)))
            return;

        auto& s = slots[slot];

        for (int i = 0; i < numSamples; ++i)
        {
            const auto l = left[i];
            const auto r = right[i];

            if (! juce_isfinite (l) || ! juce_isfinite (r))
            {
                ++s.numNonFinite;
                continue;
            }

            s.peakLeft  = jmax (s.peakLeft,  std::abs (l));
            s.peakRight = jmax (s.peakRight, std::abs (r));
        }
    }

    /** Adds every channel from firstChannel on, and remembers the loudest one. */
    void addOtherChannels (int slot, const float* const* channels, int firstChannel, int numChannels, int numSamples) noexcept
    {
        if (! isPositiveAndBelow (slot, numSlots.load (std::memory_order_acquire)))
            return;

        auto& s = slots[slot];

        for (int c = firstChannel; c < numChannels; ++c)
        {
            float channelPeak = 0.0f;

            for (int i = 0; i < numSamples; ++i)
            {
                const auto v = channels[c][i];

                if (juce_isfinite (v))
                    channelPeak = jmax (channelPeak, std::abs (v));
                else
                    ++s.numNonFinite;
            }

            if (channelPeak > s.peakLeft)
            {
                s.peakLeft = channelPeak;
                s.loudestChannel = c;
            }
        }
    }

    void flush (const void* instance) noexcept
    {
        const auto numUsed = numSlots.load (std::memory_order_acquire);

        for (int i = 0; i < numUsed; ++i)
        {
            auto& s = slots[i];
            logWithSuffix (instance, "peak ", s.name, { (int64) s.numNonFinite, (int64) s.loudestChannel },
                           { s.peakLeft, s.peakRight });
            s.peakLeft = s.peakRight = 0.0f;
            s.numNonFinite = 0;
            s.loudestChannel = -1;
        }
    }

private:
    static constexpr int maxSlots = 40;

    struct Slot
    {
        char name[48] = {};
        float peakLeft = 0.0f;
        float peakRight = 0.0f;
        int numNonFinite = 0;
        int loudestChannel = -1;
    };

    Slot slots[maxSlots];
    std::atomic<int> numSlots { 0 };
};

//==============================================================================
class Writer : private Thread
{
public:
    Writer() : Thread ("FL diagnostic log writer")
    {
        startThread (2);
    }

    ~Writer() override
    {
        stopThread (2000);
    }

private:
    struct InstanceFile
    {
        const void* instance;
        std::unique_ptr<FileOutputStream> stream;
        Time startTime;
        double startMs;
    };

    void run() override
    {
        while (! threadShouldExit())
        {
            drain();
            wait (100);
        }

        drain();
    }

    InstanceFile& getFile (const void* instance)
    {
        for (auto& f : files)
            if (f.instance == instance)
                return f;

        const auto now = Time::getCurrentTime();
        const auto index = (int) files.size() + 1;

        auto name = "DreadDrumz_FLDiag_" + now.formatted ("%Y-%m-%d_%H-%M-%S")
                  + "_inst" + String (index).paddedLeft ('0', 2)
                  + "_" + String::toHexString ((pointer_sized_int) instance) + ".log";

        auto file = File::getSpecialLocation (File::tempDirectory).getChildFile (name).getNonexistentSibling();

        files.push_back ({ instance, file.createOutputStream(), now, Time::getMillisecondCounterHiRes() });

        auto& created = files.back();

        if (created.stream != nullptr)
        {
            *created.stream << "# FL diagnostic log, started " << now.toString (true, true, true, true) << "\n"
                            << "# host: " << File::getSpecialLocation (File::hostApplicationPath).getFullPathName() << "\n"
                            << "# instance: " << String::toHexString ((pointer_sized_int) instance) << "\n"
                            << "# line format: wallclock +msSinceFileStart tid=threadId name = ints | floats\n";
        }

        return created;
    }

    void drain()
    {
        Record r;
        bool wroteSomething = false;

        while (getQueue().pop (r))
        {
            auto& f = getFile (r.instance);

            if (f.stream == nullptr)
                continue;

            const auto elapsed = r.timeMs - f.startMs;
            const auto wall = f.startTime + RelativeTime::milliseconds ((int64) elapsed);

            String line;
            line << wall.formatted ("%H:%M:%S") << "." << String (wall.getMilliseconds()).paddedLeft ('0', 3)
                 << " +" << String (elapsed, 1)
                 << " tid=" << String::toHexString ((pointer_sized_int) r.threadId)
                 << " " << r.name;

            if (r.numInts > 0 || r.numFloats > 0)
                line << " =";

            for (int i = 0; i < r.numInts; ++i)
                line << " " << r.ints[i];

            if (r.numFloats > 0)
                line << " |";

            for (int i = 0; i < r.numFloats; ++i)
                line << " " << String (r.floats[i], 7);

            *f.stream << line << "\n";
            wroteSomething = true;
        }

        const auto numDropped = droppedRecords.exchange (0, std::memory_order_relaxed);

        for (auto& f : files)
        {
            if (f.stream != nullptr)
            {
                if (numDropped != 0)
                    *f.stream << "# dropped " << (int) numDropped << " records (queue full)\n";

                if (wroteSomething || numDropped != 0)
                    f.stream->flush();
            }
        }
    }

    std::vector<InstanceFile> files;
};

inline CriticalSection& getWriterLock()
{
    static CriticalSection lock;
    return lock;
}

inline int writerUsers = 0;
inline std::unique_ptr<Writer> writerThread;

/** Call from a plugin constructor, before any logging (it also creates the queue off the audio thread). */
inline void acquire()
{
    const ScopedLock sl (getWriterLock());
    getQueue();

    if (writerUsers++ == 0)
        writerThread = std::make_unique<Writer>();
}

/** Call from a plugin destructor: the last user flushes the queue and stops the thread. */
inline void release()
{
    const ScopedLock sl (getWriterLock());

    if (--writerUsers == 0)
        writerThread.reset();
}

} // namespace fldiag
} // namespace juce

#else

#define JUCE_FL_DIAG_LOG(...)

#endif
