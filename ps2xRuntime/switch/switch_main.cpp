// ATV2 Switch host layer: real entry point for the Switch build.
//
// main.cpp's main() is renamed to ps2x_real_main for this target (see the
// __SWITCH__ guard in src/main.cpp). This file owns the actual main():
//
//  1. Host logging goes to sdmc:/switch/atv2/atv2.log through the raw
//     libnx FS service (atv2hostlog, TRIAGE8) so a first boot leaves a
//     readable log on the card. stdout/stderr are deliberately NOT
//     redirected (see the TRIAGE8 note in main()).
//  2. Verify the SD payload BEFORE the guest starts (the Gate 3/stall
//     lesson: the runtime never checks that its disc image exists, and a
//     missing image presents as a silent infinite retry in early boot):
//       - /switch/atv2/SCUS_972.11 present, exact size, ELF magic
//       - /switch/atv2/atv2.iso present, exact size of the verified USA
//         v2.00 dump, and a readable ISO9660 primary volume descriptor
//         ("CD001") so a truncated/wrong file is caught here, loudly,
//         instead of as a black screen.
//     On failure the error is shown on the libnx console and written to
//     the log, and the process exits without starting the guest.
//  3. Run ps2x_real_main on a dedicated libnx thread with a 64 MiB stack,
//     matching the upstream Windows reservation (/STACK:67108864 in
//     ps2xRuntime/CMakeLists.txt: "guest calls nest as native calls and
//     some recompiled functions have very large frames"). The NRO main
//     thread's stack is not resizable, so the real entry moves threads
//     before any deep guest/host call chain runs.
//  4. Synthesize the argv the desktop main() expects:
//     ps2EntryRunner /switch/atv2/SCUS_972.11 --cd /switch/atv2/atv2.iso
//     (paths use the default device form "/..." so std::filesystem's
//     absolute-path normalization in the runtime keeps them intact;
//     mc0 is derived by the runtime as <elf dir>/mc0 and created here).

#include <switch.h>

#include <unistd.h>

#include "atv2_diag.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

int ps2x_real_main(int argc, char *argv[]);

namespace
{
    constexpr const char *kElfPath = "/switch/atv2/SCUS_972.11";
    constexpr const char *kIsoPath = "/switch/atv2/atv2.iso";
    constexpr const char *kLogPath = "/switch/atv2/atv2.log";
    constexpr uint64_t kExpectedElfSize = 3543492ull;   // SCUS_972.11, USA v2.00
    constexpr uint64_t kExpectedIsoSize = 4487446528ull; // verified USA v2.00 dump
    const size_t kEntryStackSize = static_cast<size_t>(g_atv2DiagConfig.entryStackMb) * 1024u * 1024u;

    bool fileSize(const char *path, uint64_t &sizeOut)
    {
        struct stat st {};
        if (stat(path, &st) != 0)
            return false;
        sizeOut = static_cast<uint64_t>(st.st_size);
        return true;
    }

    bool verifyPayload(char *errBuf, size_t errBufSize)
    {
        uint64_t size = 0;
        if (!fileSize(kElfPath, size))
        {
            std::snprintf(errBuf, errBufSize,
                          "guest ELF not found: %s\nCopy the extracted SCUS_972.11 next to the NRO folder.", kElfPath);
            return false;
        }
        if (size != kExpectedElfSize)
        {
            std::snprintf(errBuf, errBufSize,
                          "guest ELF has the wrong size: %s is %llu bytes, expected %llu (USA v2.00 SCUS_972.11).",
                          kElfPath, (unsigned long long)size, (unsigned long long)kExpectedElfSize);
            return false;
        }
        {
            FILE *f = std::fopen(kElfPath, "rb");
            unsigned char magic[4] = {};
            const bool ok = f && std::fread(magic, 1, 4, f) == 4 && magic[0] == 0x7f && magic[1] == 'E' &&
                            magic[2] == 'L' && magic[3] == 'F';
            if (f)
                std::fclose(f);
            if (!ok)
            {
                std::snprintf(errBuf, errBufSize, "guest ELF is not readable or has a bad ELF header: %s", kElfPath);
                return false;
            }
        }
        if (!fileSize(kIsoPath, size))
        {
            std::snprintf(errBuf, errBufSize,
                          "disc image not found: %s\nCopy the ATV Offroad Fury 2 (USA) (v2.00) ISO there as atv2.iso.",
                          kIsoPath);
            return false;
        }
        if (size != kExpectedIsoSize)
        {
            std::snprintf(errBuf, errBufSize,
                          "disc image has the wrong size: %s is %llu bytes, expected %llu (USA v2.00 ISO). "
                          "A wrong or truncated image hangs the guest in early boot with no error.",
                          kIsoPath, (unsigned long long)size, (unsigned long long)kExpectedIsoSize);
            return false;
        }
        {
            FILE *f = std::fopen(kIsoPath, "rb");
            unsigned char desc[8] = {};
            bool ok = false;
            if (f)
            {
                // ISO9660 primary volume descriptor at sector 16.
                if (std::fseek(f, 16 * 2048, SEEK_SET) == 0 && std::fread(desc, 1, 8, f) == 8)
                    ok = desc[0] == 1 && std::memcmp(desc + 1, "CD001", 5) == 0;
                std::fclose(f);
            }
            if (!ok)
            {
                std::snprintf(errBuf, errBufSize,
                              "disc image is not a readable ISO9660 image (no CD001 descriptor): %s", kIsoPath);
                return false;
            }
        }
        return true;
    }

    void showFatalOnConsole(const char *message)
    {
        consoleInit(nullptr);
        std::printf("\x1b[1;1H\x1b[31mATV2 startup check FAILED\x1b[0m\n\n%s\n\n"
                    "Details are in /switch/atv2/atv2.log on the SD card.\n"
                    "Exiting in 10 seconds...",
                    message);
        for (int i = 0; i < 10 * 60; ++i)
        {
            consoleUpdate(nullptr);
            svcSleepThread(16666666ull);
        }
        consoleExit(nullptr);
    }

    int g_realMainResult = 1;
    char *g_argvStorage[5] = {};

    void entryThreadFunc(void *)
    {
        atv2Stage("entry thread running");
        g_realMainResult = ps2x_real_main(4, g_argvStorage);
    }
} // namespace

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    mkdir("/switch", 0777);
    mkdir("/switch/atv2", 0777);
    mkdir("/switch/atv2/mc0", 0777);

    atv2DiagLoadConfig();

    // TRIAGE8: stdout/stderr are NOT redirected to the log file any
    // more. The freopen'd stdout WAS the log channel from BOOT1 to
    // deko6, and it became the EE-stdio class's victim twice running
    // (the entry thread's drain died in _lseek_r on deko5 and in
    // _write_r on deko6, printing the EE thread's queued markers --
    // TRIAGE7/TRIAGE8). The host log now lives on the raw libnx FS
    // service (atv2hostlog in atv2_hostfile.h): one process-lifetime
    // FsFile on /switch/atv2/atv2.log, opened lazily by the first
    // atv2HostLog call below, positional appends at a tracked
    // offset. Leaving the stdio streams unredirected also removes
    // the old conflict (Horizon FS refuses a second write-open of a
    // file already open for writing -- the TRIAGE2 0xE02 that killed
    // the first helpers' private fopen, and the reason stderr's
    // freopen here never landed a single line): the log file now
    // has exactly one opener. stdout keeps its libnx default, which
    // is what showFatalOnConsole's printf expects after consoleInit.
    std::atexit([]() { atv2HostLog("[host] exit path: atexit handlers running (normal exit)"); });
    atv2HostLog("==== ATV2 diag boot ====");
    atv2DiagDumpConfig();
    std::fprintf(stderr, "[host] ATV2 Switch host layer starting\n");
    atv2HostLog("[host] ATV2 Switch host layer starting");

    char err[512] = {};
    if (!verifyPayload(err, sizeof(err)))
    {
        std::fprintf(stderr, "[host] STARTUP CHECK FAILED: %s\n", err);
        std::fflush(stderr);
        showFatalOnConsole(err);
        return 1;
    }
    std::fprintf(stderr, "[host] startup check passed: ELF %llu B, ISO %llu B, CD001 ok\n",
                 (unsigned long long)kExpectedElfSize, (unsigned long long)kExpectedIsoSize);
    {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "[host] startup check passed: ELF %llu B, ISO %llu B, CD001 ok",
                      (unsigned long long)kExpectedElfSize, (unsigned long long)kExpectedIsoSize);
        atv2HostLog(buf);
    }

    chdir("/switch/atv2");

    static char arg0[] = "ps2EntryRunner";
    static char arg1[] = "/switch/atv2/SCUS_972.11";
    static char arg2[] = "--cd";
    static char arg3[] = "/switch/atv2/atv2.iso";
    g_argvStorage[0] = arg0;
    g_argvStorage[1] = arg1;
    g_argvStorage[2] = arg2;
    g_argvStorage[3] = arg3;
    g_argvStorage[4] = nullptr;

    void *stack = aligned_alloc(0x1000, kEntryStackSize);
    if (!stack)
    {
        std::fprintf(stderr, "[host] could not allocate the 64 MiB entry stack\n");
        return 1;
    }
    atv2Stage("entry thread spawn");
    Thread thread{};
    const Result rc = threadCreate(&thread, entryThreadFunc, nullptr, stack, kEntryStackSize, 0x2C, -2);
    if (R_FAILED(rc))
    {
        std::fprintf(stderr, "[host] threadCreate failed: 0x%x\n", rc);
        std::free(stack);
        return 1;
    }
    threadStart(&thread);
    threadWaitForExit(&thread);
    threadClose(&thread);
    std::free(stack);
    std::fprintf(stderr, "[host] real main exited with %d\n", g_realMainResult);
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "[host] real main exited with %d", g_realMainResult);
        atv2HostLog(buf);
    }
    return g_realMainResult;
}
