#pragma once
// deko11 measurement instrument (TRIAGE12). Plain declarations only (no
// <switch.h>), so GS/VU/IOP translation units can include it. Implemented in
// src/lib/gs/gs_frontend.cpp. Hot-thread hooks never touch the filesystem:
// their one-shot lines are queued (atv2InstrLog) and written by the entry
// thread with the ~5 s window dump.
#if defined(__SWITCH__)
#include <cstddef>
#include <cstdint>

void atv2InstrLog(const char *line); // queue a line from any thread
uint64_t atv2InstrMs();               // ms since first use (armGetSystemTick)
uint32_t atv2InstrNonzeroBytes(const uint8_t *data, size_t bytes);
void atv2InstrNoteUpload(uint32_t dpsm, uint32_t dbp, const uint8_t *data, uint32_t bytes);
void atv2InstrNoteIpu(bool ok);
void atv2InstrNoteGsQueue(size_t depth);
void atv2InstrNoteBands(uint32_t bands, uint32_t hardwareConcurrency);
void atv2InstrNoteInterpEntry();
void atv2InstrNoteFeState(uint32_t feState);
void atv2InstrNoteVu1Run(uint64_t cycles, uint64_t hostTicks, bool budgetHit);
bool atv2InstrProbeArmed(bool ground, bool terrainTexture);
void atv2InstrWindowDump(uint64_t vsyncTick); // entry thread, once per present
void atv2Vu1PairCounters(uint64_t out[6]);    // vu/ps2_vu1_core.cpp
// deko12 perf toggles/counters (implemented in gs/gs_frontend.cpp).
int atv2PerfIopPace();              // 0 wall, 1 sleep, 2 guest
uint64_t atv2PerfGuestVsync();      // vsync counter published every present
int atv2PerfGsBands();
bool atv2PerfBandPipeline();
bool atv2PerfDebugHistory();
bool atv2PerfCensus();
size_t atv2PerfQueueMax();
void atv2PerfThreadNote(const char *role); // one-shot prio/mask/processor log, no pinning
void atv2InstrNoteVu1Resume();
#endif
