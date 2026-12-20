// PERFDIAG diag6 (diagnostic-only, remove after measurement):
// coarse bucket timing of the Saturn core main thread, to break down
// the ~20ms/frame VF2 cost by component (SH2 / SCSP / VDP1 / VDP2 /
// CDB / SCU / ...). Buckets are accumulated in cntvct ticks (arm64)
// or nanoseconds (fallback). Nested scopes exclude child time, so
// direct calls (e.g. VDP2::Update from a register write inside an
// SH2 step) are attributed to the component, not to SH2.
#ifndef __MDFN_SS_PERFDIAG6_H
#define __MDFN_SS_PERFDIAG6_H

#include <cstdint>
#include <atomic>
#if !defined(__aarch64__)
#include <ctime>
#endif

namespace MDFN_IEN_SS
{
namespace PerfDiag6
{
 enum Bucket : unsigned
 {
  B_SH2 = 0,   // both SH-2s + bus/memory handlers (residual of CPU segments)
  B_SCSP,      // SOUND_Update: 68k + SCSP DSP/slots
  B_VDP1,      // VDP1::Update (command drawing)
  B_VDP2EV,    // VDP2::Update excluding VDP2WAIT
  B_VDP2WAIT,  // main thread blocked on VDP2 render queue / EndFrame wait
  B_CDB,       // CDB_Update
  B_SCU,       // SCU DMA + DSP updates
  B_SMPC,      // SMPC_Update
  B_SHDMA,     // SH-2 DMA event handlers
  B_CART,      // cartridge event handler
  B_MIDSYNC,   // MidSync (audio flush + framework mid-sync callback)
  B_SNDFLUSH,  // SOUND_FlushOutput (resampling), excluding MIDSYNC nesting
  B_TOTAL,     // whole Emulate() call
  B_OTHER,     // TOTAL - SH2 - component buckets (frame overhead)
  B_VDP2REND,  // VDP2 render thread busy time (parallel, not in TOTAL)
  B_SCSPWAIT,  // PERFDIAG diag7: main thread blocked waiting for SCSP worker
  B_SCSPWORK,  // PERFDIAG diag7: SCSP worker busy time (parallel, not in TOTAL)
  B_SH2WAIT,   // PERFDIAG diag8: main thread blocked waiting for slave SH2 worker
  B_SH2WORK,   // PERFDIAG diag8: slave SH2 worker busy time (parallel, not in TOTAL)
  B_COUNT
 };

 // Defined in ss.cpp (single TU) so the module TU in Main.cc and the
 // core TUs share one set of accumulators.
 extern uint64_t acc[B_COUNT];
 extern uint64_t cnt[B_COUNT];
 extern uint64_t stepsM; // master SH-2 instructions (RunLoop count)
 extern uint64_t stepsS; // slave SH-2 instructions (non-icache path only)
 extern std::atomic<uint64_t> accRend;
 extern std::atomic<uint64_t> accScspWork; // PERFDIAG diag7
 extern std::atomic<uint64_t> accSh2Work; // PERFDIAG diag8
 extern std::atomic<uint64_t> stepsSAtomic; // PERFDIAG diag8: slave steps from worker

 inline uint64_t nowTicks()
 {
#if defined(__aarch64__)
  uint64_t v;
  asm volatile("mrs %0, cntvct_el0" : "=r"(v));
  return v;
#else
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
#endif
 }

 inline double tickFreq()
 {
#if defined(__aarch64__)
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f ? double(f) : 19200000.0;
#else
  return 1e9;
#endif
 }

 // Main-thread nested scope with child-time exclusion.
 struct Scope
 {
  Bucket b;
  uint64_t start;
  uint64_t child = 0;
  Scope* parent;
  static thread_local Scope* top;
  explicit Scope(Bucket bucket) : b(bucket), start(nowTicks()), parent(top) { top = this; }
  ~Scope()
  {
   uint64_t elapsed = nowTicks() - start;
   acc[b] += elapsed - child;
   cnt[b]++;
   top = parent;
   if(parent)
    parent->child += elapsed;
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
 };

 // VDP2 render thread busy-time scope.
 struct RendScope
 {
  uint64_t start = nowTicks();
  ~RendScope() { accRend.fetch_add(nowTicks() - start, std::memory_order_relaxed); }
 };

 inline uint64_t bucketSum()
 {
  uint64_t s = 0;
  for(unsigned i = B_SCSP; i <= B_SNDFLUSH; i++)
   s += acc[i];
  s += acc[B_SCSPWAIT]; // PERFDIAG diag7 (main-thread wait; B_SCSPWORK is parallel)
  s += acc[B_SH2WAIT]; // PERFDIAG diag8 (main-thread wait; B_SH2WORK is parallel)
  return s;
 }

 struct Snapshot
 {
  uint64_t acc[B_COUNT];
  uint64_t cnt[B_COUNT];
  uint64_t stepsM;
  uint64_t stepsS;
  double freq;
 };

 Snapshot snapshot();
}
}

#endif
