#pragma once
// ATV2 BOOT1 triage diagnostics (Switch only).
//
// BOOT1 (Dec 8, 2026) proved that on this target std::cerr never reaches
// sdmc:/switch/atv2/atv2.log: switch_main freopens stdout and stderr to the
// same path, and only the stdout lines landed in the file (the two
// std::cout lines; every stderr [host] line was lost).
//
// TRIAGE2 (Dec 8, 2026): the first diag build's helpers did their own
// per-line fopen of the log path instead -- and produced ZERO lines on
// BOOT 2 ARM 1. Root cause: Horizon FS refuses to open a file that is
// already open for writing (FS result 0xE02, "file already opened"), and
// switch_main holds atv2.log open through stdout's freopen for the whole
// process life, so every helper fopen returned NULL and was silently
// swallowed. The helpers therefore wrote through the freopen'd stdout
// itself, flushed per line: a stage marker in the log was proof the stage
// was reached, and a missing marker localised a fatal to the stage that
// never completed.
//
// TRIAGE8 (Dec 9, 2026): that channel is now the hazard itself.
// TRIAGE4/5/7/8 proved the class -- once EE-thread stdio stream traffic
// has begun, the process's devoptab dispatch state is unreliable and
// the next FILE-handle op on ANY thread can fault on the null
// devoptab_list[3] slot. The drain was the victim twice running:
// deko5 died in _lseek_r (+0x30) printing the EE-queued "overlays:
// install begin", deko6 in _write_r (+0x20) printing "overlays: first
// find-disc call, installing" -- while the EE thread sat inside the
// (already raw-FS) install read, executing no stdio at all. The log
// channel therefore leaves newlib entirely: atv2HostLog and the drain
// write through the raw libnx FS service (atv2hostlog in
// atv2_hostfile.h -- one process-lifetime FsFile, positional append
// at a tracked offset, flushed per batch). switch_main no longer
// freopens stdout/stderr onto the log (which also removes the
// TRIAGE2 conflict: the file now has exactly one opener). The EE
// thread still only queues (TRIAGE5); it never touches the channel.
//
// Config gates live in sdmc:/switch/atv2/atv2.ini (plain key=value lines,
// '#' comments, absent file = defaults) so later boots can bisect without
// a rebuild:
//   sdl_renderer=accel|software|off|deko   (default accel; deko = deko3d presenter, DEKO build)
//   entry_stack_mb=<int 8..256>       (default 64)
//   ee_stack_mb=<int 8..256>          (default 64)
//   audio=on|off                      (default on)

#if defined(__SWITCH__)

#include "atv2_hostfile.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct Atv2DiagConfig
{
    int sdlRenderer = 0; // 0=accel, 1=software, 2=off, 3=deko (deko3d presenter)
    int entryStackMb = 64;
    int eeStackMb = 64;
    int audio = 1; // 1=on, 0=off
    // deko12 perf toggles; every default reproduces deko11 behaviour.
    int iopPace = 0;          // 0=wall (deko11 spin), 1=sleep, 2=guest
    int gsDebugHistory = 1;   // 1=on (deko11), 0=off
    int gsBands = 1;          // 1..3 (deko11 effective 1: hardware_concurrency=0)
    int gsBandPipeline = 1;   // 1=on (upstream default), 0=off
    int gsQueueMax = 16384;   // 1024..16384
    int instrCensus = 1;      // 1=on (deko11 upload census + pixel probe), 0=off
    int correctnessInstr = 1; // 1=on (capped MC op log + audio counters), 0=off
};

inline Atv2DiagConfig g_atv2DiagConfig{};

// TRIAGE5: the EE pthread must never execute a newlib stdio handle op.
// TRIAGE4 proved _close_r faults on that thread (devoptab_list[3] is
// null); the DEKO3 arm proved _write_r faults the same way -- the dying
// call was this function's fprintf+fflush of the 43-byte
// "overlays: first find-disc call, installing" marker from inside
// findDiscFile33f510. So on the EE thread the log line is QUEUED and the
// entry thread prints it. The EE thread marks itself with
// atv2MarkEeThread() before its first marker; the entry thread drains
// the queue from the present loop and implicitly before every line it
// prints itself. TRIAGE8: the printing side no longer uses stdio
// either -- the drain was the class's victim in deko5 (_lseek_r) and
// deko6 (_write_r); the queue now drains onto the raw-FS channel
// (atv2hostlog), so no stdio print carries EE lines at all.
inline thread_local bool g_atv2OnEeThread = false;

inline void atv2MarkEeThread()
{
    g_atv2OnEeThread = true;
}

struct Atv2LogQueue
{
    std::mutex mutex;
    std::vector<std::string> lines;
};

inline Atv2LogQueue &atv2LogQueue()
{
    static Atv2LogQueue queue;
    return queue;
}

inline void atv2HostLogDrain()
{
    if (g_atv2OnEeThread)
        return;
    std::vector<std::string> pending;
    {
        std::lock_guard<std::mutex> lock(atv2LogQueue().mutex);
        pending.swap(atv2LogQueue().lines);
    }
    if (pending.empty())
        return;
    // TRIAGE8: the whole batch goes to the raw-FS log channel in one
    // positional write + flush (atv2hostlog). No stdio: the stdio
    // version of this drain died in _lseek_r (deko5) and _write_r
    // (deko6) printing exactly these queued EE lines.
    std::string batch;
    for (const std::string &line : pending)
    {
        batch += line;
        batch += '\n';
    }
    atv2hostlog::writeText(batch);
}

inline void atv2HostLog(const std::string &line)
{
    // Single logging path: the raw-FS channel (atv2hostlog in
    // atv2_hostfile.h; see the TRIAGE8 note at the top of this
    // header). Do NOT reintroduce stdio or a private fopen of the
    // log path here.
    // TRIAGE5: on the EE thread, queue instead of touching the
    // channel; the entry thread drains.
    if (g_atv2OnEeThread)
    {
        std::lock_guard<std::mutex> lock(atv2LogQueue().mutex);
        atv2LogQueue().lines.push_back(line);
        return;
    }
    atv2HostLogDrain();
    atv2hostlog::writeText(line + "\n");
}

// deko11 (TRIAGE12): queue a line from any thread without touching the
// channel; the next atv2HostLog on a non-EE thread (the entry thread's present
// lines and window dump) writes it. For one-shots on GS/VU/IOP threads.
inline void atv2HostLogDeferred(const std::string &line)
{
    std::lock_guard<std::mutex> lock(atv2LogQueue().mutex);
    atv2LogQueue().lines.push_back(line);
}

inline void atv2Stage(const char *name)
{
    static int s_stageCounter = 0;
    char buf[256];
    std::snprintf(buf, sizeof(buf), "[host] stage %d: %s", ++s_stageCounter, name);
    atv2HostLog(buf);
    if (!g_atv2OnEeThread)
        std::fprintf(stderr, "%s\n", buf);
}

inline void atv2DiagLoadConfig()
{
    FILE *f = std::fopen("/switch/atv2/atv2.ini", "r");
    if (!f)
        return;
    char line[256];
    while (std::fgets(line, sizeof(line), f))
    {
        char *hash = std::strchr(line, '#');
        if (hash)
            *hash = '\0';
        char *eq = std::strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        while (*key == ' ' || *key == '\t')
            ++key;
        char *kend = key + std::strlen(key);
        while (kend > key && (kend[-1] == ' ' || kend[-1] == '\t' || kend[-1] == '\r' || kend[-1] == '\n'))
            *--kend = '\0';
        while (*val == ' ' || *val == '\t')
            ++val;
        char *vend = val + std::strlen(val);
        while (vend > val && (vend[-1] == ' ' || vend[-1] == '\t' || vend[-1] == '\r' || vend[-1] == '\n'))
            *--vend = '\0';
        if (std::strcmp(key, "sdl_renderer") == 0)
        {
            if (std::strcmp(val, "software") == 0)
                g_atv2DiagConfig.sdlRenderer = 1;
            else if (std::strcmp(val, "off") == 0)
                g_atv2DiagConfig.sdlRenderer = 2;
            else if (std::strcmp(val, "deko") == 0)
                g_atv2DiagConfig.sdlRenderer = 3;
            else
                g_atv2DiagConfig.sdlRenderer = 0;
        }
        else if (std::strcmp(key, "entry_stack_mb") == 0)
        {
            const int v = std::atoi(val);
            if (v >= 8 && v <= 256)
                g_atv2DiagConfig.entryStackMb = v;
        }
        else if (std::strcmp(key, "ee_stack_mb") == 0)
        {
            const int v = std::atoi(val);
            if (v >= 8 && v <= 256)
                g_atv2DiagConfig.eeStackMb = v;
        }
        else if (std::strcmp(key, "audio") == 0)
        {
            g_atv2DiagConfig.audio = (std::strcmp(val, "off") == 0) ? 0 : 1;
        }
        else if (std::strcmp(key, "iop_pace") == 0)
            g_atv2DiagConfig.iopPace = std::strcmp(val, "sleep") == 0 ? 1 : (std::strcmp(val, "guest") == 0 ? 2 : 0);
        else if (std::strcmp(key, "gs_debug_history") == 0)
            g_atv2DiagConfig.gsDebugHistory = std::strcmp(val, "off") == 0 ? 0 : 1;
        else if (std::strcmp(key, "gs_bands") == 0)
        {
            const int v = std::atoi(val);
            if (v >= 1 && v <= 3)
                g_atv2DiagConfig.gsBands = v;
        }
        else if (std::strcmp(key, "gs_band_pipeline") == 0)
            g_atv2DiagConfig.gsBandPipeline = std::strcmp(val, "off") == 0 ? 0 : 1;
        else if (std::strcmp(key, "gs_queue_max") == 0)
        {
            const int v = std::atoi(val);
            if (v >= 1024 && v <= 16384)
                g_atv2DiagConfig.gsQueueMax = v;
        }
        else if (std::strcmp(key, "instr_census") == 0)
            g_atv2DiagConfig.instrCensus = std::strcmp(val, "off") == 0 ? 0 : 1;
        else if (std::strcmp(key, "correctness_instr") == 0)
            g_atv2DiagConfig.correctnessInstr = std::strcmp(val, "off") == 0 ? 0 : 1;
        // Unknown keys are ignored (safe).
    }
    std::fclose(f);
}

inline void atv2DiagDumpConfig()
{
    const char *renderer = g_atv2DiagConfig.sdlRenderer == 1 ? "software"
                           : (g_atv2DiagConfig.sdlRenderer == 2 ? "off"
                              : (g_atv2DiagConfig.sdlRenderer == 3 ? "deko" : "accel"));
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "[host] config: sdl_renderer=%s entry_stack_mb=%d ee_stack_mb=%d audio=%s "
                  "deko12 iop_pace=%s gs_debug_history=%s gs_bands=%d gs_band_pipeline=%s gs_queue_max=%d instr_census=%s correctness_instr=%s",
                  renderer, g_atv2DiagConfig.entryStackMb, g_atv2DiagConfig.eeStackMb,
                  g_atv2DiagConfig.audio ? "on" : "off",
                  g_atv2DiagConfig.iopPace == 1 ? "sleep" : (g_atv2DiagConfig.iopPace == 2 ? "guest" : "wall"),
                  g_atv2DiagConfig.gsDebugHistory ? "on" : "off", g_atv2DiagConfig.gsBands,
                  g_atv2DiagConfig.gsBandPipeline ? "on" : "off", g_atv2DiagConfig.gsQueueMax,
                  g_atv2DiagConfig.instrCensus ? "on" : "off",
                  g_atv2DiagConfig.correctnessInstr ? "on" : "off");
    atv2HostLog(buf);
}

#endif // defined(__SWITCH__)
