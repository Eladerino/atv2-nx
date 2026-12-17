#pragma once
// ATV2 TRIAGE7 (Switch only): raw libnx FS-service file IO.
//
// TRIAGE4/5/7 established the class: any newlib stdio operation that
// dispatches through a FILE handle's devoptab -- close_r at +0x18,
// write_r at +0x20, lseek_r at +0x30 -- can fault on a null
// devoptab_list slot in this process once EE-thread stream traffic
// has begun, and the faulting thread is whichever thread dispatches
// next (TRIAGE7: the ENTRY thread died in _lseek_r while draining
// the EE thread's queued log markers; the EE thread was mid-install
// with its own stdio already executed). The FS service API below
// never touches newlib: handles are Horizon IPC sessions, reads are
// positional, and calls are safe from any thread. Host file IO that
// can run on the EE thread goes through here on Switch.
//
// TRIAGE8 (Dec 9, 2026): the deko6 arm died in _write_r (+0x20) in
// atv2HostLogDrain itself -- the log channel was the last stdio
// writer carrying EE lines, and the entry thread's drain was the
// victim for the second arm in a row. The host log therefore moves
// onto this FS service too (namespace atv2hostlog below), and
// switch_main no longer freopens stdout/stderr onto the log file:
// Horizon FS refuses a second write-open of a file already open
// for writing (the TRIAGE2 0xE02 lesson), so the log file must be
// held by exactly one channel -- this one.

#if defined(__SWITCH__)

#include <switch.h>
#include <sys/iosupport.h>

// deko11 instrument (TRIAGE12): span recorder, gs/gs_frontend.cpp.
void atvTimelineRecord(uint16_t kind, uint8_t phase, uint16_t arg);

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace atv2hostfile
{
    inline FsFileSystem *sdmcFs()
    {
        return fsdevGetDeviceFileSystem("sdmc");
    }

    // Positional read from a process-lifetime open file (one FsFile
    // per distinct path, opened lazily, never closed). Returns the
    // number of bytes actually read, or -1 on failure. Thread-safe.
    inline long long readRange(const std::string &path, uint64_t offset, void *dst, size_t byteCount)
    {
        static std::mutex s_mutex;
        static std::map<std::string, FsFile> s_files;
        std::lock_guard<std::mutex> lock(s_mutex);
        FsFileSystem *fs = sdmcFs();
        if (!fs)
            return -1;
        auto it = s_files.find(path);
        if (it == s_files.end())
        {
            FsFile file{};
            if (R_FAILED(fsFsOpenFile(fs, path.c_str(), FsOpenMode_Read, &file)))
                return -1;
            it = s_files.emplace(path, file).first;
        }
        uint64_t got = 0;
        const Result rc = fsFileRead(&it->second, static_cast<int64_t>(offset), dst,
                                     static_cast<uint64_t>(byteCount), FsReadOption_None, &got);
        if (R_FAILED(rc))
            return -1;
        return static_cast<long long>(got);
    }

    // Create (or truncate) a file and write the whole buffer,
    // flushed. The FsFile is closed with fsFileClose -- an IPC
    // session close, not a newlib devoptab op. Thread-safe.
    inline bool writeFileTrunc(const std::string &path, const void *data, size_t byteCount)
    {
        static std::mutex s_mutex;
        std::lock_guard<std::mutex> lock(s_mutex);
        FsFileSystem *fs = sdmcFs();
        if (!fs)
            return false;
        FsFile file{};
        if (R_FAILED(fsFsOpenFile(fs, path.c_str(), FsOpenMode_Write | FsOpenMode_Append, &file)))
        {
            // Probably does not exist yet: create it, then reopen.
            if (R_FAILED(fsFsCreateFile(fs, path.c_str(), static_cast<int64_t>(byteCount), 0)))
                return false;
            if (R_FAILED(fsFsOpenFile(fs, path.c_str(), FsOpenMode_Write | FsOpenMode_Append, &file)))
                return false;
        }
        bool ok = R_SUCCEEDED(fsFileWrite(&file, 0, data, static_cast<uint64_t>(byteCount), FsWriteOption_None));
        if (ok)
            ok = R_SUCCEEDED(fsFileSetSize(&file, static_cast<int64_t>(byteCount)));
        if (ok)
            ok = R_SUCCEEDED(fsFileFlush(&file));
        fsFileClose(&file);
        return ok;
    }

    // mkdir -p for an absolute sdmc path ("/a/b/c"). Intermediate
    // "already exists" results are expected and ignored; success is
    // judged by the final path resolving to a directory.
    inline bool createDirectories(const std::string &dirPath)
    {
        FsFileSystem *fs = sdmcFs();
        if (!fs)
            return false;
        std::string current;
        size_t i = 0;
        while (i < dirPath.size())
        {
            const size_t slash = dirPath.find('/', i);
            const std::string part = dirPath.substr(i, slash == std::string::npos ? slash : slash - i);
            if (!part.empty())
            {
                current += "/" + part;
                fsFsCreateDirectory(fs, current.c_str());
            }
            if (slash == std::string::npos)
                break;
            i = slash + 1;
        }
        FsDirEntryType type{};
        return R_SUCCEEDED(fsFsGetEntryType(fs, dirPath.c_str(), &type)) && type == FsDirEntryType_Dir;
    }

    // File size via the FS service (open + fsFileGetSize + IPC
    // close). False when the file does not exist or cannot be
    // opened. Thread-safe.
    inline bool fileSize(const std::string &path, uint64_t &sizeOut)
    {
        sizeOut = 0;
        FsFileSystem *fs = sdmcFs();
        if (!fs)
            return false;
        FsFile file{};
        if (R_FAILED(fsFsOpenFile(fs, path.c_str(), FsOpenMode_Read, &file)))
            return false;
        int64_t size = 0;
        const bool ok = R_SUCCEEDED(fsFileGetSize(&file, &size)) && size >= 0;
        fsFileClose(&file);
        if (ok)
            sizeOut = static_cast<uint64_t>(size);
        return ok;
    }

    // Entry type via the FS service (fsFsGetEntryType): 0 =
    // missing/unreadable, 1 = file, 2 = directory. TRIAGE9: the
    // std::filesystem equivalents (exists / is_regular_file) resolve
    // through newlib's stat -- the deko7 arm died in _stat_r at the
    // devoptab stat_r field (+0x40) on exactly such a call in the
    // CD serve path (TRIAGE9-REPORT.md).
    inline int entryType(const std::string &path)
    {
        FsFileSystem *fs = sdmcFs();
        if (!fs)
            return 0;
        FsDirEntryType type{};
        if (R_FAILED(fsFsGetEntryType(fs, path.c_str(), &type)))
            return 0;
        return type == FsDirEntryType_Dir ? 2 : 1;
    }

    // One directory level as (name, isDirectory) pairs, via the FS
    // service's directory IPC (open/read/close are IPC session ops,
    // not newlib dispatches). False when the path is not a readable
    // directory. TRIAGE9: replaces std::filesystem directory
    // iteration on the EE thread's CD serve path.
    inline bool listDirectory(const std::string &path,
                              std::vector<std::pair<std::string, bool>> &out)
    {
        out.clear();
        FsFileSystem *fs = sdmcFs();
        if (!fs)
            return false;
        FsDir dir{};
        if (R_FAILED(fsFsOpenDirectory(fs, path.c_str(),
                                       FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir)))
            return false;
        bool ok = true;
        for (;;)
        {
            FsDirectoryEntry entries[32];
            int64_t count = 0;
            if (R_FAILED(fsDirRead(&dir, &count, 32, entries)))
            {
                ok = false;
                break;
            }
            if (count == 0)
                break;
            for (int64_t i = 0; i < count; ++i)
                out.emplace_back(std::string(entries[i].name),
                                 entries[i].type == FsDirEntryType_Dir);
        }
        fsDirClose(&dir);
        return ok;
    }

    // Chunked create/truncate writer (TRIAGE8: materializeHostFile
    // streams files of arbitrary size out of the CD image in 1 MiB
    // chunks; writeFileTrunc above takes one whole buffer). Open
    // creates the file if needed and truncates it to zero; write()
    // appends positionally; finish() sets the final size, flushes
    // and closes the IPC session. NOT internally synchronised --
    // one writer per file, owned by the caller.
    struct FileWriter
    {
        FsFile file{};
        bool opened = false;
        uint64_t offset = 0;

        bool open(const std::string &path)
        {
            FsFileSystem *fs = sdmcFs();
            if (!fs)
                return false;
            if (R_FAILED(fsFsOpenFile(fs, path.c_str(), FsOpenMode_Write | FsOpenMode_Append, &file)))
            {
                if (R_FAILED(fsFsCreateFile(fs, path.c_str(), 0, 0)))
                    return false;
                if (R_FAILED(fsFsOpenFile(fs, path.c_str(), FsOpenMode_Write | FsOpenMode_Append, &file)))
                    return false;
            }
            if (R_FAILED(fsFileSetSize(&file, 0)))
            {
                fsFileClose(&file);
                return false;
            }
            opened = true;
            offset = 0;
            return true;
        }

        bool write(const void *data, size_t byteCount)
        {
            if (!opened)
                return false;
            if (R_FAILED(fsFileWrite(&file, static_cast<int64_t>(offset), data,
                                     static_cast<uint64_t>(byteCount), FsWriteOption_None)))
                return false;
            offset += byteCount;
            return true;
        }

        bool finish()
        {
            if (!opened)
                return false;
            bool ok = R_SUCCEEDED(fsFileSetSize(&file, static_cast<int64_t>(offset)));
            if (ok)
                ok = R_SUCCEEDED(fsFileFlush(&file));
            fsFileClose(&file);
            opened = false;
            return ok;
        }
    };
} // namespace atv2hostfile

// TRIAGE8: the host log channel (atv2.log) on the raw FS service.
// One process-lifetime FsFile, opened lazily on the first write --
// in practice switch_main's boot banner, on the main thread, long
// before the EE thread spawns. Appends are positional writes at a
// tracked offset that initialises from the file's existing size,
// preserving the append-across-boots behaviour the freopen'd
// stdout provided; every write batch is flushed, mirroring the
// old line-buffered visibility. No FILE*, no devoptab, safe from
// any thread (writes are serialised on the channel mutex; the EE
// thread itself still only queues -- see atv2_diag.h).
namespace atv2hostlog
{
    inline const char *logPath()
    {
        return "/switch/atv2/atv2.log";
    }

    // TRIAGE9: deko7 flew completely blind -- this channel produced
    // zero bytes, and the TRIAGE8 design (discard every Result,
    // latch a permanent `failed` flag on the first error) made a
    // failed open indistinguishable from a dead process in the
    // trail. The channel now:
    //  - retries the open on EVERY write call (no permanent latch);
    //  - tries Read|Write first (the mode combination fsdev itself
    //    uses for the stdio opens that appended to this file for
    //    six boots; a Write-only raw open has never succeeded in
    //    this process), then Write-only, then create + reopen;
    //  - records the failing step and its Result;
    //  - VERIFIES the open: after the marker write, fsFileGetSize
    //    must read back exactly (old size + marker length), and a
    //    witness line records the verified size, the mode used and
    //    the attempt count;
    //  - and FAILS LOUD: the first failed open puts the failure
    //    (step + Result) on the libnx console for ~3 s, so a dead
    //    channel is a photographed fact, never an absent trail.
    struct Channel
    {
        std::mutex mutex;
        FsFile file{};
        bool opened = false;
        uint64_t offset = 0;
        uint32_t openAttempts = 0;
        int lastFailStep = 0; // 1=sdmcFs 2=open(both modes) 3=create+reopen 4=getsize 5=marker write 6=verify readback
        Result lastResult = 0;
        int openModeUsed = 0; // 1=Read|Write, 2=Write
        bool fallbackShown = false;
    };

    inline Channel &channel()
    {
        static Channel ch;
        return ch;
    }

    // Caller holds the channel mutex. One-shot per process: a dead
    // log channel must be visible even when nothing else is.
    inline void fallbackReportLocked(Channel &ch)
    {
        if (ch.fallbackShown)
            return;
        ch.fallbackShown = true;
        const devoptab_t *prevStdout = devoptab_list[STD_OUT];
        consoleInit(nullptr);
        std::printf("\x1b[1;1H\x1b[31mATV2 HOST LOG CHANNEL FAILED\x1b[0m\n\n"
                    "atv2.log could not be opened/written via the raw FS service.\n"
                    "fail step=%d result=0x%08x attempts=%u\n\n"
                    "The boot continues, but it has NO log trail.\n"
                    "This screen is the witness (TRIAGE9). Holding 3 seconds...",
                    ch.lastFailStep, static_cast<unsigned>(ch.lastResult),
                    static_cast<unsigned>(ch.openAttempts));
        consoleUpdate(nullptr);
        svcSleepThread(3000000000ull);
        consoleExit(nullptr);
        devoptab_list[STD_OUT] = prevStdout;
    }

    // Caller holds the channel mutex. On the first successful open
    // the one-shot marker is written through the channel itself,
    // ahead of the caller's first text, and verified by readback.
    inline bool ensureOpenLocked()
    {
        Channel &ch = channel();
        if (ch.opened)
            return true;
        ++ch.openAttempts;
        ch.lastFailStep = 0;
        ch.lastResult = 0;
        ch.openModeUsed = 0;
        FsFileSystem *fs = atv2hostfile::sdmcFs();
        if (!fs)
        {
            ch.lastFailStep = 1;
            fallbackReportLocked(ch);
            return false;
        }
        Result rc = fsFsOpenFile(fs, logPath(), FsOpenMode_Read | FsOpenMode_Write | FsOpenMode_Append, &ch.file);
        if (R_SUCCEEDED(rc))
        {
            ch.openModeUsed = 1;
        }
        else
        {
            ch.lastFailStep = 2;
            ch.lastResult = rc;
            rc = fsFsOpenFile(fs, logPath(), FsOpenMode_Write | FsOpenMode_Append, &ch.file);
            if (R_SUCCEEDED(rc))
            {
                ch.openModeUsed = 2;
            }
            else
            {
                ch.lastResult = rc;
                // Create (fails harmlessly if the file exists), then
                // one last open attempt either way. TRIAGE8's version
                // short-circuited on the create result and never
                // retried the open.
                fsFsCreateFile(fs, logPath(), 0, 0);
                rc = fsFsOpenFile(fs, logPath(), FsOpenMode_Read | FsOpenMode_Write | FsOpenMode_Append, &ch.file);
                if (R_FAILED(rc))
                {
                    ch.lastFailStep = 3;
                    ch.lastResult = rc;
                    fallbackReportLocked(ch);
                    return false;
                }
                ch.openModeUsed = 1;
            }
        }
        int64_t size = 0;
        rc = fsFileGetSize(&ch.file, &size);
        if (R_FAILED(rc) || size < 0)
        {
            ch.lastFailStep = 4;
            ch.lastResult = rc;
            fsFileClose(&ch.file);
            fallbackReportLocked(ch);
            return false;
        }
        ch.offset = static_cast<uint64_t>(size);
        char marker[96];
        const int n = std::snprintf(marker, sizeof(marker),
                                    "hostlog: raw-FS channel up, offset=%lld\n",
                                    static_cast<long long>(ch.offset));
        rc = (n > 0) ? fsFileWrite(&ch.file, static_cast<int64_t>(ch.offset), marker,
                                   static_cast<uint64_t>(n), FsWriteOption_None)
                     : MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (n <= 0 || R_FAILED(rc))
        {
            ch.lastFailStep = 5;
            ch.lastResult = rc;
            fsFileClose(&ch.file);
            fallbackReportLocked(ch);
            return false;
        }
        const Result flushRc = fsFileFlush(&ch.file);
        int64_t sizeAfter = 0;
        rc = fsFileGetSize(&ch.file, &sizeAfter);
        if (R_FAILED(rc) || sizeAfter != size + n)
        {
            ch.lastFailStep = 6;
            ch.lastResult = R_FAILED(rc) ? rc : flushRc;
            fsFileClose(&ch.file);
            fallbackReportLocked(ch);
            return false;
        }
        ch.offset += static_cast<uint64_t>(n);
        ch.opened = true;
        char witness[128];
        const int m = std::snprintf(witness, sizeof(witness),
                                    "hostlog: open verified size=%lld mode=%d attempts=%u\n",
                                    static_cast<long long>(sizeAfter), ch.openModeUsed,
                                    static_cast<unsigned>(ch.openAttempts));
        if (m > 0 &&
            R_SUCCEEDED(fsFileWrite(&ch.file, static_cast<int64_t>(ch.offset), witness,
                                    static_cast<uint64_t>(m), FsWriteOption_None)))
        {
            ch.offset += static_cast<uint64_t>(m);
            fsFileFlush(&ch.file);
        }
        return true;
    }

    // Append text verbatim (callers include the newlines) and
    // flush. If the channel cannot open, the text is dropped --
    // but the open is retried on the next call, and the first
    // failure was reported on the console (fallbackReportLocked),
    // so a silent trail can no longer hide an unexamined channel.
    inline void writeText(const std::string &text)
    {
        if (text.empty())
            return;
        // deko11 instrument: host log write time (lock + write + flush), span 47.
        struct Atv2WriteSpan
        {
            Atv2WriteSpan() { atvTimelineRecord(47u, 0u, 0u); }
            ~Atv2WriteSpan() { atvTimelineRecord(47u, 1u, 0u); }
        } atv2WriteSpan;
        Channel &ch = channel();
        std::lock_guard<std::mutex> lock(ch.mutex);
        if (!ensureOpenLocked())
            return;
        if (R_SUCCEEDED(fsFileWrite(&ch.file, static_cast<int64_t>(ch.offset), text.data(),
                                    static_cast<uint64_t>(text.size()), FsWriteOption_None)))
        {
            ch.offset += text.size();
            fsFileFlush(&ch.file);
        }
    }
} // namespace atv2hostlog

#endif // defined(__SWITCH__)
