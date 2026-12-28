#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <cstdlib>
#include "runtime/ps2_log_capture.h"
#include "ps2_runtime.h"
#include "runtime/ps2_platform.h"
#include "runtime/ps2_disc_prepare.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <cstring>
#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <cstdlib>

#if defined(__linux__)
#include <sys/prctl.h>
#endif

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
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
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

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
        // No argument: the disc's files in a "game" folder next to the
        // executable (the boot file is the SLUS_/SLES_/SCUS_... one).
        {
            std::error_code ec;
            const std::filesystem::path gameDir = ps2ExecutableDirectory() / "game";
            for (const auto &entry : std::filesystem::directory_iterator(gameDir, ec))
            {
                const std::string name = entry.path().filename().string();
                if (entry.is_regular_file(ec) && name.size() == 11 && name[4] == '_' && name[8] == '.' &&
                    (name[0] == 'S' || name[0] == 's'))
                {
                    std::cout << "Using " << entry.path().string() << std::endl;
                    return entry.path();
                }
            }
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
        throw std::runtime_error("Game files not found.\n\nCopy the contents of your game disc into a folder named \"game\" "
                                 "next to this program, or pass the path of the disc's boot file (e.g. SLUS_215.90) "
                                 "as the first argument.");
#endif
    }
}

#if defined(__clang__)
// clang's profile runtime writes its counters on the way out, but main ends in
// std::_Exit, which terminates without running atexit handlers - so an instrumented
// run left a 0-byte .profraw on both Proton and Windows. Asking for the write
// explicitly is one call and does not depend on exit ordering. The reference is weak,
// so it does nothing at all in a build that is not instrumented.
extern "C" void __llvm_profile_write_file(void) __attribute__((weak));
#endif

int main(int argc, char *argv[])
{
    // RecompLauncher's setup step runs this same executable before any start
    // (see docs/recomplauncher.md): unpack the player's own disc image, print
    // progress, exit. It must not open a window, so it runs before anything else.
#if !defined(__ANDROID__) && !defined(PLATFORM_VITA)
    for (int i = 1; i < argc; ++i)
        if (argv[i] != nullptr && std::strcmp(argv[i], "--prepare") == 0)
            return ps2xPrepareDisc(argc, argv);
#endif
    ps2UseLargePages(); // before any thread starts
#if defined(__linux__)
    // PS2X_ALLOW_PTRACE: let a non-parent profiler (eu-stack, gdb -p) attach.
    if (std::getenv("PS2X_ALLOW_PTRACE"))
        prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    // Everything printed from here on also goes to <config>/logs (the
    // Windows build has no console); see ps2_log_capture.h.
    ps2LogCaptureStart(argc, argv);
    setupTerminateLogger();

#if defined(__linux__)
    // Mesa's GL threading (glthread) runs GL calls on a second thread, but the
    // GPU renderer's frequent buffer/sync round trips make the two threads
    // take turns: in a busy LCS driving scene the GS stage halved and the game
    // fell to 80-90% speed; with it off the same scene holds 100%. Must be set
    // before the GL context exists. Forced: launchers (Steam) export
    // mesa_glthread=true, and the owner's runs from there still had the GL
    // thread - with stalls of 40-160 ms per VBlank while every thread sat idle,
    // and the cutscene audio underrunning. PS2X_GLTHREAD=1 leaves it on.
    if (std::getenv("PS2X_GLTHREAD") == nullptr)
        setenv("mesa_glthread", "false", 1);

    // PS2X_ALLOW_PTRACE=1 lets any process ptrace this one, so external samplers
    // (eu-stack / gdb) can capture thread stacks under yama ptrace_scope=1.
    // Diagnostic only; default off.
    if (std::getenv("PS2X_ALLOW_PTRACE") != nullptr)
        prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif

    try
    {
        std::filesystem::path pathObj = getExecutablePath(argc, argv);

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
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
#if defined(__clang__)
        if (__llvm_profile_write_file != nullptr)
            __llvm_profile_write_file();
#endif
std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        ps2ShowFatalError(std::string("[main] fatal exception: ") + e.what());
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
#if defined(__clang__)
    if (__llvm_profile_write_file != nullptr)
        __llvm_profile_write_file();
#endif
std::_Exit(1);
}
