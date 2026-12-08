//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// GC statistics. Every outermost GC work unit (collection, compaction, incremental step) is counted by kind. A pause is
// the time a thread waits for GC work at one point: the span of the units run at one quantum boundary, idle share,
// allocation hook or profile change (NANOCLR_GC_STATS_PAUSE), or a unit run anywhere else. Blocks handed out by the
// allocator are counted. Compiled in only when NANOCLR_GC_NOGC_REGION is defined (targets/posix:
// NANO_POSIX_GC_NOGC_REGION), for QClr.Device's GcPolicy; otherwise the macros expand to nothing. Design: QCLR
// docs/internal/agent/tasks/0004-gc-stats-and-policy-api.md.

#ifndef NANOCLR_GCSTATS_H
#define NANOCLR_GCSTATS_H

#if defined(NANOCLR_GC_NOGC_REGION)

#include <stdint.h>

enum class GcStatsKind
{
    Collection,      // PerformGarbageCollection, including an incremental cycle's final pause
    Compaction,      // PerformHeapCompaction
    IncrementalStep, // initial pause, mark slice, pace step that scanned, sweep step, finished or on-demand sweep
};

// Indexes into GcStats_Get's array; QClr.Device's GcPolicy reads them in this order.
enum GcStatsIndex
{
    GcStatsIndex_Collections,
    GcStatsIndex_Compactions,
    GcStatsIndex_IncrementalSteps,
    GcStatsIndex_CyclesCompleted,
    GcStatsIndex_CyclesAborted,
    GcStatsIndex_WorkUnits,
    GcStatsIndex_LastPauseMicroseconds,
    GcStatsIndex_MaxPauseMicroseconds,
    GcStatsIndex_TotalPauseMicroseconds,
    GcStatsIndex_HeapBytes,
    GcStatsIndex_FreeBytes,
    GcStatsIndex_AllocatedBytes,
    GcStatsIndex_CyclesMeasured,          // incremental cycles swept since the last reset: the feasibility sample
    GcStatsIndex_LastCycleLiveBytes,      // in use after the sweep, less what the cycle allocated (sweep included)
    GcStatsIndex_LastCycleAllocatedBytes, // allocated while marking, plus sweep-time allocation from unswept clusters
    GcStatsIndex_MaxCycleLiveBytes,
    GcStatsIndex_MaxCycleAllocatedBytes,
    GcStatsIndex_PauseLogMicroseconds, // time the pause log covers (the MMU's interval)
    GcStatsIndex_PauseLogPauses,       // pauses kept in it
    GcStatsIndex_PauseLogDropped,      // pauses overwritten since the last reset
    GcStatsIndex_Count
};

// One GC work unit: counted if outermost; timed as a pause too unless a GcStatsPauseScope encloses it.
class GcStatsScope
{
  public:
    explicit GcStatsScope(GcStatsKind kind);
    ~GcStatsScope();

  private:
    uint64_t m_startNs;
    GcStatsKind m_kind;
    bool m_outer;
};

// A point where a thread waits for whatever GC work runs there: one pause, from the first unit's start to the scope's
// end, recorded only if work ran. Cheap when none does (no clock read). An idle pause (work run while no thread was
// ready) counts in the pause totals but not in the pause log, so it lowers no mutator utilization.
class GcStatsPauseScope
{
  public:
    explicit GcStatsPauseScope(bool idle = false);
    ~GcStatsPauseScope();

  private:
    bool m_outer;
};

// Fills values[0..count) in GcStatsIndex order (count is clamped to GcStatsIndex_Count).
void GcStats_Get(CLR_INT64 *values, CLR_UINT32 count);
// Last, max and total pause back to 0; the pause log and the cycle maxima start again.
void GcStats_ResetPauses();
// Minimum mutator utilization (Cheng & Blelloch): the least fraction of any window of windowNs not spent in a logged
// pause, in parts per million. With NANOCLR_GC_MMU=1 (or NANOCLR_GC_MMU_REPORT=1), windows of 1, 2, 5, 10, 20, 50, 100,
// 200, 500 and 1,000 ms are tracked as pauses arrive, over the whole interval since the last reset; any other window,
// or any window without tracking, is computed from the pauses still in the log, over the log's interval. A window
// longer than the interval is cut to it. spanNs gets the interval's length; whole is true when no pause the result
// needed had been overwritten.
CLR_UINT32 GcStats_Mmu(uint64_t windowNs, uint64_t &spanNs, bool &whole);
// NANOCLR_GC_MMU_REPORT=1: prints "[MMU]" lines for windows of 1 ms to 1 s and a "[GCF]" feasibility line.
void GcStats_Report();
uint64_t GcStats_WorkUnits();
// Blocks handed out by the allocator since startup.
uint64_t GcStats_AllocatedBlocks();
void GcStats_OnExtracted(CLR_UINT32 length);
void GcStats_OnCycleCompleted();
// An incremental cycle is being discarded: counted, and its bitmap clearing is part of an enclosing pause.
void GcStats_OnCycleAborted();
// Feasibility (Robertz & Henriksson, LCTES 2003, Theorem 1: a cycle may allocate at most (heap - live) / 2): a cycle
// starts, and its sweep ended with usedBytes in use, reusedBytes of its allocation during the sweep taken from clusters
// already swept. Its final pause is GcStats_OnCycleCompleted.
void GcStats_OnCycleStarted();
void GcStats_OnCycleSwept(CLR_UINT32 usedBytes, CLR_UINT32 reusedBytes);

#define NANOCLR_GC_STATS_SCOPE(kind)                  GcStatsScope gcStatsScope_(GcStatsKind::kind);
#define NANOCLR_GC_STATS_PAUSE()                      GcStatsPauseScope gcStatsPause_;
#define NANOCLR_GC_STATS_IDLE_PAUSE()                 GcStatsPauseScope gcStatsPause_(true);
#define NANOCLR_GC_STATS_ON_EXTRACTED(length)         GcStats_OnExtracted(length);
#define NANOCLR_GC_STATS_ON_CYCLE_COMPLETED()         GcStats_OnCycleCompleted();
#define NANOCLR_GC_STATS_ON_CYCLE_ABORTED()           GcStats_OnCycleAborted();
#define NANOCLR_GC_STATS_ON_CYCLE_STARTED()           GcStats_OnCycleStarted();
#define NANOCLR_GC_STATS_ON_CYCLE_SWEPT(used, reused) GcStats_OnCycleSwept(used, reused);
#define NANOCLR_GC_STATS_RESET()                      GcStats_ResetPauses();
#define NANOCLR_GC_STATS_REPORT()                     GcStats_Report();

#else

#define NANOCLR_GC_STATS_SCOPE(kind)
#define NANOCLR_GC_STATS_PAUSE()
#define NANOCLR_GC_STATS_IDLE_PAUSE()
#define NANOCLR_GC_STATS_ON_EXTRACTED(length)
#define NANOCLR_GC_STATS_ON_CYCLE_COMPLETED()
#define NANOCLR_GC_STATS_ON_CYCLE_ABORTED()
#define NANOCLR_GC_STATS_ON_CYCLE_STARTED()
#define NANOCLR_GC_STATS_ON_CYCLE_SWEPT(used, reused)
#define NANOCLR_GC_STATS_RESET()
#define NANOCLR_GC_STATS_REPORT()

#endif // NANOCLR_GC_NOGC_REGION

#endif // NANOCLR_GCSTATS_H
