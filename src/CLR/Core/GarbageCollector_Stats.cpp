//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// GC statistics: see nanoCLR_GcStats.h and QCLR docs/internal/agent/tasks/0004-gc-stats-and-policy-api.md.

#include "Core.h"

#include <stdlib.h>
#include <time.h>

#if defined(__QNX__)
#include <sys/trace.h>
#endif

namespace
{

// The pause log: the last c_pauseLogSize non-idle pauses, oldest first from s_pauseLogged - kept. Pause steps can come
// thousands of times a second, so the log covers seconds; the tracked windows' MMU is kept as pauses arrive instead.
struct PauseRecord
{
    uint64_t startNs;
    uint64_t endNs;
    uint64_t pausedBeforeNs; // logged pause time from the last reset to startNs
};

const size_t c_pauseLogSize = 32768;

// Windows whose MMU is tracked over the whole interval (GcStats_Mmu; the [MMU] report).
const CLR_UINT32 c_mmuWindowsMs[] = {1, 2, 5, 10, 20, 50, 100, 200, 500, 1000};
const size_t c_mmuWindows = ARRAYSIZE(c_mmuWindowsMs);

// Window starts and ends only move forward, so each is found from a hint that only moves forward too: a pause's cost is
// constant, reading the log in order (binary searches over it, a cache miss each, cost about a third of the CPU at
// thousands of pauses a second).
struct MmuWindow
{
    uint64_t worstNs;   // most logged pause time in one window evaluated so far
    uint64_t cursor;    // next logged pause (by number) whose window starting with it is not evaluated yet
    uint64_t endHint;   // hint for the start of the window ending with the latest pause
    uint64_t startHint; // hint for the end of the window starting at the cursor
    bool startDone;     // the window at the interval's start was evaluated
    bool incomplete;    // a window needed pauses the log had already overwritten
};

uint64_t NowNs()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

CLR_UINT32 s_depth;      // GC work units in progress (nested ones are part of the outermost)
CLR_UINT32 s_pauseDepth; // GcStatsPauseScopes in progress
uint64_t s_pauseStartNs; // the enclosing pause's first work, or 0 if none has run yet
bool s_pauseIdle;        // the enclosing pause runs while no thread is ready
uint64_t s_counts[3];    // per GcStatsKind
uint64_t s_cyclesCompleted;
uint64_t s_cyclesAborted;
uint64_t s_lastPauseNs;
uint64_t s_maxPauseNs;
uint64_t s_totalPauseNs;
uint64_t s_allocatedBlocks;

PauseRecord s_pauseLog[c_pauseLogSize];
uint64_t s_pauseLogged;               // pauses logged since the last reset (the next goes at % size)
uint64_t s_pausedNs;                  // logged pause time since the last reset
uint64_t s_pauseLogSinceNs = NowNs(); // the last reset, or startup
MmuWindow s_mmu[c_mmuWindows];

bool EnvOn(const char *name)
{
    const char *v = getenv(name);
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}

// NANOCLR_GC_MMU=1 (or the exit report): track the windows' MMU as pauses arrive. Off, a pause only appends to the log:
// the tracking's work per pause tipped the 40 MiB probe, which runs near the edge of aborting cycles, into more aborts.
const bool s_mmuTracking = EnvOn("NANOCLR_GC_MMU") || EnvOn("NANOCLR_GC_MMU_REPORT");

// NANOCLR_GC_TRACE=1 (QNX): each pause's start and end go into the kernel trace as user events, to show next to the
// kernel's scheduling in Momentics System Profiler. Inserting events needs no PROCMGR_AID_TRACE; they are recorded only
// while a logger (tracelogger) runs. Start: trace_logi, code c_traceGcStart. End: trace_logf, code c_traceGcEnd,
// "gc pause <us> us" (" idle" when no thread was ready).
#if defined(__QNX__)
const bool s_gcTrace = EnvOn("NANOCLR_GC_TRACE");
const int c_traceGcStart = 960;
const int c_traceGcEnd = 961;

void TraceStart()
{
    if (s_gcTrace)
    {
        trace_logi(c_traceGcStart, 0, 0);
    }
}

void TraceEnd(uint64_t elapsedNs, bool idle)
{
    if (s_gcTrace)
    {
        trace_logf(c_traceGcEnd, "gc pause %llu us%s", (unsigned long long)(elapsedNs / 1000), idle ? " idle" : "");
    }
}
#else
void TraceStart()
{
}

void TraceEnd(uint64_t, bool)
{
}
#endif

uint64_t s_cycleAllocatedAtStart; // s_allocatedBlocks when the cycle being measured started
uint64_t s_cycleMarkAllocated;    // blocks it allocated up to its final pause
bool s_cycleStarted;              // a cycle started since the last reset (its sweep can be measured)
bool s_cycleMarked;               // and reached its final pause
uint64_t s_cyclesMeasured;
uint64_t s_lastCycleLiveBytes;
uint64_t s_lastCycleAllocatedBytes;
uint64_t s_maxCycleLiveBytes;
uint64_t s_maxCycleAllocatedBytes;

uint64_t PauseLogKept()
{
    return s_pauseLogged < c_pauseLogSize ? s_pauseLogged : c_pauseLogSize;
}

// The pause logged n-th since the reset; n must be kept (s_pauseLogged - kept <= n < s_pauseLogged).
const PauseRecord &LoggedPause(uint64_t n)
{
    return s_pauseLog[n % c_pauseLogSize];
}

// The pause log's interval starts at the last reset or, once older pauses were overwritten, at the oldest kept one.
uint64_t PauseLogStartNs()
{
    return s_pauseLogged > c_pauseLogSize ? LoggedPause(s_pauseLogged - c_pauseLogSize).startNs : s_pauseLogSinceNs;
}

// Logged pause time from the reset to x, given lo, the first kept pause starting at or after x. False if that needs
// overwritten pauses.
bool PausedAt(uint64_t lo, uint64_t x, uint64_t &paused)
{
    const uint64_t first = s_pauseLogged - PauseLogKept();

    if (lo == first)
    {
        // Every kept pause starts at or after x. With nothing overwritten, nothing came before; otherwise only x at the
        // oldest kept pause's start is known (the log's interval starts there).
        paused = first == 0 ? 0 : LoggedPause(first).pausedBeforeNs;
        return first == 0 || (lo < s_pauseLogged && LoggedPause(first).startNs == x);
    }

    const PauseRecord &p = LoggedPause(lo - 1);
    paused = p.pausedBeforeNs + ((x < p.endNs ? x : p.endNs) - p.startNs);
    return true;
}

bool PausedBefore(uint64_t x, uint64_t &paused)
{
    // The first kept pause starting at or after x.
    uint64_t lo = s_pauseLogged - PauseLogKept(), hi = s_pauseLogged;
    while (lo < hi)
    {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (LoggedPause(mid).startNs < x)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }

    return PausedAt(lo, x, paused);
}

// PausedBefore for an x no smaller than at the hint's last use: hint is the first pause starting at or after x.
bool PausedBeforeFrom(uint64_t x, uint64_t &hint, uint64_t &paused)
{
    const uint64_t first = s_pauseLogged - PauseLogKept();
    hint = hint < first ? first : hint;

    while (hint < s_pauseLogged && LoggedPause(hint).startNs < x)
    {
        hint++;
    }

    return PausedAt(hint, x, paused);
}

void Consider(MmuWindow &m, bool known, uint64_t paused)
{
    if (!known)
    {
        m.incomplete = true;
        return;
    }

    m.worstNs = paused > m.worstNs ? paused : m.worstNs;
}

void EvaluateWindow(MmuWindow &m, uint64_t a, uint64_t b)
{
    uint64_t before, until;
    const bool known = PausedBefore(a, before) && PausedBefore(b, until);
    Consider(m, known, known ? until - before : 0);
}

// The windows whose pauses are all known by time `known`: paused time in a window is piecewise linear in its start, so
// its maximum is at a window that starts with a pause, ends with one, or touches an end of the interval.
void AdvanceWindow(MmuWindow &m, uint64_t w, uint64_t known)
{
    const uint64_t t0 = s_pauseLogSinceNs;

    if (!m.startDone && known >= t0 + w)
    {
        EvaluateWindow(m, t0, t0 + w);
        m.startDone = true;
    }

    const uint64_t first = s_pauseLogged - PauseLogKept();
    if (m.cursor < first)
    {
        m.cursor = first;
        m.incomplete = true;
    }

    for (; m.cursor < s_pauseLogged; m.cursor++)
    {
        const PauseRecord &p = LoggedPause(m.cursor);
        if (p.startNs + w > known)
        {
            break;
        }

        // Paused time before the window is the pause's own record.
        uint64_t until;
        const bool ok = PausedBeforeFrom(p.startNs + w, m.startHint, until);
        Consider(m, ok, until - p.pausedBeforeNs);
    }
}

void RecordPause(uint64_t start, uint64_t end, bool idle)
{
    const uint64_t elapsed = end - start;

    s_lastPauseNs = elapsed;
    s_totalPauseNs += elapsed;

    if (elapsed > s_maxPauseNs)
    {
        s_maxPauseNs = elapsed;
    }

    TraceEnd(elapsed, idle);

    if (idle)
    {
        return;
    }

    s_pauseLog[s_pauseLogged % c_pauseLogSize] = {start, end, s_pausedNs};
    s_pauseLogged++;
    s_pausedNs += elapsed;

    for (size_t i = 0; s_mmuTracking && i < c_mmuWindows; i++)
    {
        const uint64_t w = (uint64_t)c_mmuWindowsMs[i] * 1000000;

        // The window ending with this pause (everything logged is before its end), then those starting with a pause
        // that are complete by its end.
        if (end >= s_pauseLogSinceNs + w)
        {
            uint64_t before;
            const bool ok = PausedBeforeFrom(end - w, s_mmu[i].endHint, before);
            Consider(s_mmu[i], ok, s_pausedNs - before);
        }

        AdvanceWindow(s_mmu[i], w, end);
    }
}

// The most logged pause time in a window of w inside [t0, t1], the log's interval, for a window that is not tracked.
// Both candidate sequences (windows starting with a pause, windows ending with one, each clamped into the interval)
// only move forward, so each pass reads the log once.
uint64_t WorstFromLog(uint64_t w, uint64_t t0, uint64_t t1)
{
    const uint64_t last = t1 - w; // the latest window start
    MmuWindow m = {};
    uint64_t startHint = 0, endHint = 0;

    auto consider = [&](uint64_t t, uint64_t &atStart, uint64_t &atEnd) {
        t = t < t0 ? t0 : (t > last ? last : t);
        uint64_t before, until;
        const bool known = PausedBeforeFrom(t, atStart, before) && PausedBeforeFrom(t + w, atEnd, until);
        Consider(m, known, known ? until - before : 0);
    };

    for (uint64_t n = s_pauseLogged - PauseLogKept(); n < s_pauseLogged; n++)
    {
        consider(LoggedPause(n).startNs, startHint, endHint);
    }

    startHint = endHint = 0;
    for (uint64_t n = s_pauseLogged - PauseLogKept(); n < s_pauseLogged; n++)
    {
        const uint64_t end = LoggedPause(n).endNs;
        consider(end > w ? end - w : 0, startHint, endHint);
    }

    startHint = endHint = 0;
    consider(t0, startHint, endHint);
    startHint = endHint = 0;
    consider(last, startHint, endHint);

    return m.worstNs;
}

// Work is starting: an enclosing pause scope's span starts here unless earlier work started it.
void NoteWorkStart(uint64_t now)
{
    if (s_pauseDepth != 0 && s_pauseStartNs == 0)
    {
        s_pauseStartNs = now;
        TraceStart();
    }
}

} // namespace

GcStatsScope::GcStatsScope(GcStatsKind kind) : m_startNs(0), m_kind(kind), m_outer(s_depth++ == 0)
{
    if (m_outer)
    {
        m_startNs = NowNs();
        NoteWorkStart(m_startNs);

        // A unit outside any pause scope is its own pause.
        if (s_pauseDepth == 0)
        {
            TraceStart();
        }
    }
}

GcStatsScope::~GcStatsScope()
{
    s_depth--;

    if (!m_outer)
    {
        return;
    }

    s_counts[(int)m_kind]++;

    // Inside a pause scope, the scope records the whole span instead.
    if (s_pauseDepth == 0)
    {
        RecordPause(m_startNs, NowNs(), false);
    }
}

GcStatsPauseScope::GcStatsPauseScope(bool idle) : m_outer(s_pauseDepth++ == 0)
{
    if (m_outer)
    {
        s_pauseStartNs = 0;
        s_pauseIdle = idle;
    }
}

GcStatsPauseScope::~GcStatsPauseScope()
{
    s_pauseDepth--;

    if (m_outer && s_pauseStartNs != 0)
    {
        RecordPause(s_pauseStartNs, NowNs(), s_pauseIdle);
        s_pauseStartNs = 0;
    }
}

void GcStats_Get(CLR_INT64 *values, CLR_UINT32 count)
{
    const CLR_RT_GarbageCollector &gc = g_CLR_RT_GarbageCollector;
    const CLR_INT64 all[GcStatsIndex_Count] = {
        (CLR_INT64)s_counts[(int)GcStatsKind::Collection],
        (CLR_INT64)s_counts[(int)GcStatsKind::Compaction],
        (CLR_INT64)s_counts[(int)GcStatsKind::IncrementalStep],
        (CLR_INT64)s_cyclesCompleted,
        (CLR_INT64)s_cyclesAborted,
        (CLR_INT64)GcStats_WorkUnits(),
        (CLR_INT64)(s_lastPauseNs / 1000),
        (CLR_INT64)(s_maxPauseNs / 1000),
        (CLR_INT64)(s_totalPauseNs / 1000),
        (CLR_INT64)gc.m_totalBytes,
        (CLR_INT64)gc.m_freeBytes,
        (CLR_INT64)(s_allocatedBlocks * sizeof(CLR_RT_HeapBlock)),
        (CLR_INT64)s_cyclesMeasured,
        (CLR_INT64)s_lastCycleLiveBytes,
        (CLR_INT64)s_lastCycleAllocatedBytes,
        (CLR_INT64)s_maxCycleLiveBytes,
        (CLR_INT64)s_maxCycleAllocatedBytes,
        (CLR_INT64)((NowNs() - PauseLogStartNs()) / 1000),
        (CLR_INT64)PauseLogKept(),
        (CLR_INT64)(s_pauseLogged - PauseLogKept()),
    };

    for (CLR_UINT32 i = 0; i < count && i < GcStatsIndex_Count; i++)
    {
        values[i] = all[i];
    }
}

void GcStats_ResetPauses()
{
    s_lastPauseNs = 0;
    s_maxPauseNs = 0;
    s_totalPauseNs = 0;

    s_pauseLogged = 0;
    s_pausedNs = 0;
    s_pauseLogSinceNs = NowNs();
    for (MmuWindow &m : s_mmu)
    {
        m = {};
    }

    // A cycle already running is not measured: part of its allocation came before the reset.
    s_cycleStarted = false;
    s_cycleMarked = false;
    s_cyclesMeasured = 0;
    s_lastCycleLiveBytes = 0;
    s_lastCycleAllocatedBytes = 0;
    s_maxCycleLiveBytes = 0;
    s_maxCycleAllocatedBytes = 0;
}

CLR_UINT32 GcStats_Mmu(uint64_t windowNs, uint64_t &spanNs, bool &whole)
{
    const uint64_t now = NowNs();
    whole = false;

    for (size_t i = 0; s_mmuTracking && i < c_mmuWindows; i++)
    {
        const uint64_t w = (uint64_t)c_mmuWindowsMs[i] * 1000000;
        if (w != windowNs)
        {
            continue;
        }

        spanNs = now - s_pauseLogSinceNs;
        if (spanNs < w)
        {
            // The interval is shorter than the window: one window, all of it.
            whole = true;
            return spanNs == 0 ? 1000000 : (CLR_UINT32)((spanNs - s_pausedNs) * 1000000 / spanNs);
        }

        // Everything up to now is known: the windows not evaluated yet, then the one ending now.
        MmuWindow &m = s_mmu[i];
        AdvanceWindow(m, w, now);
        EvaluateWindow(m, now - w, now);

        whole = !m.incomplete;
        const uint64_t worst = m.worstNs < w ? m.worstNs : w;
        return (CLR_UINT32)((w - worst) * 1000000 / w);
    }

    // Any other window: from the kept pauses, over the log's interval.
    const uint64_t t0 = PauseLogStartNs();
    spanNs = now > t0 ? now - t0 : 0;
    if (spanNs == 0 || windowNs == 0)
    {
        return 1000000;
    }

    const uint64_t w = windowNs < spanNs ? windowNs : spanNs;
    const uint64_t worst = WorstFromLog(w, t0, now);
    whole = s_pauseLogged <= c_pauseLogSize;

    return (CLR_UINT32)((w - (worst < w ? worst : w)) * 1000000 / w);
}

void GcStats_Report()
{
    if (!EnvOn("NANOCLR_GC_MMU_REPORT"))
    {
        return;
    }

    for (CLR_UINT32 ms : c_mmuWindowsMs)
    {
        uint64_t span;
        bool whole;
        const CLR_UINT32 ppm = GcStats_Mmu((uint64_t)ms * 1000000, span, whole);
        CLR_Debug::Printf(
            "[MMU] window_ms=%u mmu_ppm=%u span_ms=%llu whole=%d pauses=%llu\r\n",
            (unsigned)ms,
            (unsigned)ppm,
            (unsigned long long)(span / 1000000),
            whole ? 1 : 0,
            (unsigned long long)s_pauseLogged);
    }

    // Robertz & Henriksson's bound, with the largest live set and per-cycle allocation seen.
    const uint64_t heap = g_CLR_RT_GarbageCollector.m_totalBytes;
    const uint64_t bound = heap > s_maxCycleLiveBytes ? (heap - s_maxCycleLiveBytes) / 2 : 0;
    CLR_Debug::Printf(
        "[GCF] cycles=%llu heap=%llu max_live=%llu max_alloc=%llu bound=%llu recommended_heap=%llu feasible=%d\r\n",
        (unsigned long long)s_cyclesMeasured,
        (unsigned long long)heap,
        (unsigned long long)s_maxCycleLiveBytes,
        (unsigned long long)s_maxCycleAllocatedBytes,
        (unsigned long long)bound,
        (unsigned long long)(s_maxCycleLiveBytes + 2 * s_maxCycleAllocatedBytes),
        s_cyclesMeasured != 0 && s_maxCycleAllocatedBytes <= bound ? 1 : 0);
}

void GcStats_OnCycleStarted()
{
    s_cycleAllocatedAtStart = s_allocatedBlocks;
    s_cycleStarted = true;
    s_cycleMarked = false;
}

void GcStats_OnCycleSwept(CLR_UINT32 usedBytes, CLR_UINT32 reusedBytes)
{
    if (!s_cycleStarted || !s_cycleMarked)
    {
        return;
    }

    s_cycleStarted = false;
    s_cycleMarked = false;

    // Everything the cycle allocated, its sweep included, survives the cycle (allocated black, or into swept memory):
    // the rest of what is in use is the live set at the snapshot plus floating garbage, an overestimate of the live
    // memory the bound needs.
    const uint64_t sinceStart = (s_allocatedBlocks - s_cycleAllocatedAtStart) * sizeof(CLR_RT_HeapBlock);
    const uint64_t live = usedBytes > sinceStart ? usedBytes - sinceStart : 0;

    // What the bound limits is allocation from memory free when the cycle started: everything while it marks, plus the
    // sweep-time allocation from unswept clusters. Sweep-time allocation from swept clusters is left out as reclaimed
    // memory, an estimate that can come out low: a swept cluster's rebuilt free list also holds runs that were free
    // before the cycle (QCLR task 0016, W2b).
    const uint64_t marking = s_cycleMarkAllocated * sizeof(CLR_RT_HeapBlock);
    const uint64_t sweeping = sinceStart - marking;
    const uint64_t allocated = marking + (sweeping > reusedBytes ? sweeping - reusedBytes : 0);

    s_cyclesMeasured++;
    s_lastCycleLiveBytes = live;
    s_lastCycleAllocatedBytes = allocated;
    s_maxCycleLiveBytes = live > s_maxCycleLiveBytes ? live : s_maxCycleLiveBytes;
    s_maxCycleAllocatedBytes = allocated > s_maxCycleAllocatedBytes ? allocated : s_maxCycleAllocatedBytes;
}

uint64_t GcStats_WorkUnits()
{
    return s_counts[0] + s_counts[1] + s_counts[2];
}

uint64_t GcStats_AllocatedBlocks()
{
    return s_allocatedBlocks;
}

void GcStats_OnExtracted(CLR_UINT32 length)
{
    s_allocatedBlocks += length;
}

void GcStats_OnCycleCompleted()
{
    s_cyclesCompleted++;

    // The final pause: the marking's allocation is what the bound limits. The sweep frees cluster by cluster, and
    // allocation while it runs reuses what it freed.
    if (s_cycleStarted)
    {
        s_cycleMarkAllocated = s_allocatedBlocks - s_cycleAllocatedAtStart;
        s_cycleMarked = true;
    }
}

void GcStats_OnCycleAborted()
{
    s_cyclesAborted++;
    s_cycleStarted = false;
    s_cycleMarked = false;

    // Inside a unit, the abort is part of that unit's time.
    if (s_depth == 0)
    {
        NoteWorkStart(NowNs());
    }
}
