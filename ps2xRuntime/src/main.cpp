#include "ps2_runtime.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif
#if defined(__SWITCH__)
#include "../switch/atv2_diag.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <cstdlib>

// ps2_vu1_core.cpp: ATV_VU_NATIVE_BUILD (tools/vu1gen/make_vu1_blocks.py).
int ps2Vu1BuildNativeBlocks(const char *wordsPath);

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
#if defined(__SWITCH__)
                                       atv2HostLog(std::string("[host] terminate: std::system_error code=") +
                                                   std::to_string(e.code().value()) + " " + e.what());
#endif
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
#if defined(__SWITCH__)
                                       atv2HostLog(std::string("[host] terminate: std::exception: ") + e.what());
#endif
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
#if defined(__SWITCH__)
                               // abort() on libnx runs __appExit (NWindow close,
                               // fsdev unmount, service exits) while every other
                               // thread keeps running. Break on this thread
                               // instead, so the erpt names the real cause.
                               atv2HostLog("[host] terminate: unhandled exception, breaking on this thread");
                               diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_ShouldNotHappen));
#else
                               std::abort();
#endif
                           });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::filesystem::path getExecutablePath(const std::filesystem::path &argvBootPath)
    {
        if (!argvBootPath.empty())
        {
            std::cout << "Using argv boot path" << std::endl;
            return argvBootPath;
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }

    // Parse command line. Flags may appear before/after the boot ELF path:
    //   --cd <iso> | --cd=<iso>      configure the CD image for raw sector reads
    // Any other token is treated as the boot ELF path (first one wins).
    bool parseCommandLine(int argc, char *argv[], std::filesystem::path &bootPathOut, std::filesystem::path &cdImageOut)
    {
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i] ? argv[i] : "";
            if (arg == "--cd" || arg == "-cd")
            {
                if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0')
                {
                    std::cerr << "[main] " << arg << " requires a path argument" << std::endl;
                    return false;
                }
                cdImageOut = std::filesystem::path(argv[++i]);
            }
            else if (arg.rfind("--cd=", 0) == 0)
            {
                cdImageOut = std::filesystem::path(arg.substr(5));
            }
            else if (bootPathOut.empty())
            {
                bootPathOut = std::filesystem::path(arg);
            }
        }
        return true;
    }
}

#if defined(__SWITCH__)
// Switch: switch/switch_main.cpp owns the real entry point (SD payload
// verification, log redirection, 64 MiB entry stack). It calls this main
// as ps2x_real_main with a synthesized argv.
#define main ps2x_real_main
#endif
int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();

    // Offline step of tools/vu1gen/make_vu1_blocks.py: write the VU1 native block chunks and exit.
    if (const char *wordsPath = std::getenv("ATV_VU_NATIVE_BUILD"))
        return ps2Vu1BuildNativeBlocks(wordsPath);

    try
    {
        std::filesystem::path argvBootPath;
        std::filesystem::path cdImagePath;
        if (!parseCommandLine(argc, argv, argvBootPath, cdImagePath))
        {
            return 1;
        }

        std::filesystem::path pathObj = getExecutablePath(argvBootPath);

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
#if defined(__SWITCH__)
        atv2Stage("main: initialize begin");
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }
#if defined(__SWITCH__)
        atv2Stage("main: initialize done");
#endif

#if defined(__SWITCH__)
        atv2Stage("main: loadELF begin");
#endif
        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }
#if defined(__SWITCH__)
        atv2Stage("main: loadELF done");
#endif

        if (!cdImagePath.empty())
        {
            PS2Runtime::IoPaths ioPaths = PS2Runtime::getIoPaths();
            if (!ioPaths.cdImage.empty() && ioPaths.cdImage != cdImagePath)
            {
                std::cout << "[main] overriding cdImage " << ioPaths.cdImage.string()
                          << " with " << cdImagePath.string() << std::endl;
            }
            else if (ioPaths.cdImage.empty())
            {
                std::cout << "[main] using CD image " << cdImagePath.string() << std::endl;
            }
            ioPaths.cdImage = cdImagePath;
            PS2Runtime::setIoPaths(ioPaths);
        }

#if defined(__SWITCH__)
        atv2Stage("main: run begin");
#endif
        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
#if defined(__SWITCH__)
        atv2HostLog("[host] exit path: _Exit(0) after run()");
#endif
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
#if defined(__SWITCH__)
    atv2HostLog("[host] exit path: _Exit(1) from main catch");
#endif
    std::_Exit(1);
}

#if defined(__SWITCH__)
#undef main
#endif
