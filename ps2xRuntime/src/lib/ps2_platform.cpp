#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#endif

#include "runtime/ps2_platform.h"

#include <thread>
#if !defined(_WIN32)
#include <dirent.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__) && defined(__x86_64__)
#include <link.h>
#include <sys/mman.h>
#endif
#if defined(__linux__)
#include <sched.h>
#endif
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include "ThreadNaming.h"

#include <cstdlib>
#include <iostream>
#include <iterator>
#include <system_error>

#include "ps2_narrow.h"
std::filesystem::path ps2ExecutableDirectory()
{
    std::error_code ec;
#if defined(_WIN32)
    wchar_t path[32768];
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (length != 0 && length < std::size(path))
        return std::filesystem::path(path).parent_path();
    return std::filesystem::current_path(ec);
#elif defined(__linux__)
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::current_path(ec) : exe.parent_path();
#else
    return std::filesystem::current_path(ec);
#endif
}

std::vector<Ps2FileStream> ps2FileStreams(const std::filesystem::path &file)
{
    std::vector<Ps2FileStream> out;
#if defined(_WIN32)
    WIN32_FIND_STREAM_DATA data{};
    const HANDLE find = FindFirstStreamW(file.c_str(), FindStreamInfoStandard, &data, 0);
    if (find == INVALID_HANDLE_VALUE)
        return out;
    do
    {
        // ":name:$DATA"; the file's own content is "::$DATA".
        const std::wstring full(data.cStreamName);
        const size_t end = full.rfind(L':');
        if (end == std::wstring::npos || end <= 1u || full.compare(end, std::wstring::npos, L":$DATA") != 0)
            continue;
        const std::wstring name = full.substr(1u, end - 1u);
        Ps2FileStream stream;
        stream.name = std::filesystem::path(name).string();
        stream.bytes = static_cast<uint64_t>(data.StreamSize.QuadPart);
        stream.path = std::filesystem::path(file.wstring() + L":" + name);
        out.push_back(std::move(stream));
    } while (FindNextStreamW(find, &data));
    FindClose(find);
#else
    (void)file;
#endif
    return out;
}

namespace
{
    std::thread::id g_hostThread;
}

void ps2SetHostThread()
{
    g_hostThread = std::this_thread::get_id();
    // Name it too: the per-thread CPU report otherwise shows the frame loop as
    // an anonymous thread<tid>, which is indistinguishable from a driver thread.
    ThreadNaming::SetCurrentThreadName("MainThread");
}

bool ps2IsHostThread()
{
    return g_hostThread == std::this_thread::get_id();
}

std::vector<Ps2ThreadCpu> ps2ThreadCpuTicks()
{
    std::vector<Ps2ThreadCpu> out;
#if defined(_WIN32)
    // GetThreadDescription is Windows 10 1607+; resolve it at run time so older
    // systems simply report ids.
    using GetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
    static const auto s_getDescription = []() -> GetThreadDescriptionFn
    {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        return kernel32 != nullptr
                   ? reinterpret_cast<GetThreadDescriptionFn>(GetProcAddress(kernel32, "GetThreadDescription"))
                   : nullptr;
    }();
    const auto add = [&](HANDLE thread)
    {
        FILETIME creation{}, exitTime{}, kernel{}, user{};
        if (GetThreadTimes(thread, &creation, &exitTime, &kernel, &user))
        {
            const auto ticksOf = [](const FILETIME &t)
            { return ((static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 100000ull; };
            Ps2ThreadCpu cpu;
            cpu.id = GetThreadId(thread);
            cpu.ticks = ticksOf(kernel) + ticksOf(user);
            // Which module owns the thread's entry point, whatever else is known
            // about it. A thread that named itself but belongs to neither us nor
            // a library we know is the case worth naming: on the owner's Windows
            // laptop one such thread held 58% of a core, and with no module there
            // was nothing to go on. It cost a release cycle to find that out.
            using NtQueryInformationThreadFn = LONG(WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            static const auto s_query = []() -> NtQueryInformationThreadFn
            {
                HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                return ntdll != nullptr
                           ? reinterpret_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"))
                           : nullptr;
            }();
            void *start = nullptr;
            if (s_query != nullptr)
                s_query(thread, 9u /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr);
            std::string module;
            if (start != nullptr)
            {
                HMODULE owner = nullptr;
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(start), &owner) &&
                    owner != nullptr)
                {
                    wchar_t name[MAX_PATH] = {};
                    if (GetModuleBaseNameW(GetCurrentProcess(), owner, name, MAX_PATH) > 0)
                    {
                        std::wstring wide(name);
                        module.assign(wide.begin(), wide.end());
                    }
                }
            }
            if (s_getDescription != nullptr)
            {
                PWSTR description = nullptr;
                if (SUCCEEDED(s_getDescription(thread, &description)) && description != nullptr)
                {
                    std::wstring wide(description);
                    LocalFree(description);
                    cpu.label.assign(wide.begin(), wide.end());
                }
            }
            // "module:what it calls itself", or "module:id" when it does not name
            // itself. We name every thread we create, so a module we do not know
            // is the OS, an injected hook, the audio device or the GPU driver.
            if (cpu.label.empty())
                cpu.label = module.empty() ? ("thread" + std::to_string(cpu.id)) : (module + ":" + std::to_string(cpu.id));
            else if (!module.empty())
                cpu.label = module + ":" + cpu.label;
            out.push_back(std::move(cpu));
        }
    };
    // Our threads only. The documented way (below) goes through every thread of
    // every program: 10-20 ms on a busy PC, once a second on the game thread
    // when the performance log is on, which cost a picture each time.
    using NtGetNextThreadFn = LONG(WINAPI *)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
    static const auto s_nextThread = []() -> NtGetNextThreadFn
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll != nullptr ? reinterpret_cast<NtGetNextThreadFn>(GetProcAddress(ntdll, "NtGetNextThread")) : nullptr;
    }();
    if (s_nextThread != nullptr)
    {
        HANDLE thread = nullptr, next = nullptr;
        while (s_nextThread(GetCurrentProcess(), thread, THREAD_QUERY_INFORMATION, 0u, 0u, &next) >= 0)
        {
            if (thread != nullptr)
                CloseHandle(thread);
            thread = next;
            add(thread);
        }
        if (thread != nullptr)
            CloseHandle(thread);
        if (!out.empty())
            return out;
    }
    const DWORD pid = GetCurrentProcessId();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return out;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (Thread32First(snapshot, &entry))
    {
        do
        {
            if (entry.th32OwnerProcessID != pid)
                continue;
            // THREAD_QUERY_INFORMATION for the start address (fall back if denied).
            HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
            if (thread == nullptr)
                thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
            if (thread == nullptr)
                continue;
            add(thread);
            CloseHandle(thread);
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
#else
    DIR *dir = opendir("/proc/self/task");
    if (dir == nullptr)
        return out;
    while (dirent *entry = readdir(dir))
    {
        if (entry->d_name[0] == '.')
            continue;
        const std::string base = std::string("/proc/self/task/") + entry->d_name;
        Ps2ThreadCpu cpu;
        cpu.id = std::strtoull(entry->d_name, nullptr, 10);
        char name[64] = {};
        if (FILE *f = std::fopen((base + "/comm").c_str(), "r"))
        {
            if (std::fgets(name, sizeof(name), f))
                name[std::strcspn(name, "\n")] = 0;
            std::fclose(f);
        }
        cpu.label = name;
        if (FILE *f = std::fopen((base + "/stat").c_str(), "r"))
        {
            char buffer[1024] = {};
            const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, f);
            std::fclose(f);
            buffer[n] = 0;
            const char *p = std::strrchr(buffer, ')');
            unsigned long long utime = 0, stime = 0;
            if (p != nullptr &&
                std::sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) == 2)
                cpu.ticks = utime + stime;
        }
        out.push_back(std::move(cpu));
    }
    closedir(dir);
#endif
    return out;
}

void ps2RaiseCurrentThreadPriority()
{
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#else
    // Lowering the nice value needs privileges; if it fails the thread simply
    // keeps the default, which is what happens today anyway.
    setpriority(PRIO_PROCESS, 0, -5);
#endif
}

#if defined(__linux__) && !defined(__ANDROID__) && defined(__x86_64__)
namespace
{
    constexpr uintptr_t kLargePage = 2u << 20;
    uintptr_t largePageUp(uintptr_t at) { return (at + kLargePage - 1u) & ~(kLargePage - 1u); }

    // Files cannot be mapped with large pages everywhere, so the code moves to
    // ordinary memory: a copy, made executable, put in the place of the original
    // in one step (mremap). The same bytes at the same address before and after.
    void moveToLargePages(uintptr_t begin, uintptr_t end)
    {
        begin = largePageUp(begin);
        end &= ~(kLargePage - 1u);
        if (begin >= end)
            return;
        const size_t bytes = end - begin;
        void *const memory = mmap(nullptr, bytes + kLargePage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED)
            return;
        const uintptr_t from = reinterpret_cast<uintptr_t>(memory), copy = largePageUp(from);
        madvise(reinterpret_cast<void *>(copy), bytes, MADV_HUGEPAGE);
        std::memcpy(reinterpret_cast<void *>(copy), reinterpret_cast<const void *>(begin), bytes);
        const bool moved = mprotect(reinterpret_cast<void *>(copy), bytes, PROT_READ | PROT_EXEC) == 0 &&
                           mremap(reinterpret_cast<void *>(copy), bytes, bytes, MREMAP_MAYMOVE | MREMAP_FIXED,
                                  reinterpret_cast<void *>(begin)) != MAP_FAILED;
        if (moved)
        {
            if (copy != from)
                munmap(memory, copy - from);
            if (copy + bytes != from + bytes + kLargePage)
                munmap(reinterpret_cast<void *>(copy + bytes), from + kLargePage - copy);
        }
        else
            munmap(memory, bytes + kLargePage);
    }
}
#endif

void ps2PreferLargePages(void *memory, size_t bytes)
{
#if defined(__linux__) && !defined(__ANDROID__) && defined(__x86_64__)
    const uintptr_t begin = largePageUp(reinterpret_cast<uintptr_t>(memory));
    const uintptr_t end = (reinterpret_cast<uintptr_t>(memory) + bytes) & ~(kLargePage - 1u);
    const char *setting = std::getenv("PS2X_LARGE_PAGES");
    if (begin < end && (setting == nullptr || std::strcmp(setting, "0") != 0))
        madvise(reinterpret_cast<void *>(begin), end - begin, MADV_HUGEPAGE);
#else
    (void)memory;
    (void)bytes;
#endif
}

void ps2UseLargePages()
{
#if defined(__linux__) && !defined(__ANDROID__) && defined(__x86_64__)
    const char *setting = std::getenv("PS2X_LARGE_PAGES");
    if (setting != nullptr && std::strcmp(setting, "0") == 0)
        return;
    char mode[64] = {};
    if (FILE *file = std::fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r"))
    {
        if (std::fgets(mode, sizeof(mode), file) == nullptr)
            mode[0] = '\0';
        std::fclose(file);
    }
    if (std::strstr(mode, "[always]") == nullptr && std::strstr(mode, "[madvise]") == nullptr)
        return;
    dl_iterate_phdr(
        [](dl_phdr_info *info, size_t, void *) -> int
        {
            for (int i = 0; i < info->dlpi_phnum; ++i)
            {
                const ElfW(Phdr) &part = info->dlpi_phdr[i];
                const uintptr_t begin = info->dlpi_addr + part.p_vaddr, end = begin + part.p_memsz;
                if (part.p_type != PT_LOAD)
                    continue;
                if ((part.p_flags & PF_X) != 0u)
                    moveToLargePages(begin, end);
                else if ((part.p_flags & PF_W) != 0u) // the tables (zero at the start, so not from the file)
                    ps2PreferLargePages(reinterpret_cast<void *>(begin + part.p_filesz), end - begin - part.p_filesz);
            }
            return 1; // the program comes first; libraries stay as they are
        },
        nullptr);
#endif
}

size_t ps2ProcessResidentMb()
{
#if defined(_WIN32)
    // Resolved at run time: mingw's headers alias GetProcessMemoryInfo to the
    // K32 form, which links a static stub into the executable instead of
    // importing psapi, and a stub in a shipped binary is not worth the risk.
    using GetProcessMemoryInfoFn = BOOL(WINAPI *)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    static const GetProcessMemoryInfoFn s_get = []() -> GetProcessMemoryInfoFn
    {
        HMODULE psapi = LoadLibraryW(L"psapi.dll");
        return psapi != nullptr
                   ? reinterpret_cast<GetProcessMemoryInfoFn>(GetProcAddress(psapi, "GetProcessMemoryInfo"))
                   : nullptr;
    }();
    if (s_get != nullptr)
    {
        PROCESS_MEMORY_COUNTERS counters{};
        if (s_get(GetCurrentProcess(), &counters, sizeof(counters)))
            return counters.WorkingSetSize / (1024u * 1024u);
    }
    return 0u;
#else
    FILE *file = std::fopen("/proc/self/statm", "r");
    if (file == nullptr)
        return 0u;
    long total = 0, resident = 0;
    const int read = std::fscanf(file, "%ld %ld", &total, &resident);
    std::fclose(file);
    if (read != 2)
        return 0u;
    const long pageKb = sysconf(_SC_PAGESIZE) / 1024;
    return static_cast<size_t>(resident) * static_cast<size_t>(pageKb > 0 ? pageKb : 4) / 1024u;
#endif
}

double ps2ProcessCpuSeconds()
{
#if defined(_WIN32)
    FILETIME created, ended, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user))
        return 0.0;
    const auto seconds = [](const FILETIME &t)
    { return static_cast<double>((static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime) * 1e-7; };
    return seconds(kernel) + seconds(user);
#else
    timespec t{};
    return clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t) == 0 ? static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9 : 0.0;
#endif
}

std::filesystem::path ps2ConfigDirectory()
{
    static const std::filesystem::path s_dir = []()
    {
        // PS2X_CONFIG_DIR=<folder>: test runs with settings of their own.
        if (const char *own = std::getenv("PS2X_CONFIG_DIR"); own && *own)
            return std::filesystem::path(own);
        std::error_code ec;
        const bool portable = std::getenv("PS2X_PORTABLE") != nullptr ||
                              std::filesystem::exists(ps2ExecutableDirectory() / "portable.txt", ec);
        if (portable)
            return ps2ExecutableDirectory() / "config";
        if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
            return std::filesystem::path(xdg) / "ps2recomp";
        if (const char *appData = std::getenv("APPDATA"); appData && *appData)
            return std::filesystem::path(appData) / "ps2recomp";
        if (const char *home = std::getenv("HOME"); home && *home)
            return std::filesystem::path(home) / ".config" / "ps2recomp";
        return std::filesystem::current_path() / "ps2recomp";
    }();
    std::error_code ec;
    std::filesystem::create_directories(s_dir, ec);
    return s_dir;
}

void ps2OpenFolder(const std::string &path)
{
#if defined(_WIN32)
    ShellExecuteA(nullptr, "open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
#if defined(__APPLE__)
    const std::string command = "open \"" + path + "\" &";
#else
    const std::string command = "xdg-open \"" + path + "\" >/dev/null 2>&1 &";
#endif
    if (std::system(ps2x::narrow(command).c_str()) != 0)
        std::cerr << "could not open " << path << std::endl;
#endif
}

void ps2ShowFatalError(const std::string &message)
{
    std::cerr << message << std::endl;
#if defined(_WIN32)
    const int length = MultiByteToWideChar(CP_UTF8, 0, message.c_str(), -1, nullptr, 0);
    std::wstring wide(static_cast<size_t>(std::max(length, 1)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, message.c_str(), -1, wide.data(), length);
    MessageBoxW(nullptr, wide.c_str(), L"PS2Recomp", MB_OK | MB_ICONERROR);
#endif
}

#if defined(_WIN32)
namespace ThreadNaming
{
    void SetCurrentThreadNameWin32(std::string_view name)
    {
        using SetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PCWSTR);
        HMODULE kernel32 = ::GetModuleHandleW(L"Kernel32.dll");
        auto setThreadDescription =
            reinterpret_cast<SetThreadDescriptionFn>(reinterpret_cast<void *>(::GetProcAddress(kernel32, "SetThreadDescription")));
        if (setThreadDescription)
        {
            std::wstring wname(name.begin(), name.end());
            setThreadDescription(::GetCurrentThread(), wname.c_str());
        }
    }
}
#endif

#if defined(_WIN32)
// Laptops with two GPUs - an Optimus one, or an AMD PowerXpress one - run an
// OpenGL process on the integrated GPU unless the executable asks otherwise, and
// the GPU renderer wants the discrete one. These two exported variables are how an
// application asks. Without them the player has to find the vendor's control panel
// and add the game to it by hand, which is not something a player should have to
// know about. (NVIDIA's Optimus documentation names the first; the second is AMD's
// equivalent and is harmless where it does not apply.)
extern "C"
{
    __declspec(dllexport) unsigned long NvOptimusEnablement = 1;
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

#if defined(_WIN32)
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    struct ProfiledThread
    {
        DWORD id = 0;
        HANDLE handle = nullptr;
        std::string label;
        uint64_t stackBase = 0; // top of the thread's stack (TEB NT_TIB.StackBase)
    };

    std::string profModuleOf(uint64_t address, uint64_t &base)
    {
        HMODULE owner = nullptr;
        base = 0;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(address), &owner) ||
            owner == nullptr)
            return "?";
        base = reinterpret_cast<uint64_t>(owner);
        wchar_t name[MAX_PATH] = {};
        if (GetModuleBaseNameW(GetCurrentProcess(), owner, name, MAX_PATH) == 0)
            return "?";
        std::wstring wide(name);
        return std::string(wide.begin(), wide.end());
    }

    void profRefreshThreads(std::vector<ProfiledThread> &threads)
    {
        for (ProfiledThread &t : threads)
            CloseHandle(t.handle);
        threads.clear();
        const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
            return;
        using GetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
        static const auto s_getDescription = []() -> GetThreadDescriptionFn
        {
            HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
            return kernel32 ? reinterpret_cast<GetThreadDescriptionFn>(GetProcAddress(kernel32, "GetThreadDescription"))
                            : nullptr;
        }();
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        if (Thread32First(snapshot, &entry))
        {
            do
            {
                if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self)
                    continue;
                HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                           entry.th32ThreadID);
                if (handle == nullptr)
                    continue;
                ProfiledThread t;
                t.id = entry.th32ThreadID;
                t.handle = handle;
                if (s_getDescription)
                {
                    PWSTR description = nullptr;
                    if (SUCCEEDED(s_getDescription(handle, &description)) && description != nullptr)
                    {
                        std::wstring wide(description);
                        LocalFree(description);
                        t.label.assign(wide.begin(), wide.end());
                    }
                }
                // Only our own pipeline threads: suspending everything (the
                // window/OS threads) is intrusive and the driver's code
                // cannot be symbolized anyway.
                static const char *kWanted[] = {"GameThread", "Vu1Worker", "GsGpu", "GsFrontend"};
                bool wanted = t.label.rfind("Vu1Lane", 0) == 0;
                // PS2X_HOST_PROFILE_DRIVER=1: the graphics driver's own threads as
                // well, by module and id. Their functions have no names, but a few
                // places only, over and over, are a loop that waits for work.
                static const bool s_driver = std::getenv("PS2X_HOST_PROFILE_DRIVER") != nullptr;
                if (s_driver && !wanted)
                {
                    using NtQueryStartFn = LONG(WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
                    static const auto s_queryStart =
                        reinterpret_cast<NtQueryStartFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
                    void *start = nullptr;
                    uint64_t base = 0;
                    if (s_queryStart != nullptr)
                        s_queryStart(handle, 9u /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr);
                    const std::string module = start != nullptr ? profModuleOf(reinterpret_cast<uint64_t>(start), base) : std::string();
                    for (const char *driver : {"atio", "atig", "amd", "nvogl", "nvw", "ig"})
                        if (module.rfind(driver, 0) == 0)
                        {
                            wanted = true;
                            t.label = module + ":" + std::to_string(t.id);
                            break;
                        }
                }
                for (const char *name : kWanted)
                    wanted = wanted || t.label == name;
                // Under Wine a suspended GL thread can be mid X request, and
                // the X connection then times out: leave it alone there.
                static const bool s_wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
                if (s_wine && t.label == "GsGpu")
                    wanted = false;
                if (!wanted)
                {
                    CloseHandle(handle);
                    continue;
                }
                {
                    // TEB -> NT_TIB.StackBase, so the stack copy stays inside it.
                    struct BasicInformation
                    {
                        LONG exitStatus;
                        PVOID tebBase;
                        ULONG_PTR rest[4];
                    } info{};
                    using NtQueryInformationThreadFn = LONG(WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
                    static const auto s_query = reinterpret_cast<NtQueryInformationThreadFn>(
                        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
                    if (s_query && s_query(handle, 0 /* ThreadBasicInformation */, &info, sizeof(info), nullptr) >= 0 &&
                        info.tebBase != nullptr)
                        t.stackBase = *reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(info.tebBase) + 8);
                }
                if (t.stackBase == 0)
                {
                    CloseHandle(handle);
                    continue;
                }
                threads.push_back(std::move(t));
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
    }

    // One step up the stack of a thread that runs on: `stack` is a copy of what lay
    // at `stackAt` while it was suspended, registers are the values from then, in the
    // order the unwind codes number them (as in CONTEXT, from Rax). RtlVirtualUnwind
    // reads through every register a function may have used as its frame pointer, and
    // crashed the game when one no longer pointed anywhere; this reads the copy only.
    bool profCallerOf(uint64_t (&reg)[16], uint64_t &rip, bool top, const uint8_t *stack, uint64_t stackAt, size_t size)
    {
        auto read = [&](uint64_t address, uint64_t &value)
        {
            if (address < stackAt || address - stackAt + sizeof(value) > size)
                return false;
            std::memcpy(&value, stack + (address - stackAt), sizeof(value));
            return true;
        };
        constexpr int kRsp = 4;
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(rip, &imageBase, nullptr);
        if (function == nullptr && !top)
            return false; // only a function that calls nothing may be without unwind data
        const uint64_t offset = function != nullptr ? rip - (imageBase + function->BeginAddress) : 0u;
        bool whole = false; // of a chained entry all codes count
        for (int chain = 0; function != nullptr; ++chain)
        {
            if (chain == 8 || (function->UnwindData & 3u) != 0u)
                return false;
            const uint8_t *info = reinterpret_cast<const uint8_t *>(imageBase + function->UnwindData);
            const uint32_t flags = info[0] >> 3, prologue = info[1], count = info[2];
            const uint32_t frameRegister = info[3] & 15u, frameOffset = (info[3] >> 4) * 16u;
            const uint16_t *codes = reinterpret_cast<const uint16_t *>(info + 4);
            const uint64_t frame = frameRegister != 0u && (whole || offset >= prologue) ? reg[frameRegister] - frameOffset : reg[kRsp];
            for (uint32_t i = 0; i < count;)
            {
                const uint32_t at = codes[i] & 0xFFu, operation = (codes[i] >> 8) & 15u, value = codes[i] >> 12;
                const uint32_t next = i + 1u < count ? codes[i + 1u] : 0u;
                const uint32_t wide = next | (i + 2u < count ? static_cast<uint32_t>(codes[i + 2u]) << 16 : 0u);
                const bool ran = whole || at <= offset; // else the thread was still before it
                switch (operation)
                {
                case 0: // push
                    if (ran && !read(reg[kRsp], reg[value]))
                        return false;
                    if (ran)
                        reg[kRsp] += 8u;
                    i += 1u;
                    break;
                case 1: // large allocation
                    if (ran)
                        reg[kRsp] += value == 0u ? next * 8ull : wide;
                    i += value == 0u ? 2u : 3u;
                    break;
                case 2: // small allocation
                    if (ran)
                        reg[kRsp] += value * 8u + 8u;
                    i += 1u;
                    break;
                case 3: // frame pointer set
                    if (ran)
                        reg[kRsp] = reg[frameRegister] - frameOffset;
                    i += 1u;
                    break;
                case 4: // register stored
                    if (ran && !read(frame + next * 8ull, reg[value]))
                        return false;
                    i += 2u;
                    break;
                case 5:
                    if (ran && !read(frame + wide, reg[value]))
                        return false;
                    i += 3u;
                    break;
                case 6: // describes the epilogue
                case 8: // XMM register stored
                    i += 2u;
                    break;
                case 9:
                    i += 3u;
                    break;
                default: // interrupt frames
                    return false;
                }
            }
            if ((flags & 4u) == 0u)
                break;
            function = reinterpret_cast<PRUNTIME_FUNCTION>(const_cast<uint16_t *>(codes + ((count + 1u) & ~1u)));
            whole = true;
        }
        if (!read(reg[kRsp], rip))
            return false;
        reg[kRsp] += 8u;
        return rip != 0u && RtlLookupFunctionEntry(rip, &imageBase, nullptr) != nullptr;
    }

    void profLoop(std::string path)
    {
        constexpr size_t kDepth = 6;
        // PS2X_HOST_PROFILE_AFTER=<seconds>: leave out the start and the loading.
        if (const char *after = std::getenv("PS2X_HOST_PROFILE_AFTER"))
            std::this_thread::sleep_for(std::chrono::seconds(std::clamp(std::atoi(after), 0, 3600)));
        // key: thread label + frames; value: count. Frames as raw addresses.
        std::map<std::pair<std::string, std::vector<uint64_t>>, uint64_t> counts;
        std::map<std::string, uint64_t> totals;
        std::vector<ProfiledThread> threads;
        auto lastRefresh = std::chrono::steady_clock::now() - std::chrono::seconds(10);
        auto lastWrite = std::chrono::steady_clock::now();
        for (;;)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastRefresh > std::chrono::seconds(2))
            {
                profRefreshThreads(threads);
                lastRefresh = now;
            }
            for (ProfiledThread &t : threads)
            {
                // While the thread is suspended: registers and a copy of the
                // top of its stack, nothing else - no allocation, no unwind
                // table lookups (the thread may hold the heap or loader lock,
                // and waiting for it here would hang the process).
                static uint8_t s_stack[16 << 10];
                CONTEXT context{};
                context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                size_t copied = 0;
                static const bool s_dry = std::getenv("PS2X_HOST_PROFILE_DRY") != nullptr;
                if (s_dry)
                    continue;
                if (SuspendThread(t.handle) == static_cast<DWORD>(-1))
                    continue;
                const bool haveContext = GetThreadContext(t.handle, &context) != 0;
                if (haveContext && context.Rsp < t.stackBase)
                {
                    copied = static_cast<size_t>(std::min<uint64_t>(sizeof(s_stack), t.stackBase - context.Rsp));
                    std::memcpy(s_stack, reinterpret_cast<const void *>(context.Rsp), copied);
                }
                ResumeThread(t.handle);
                if (!haveContext)
                    continue;
                std::vector<uint64_t> frames;
                frames.reserve(kDepth);
                uint64_t registers[16];
                static_assert(offsetof(CONTEXT, R15) - offsetof(CONTEXT, Rax) == 15u * sizeof(uint64_t));
                std::memcpy(registers, &context.Rax, sizeof(registers));
                const uint64_t stackAt = context.Rsp;
                uint64_t rip = context.Rip;
                do
                    frames.push_back(rip);
                while (frames.size() < kDepth && profCallerOf(registers, rip, frames.size() == 1u, s_stack, stackAt, copied));
                if (!frames.empty())
                {
                    ++counts[{t.label, frames}];
                    ++totals[t.label];
                }
            }
            if (std::chrono::steady_clock::now() - lastWrite > std::chrono::seconds(10))
            {
                lastWrite = std::chrono::steady_clock::now();
                if (FILE *f = std::fopen(ps2x::narrow(path).c_str(), "w"))
                {
                    std::map<uint64_t, std::pair<std::string, uint64_t>> modules; // address -> (module, base)
                    for (auto &[name, total] : totals)
                        std::fprintf(f, "# thread %s samples %llu\n", name.c_str(), (unsigned long long)total);
                    for (auto &[key, count] : counts)
                    {
                        if (count < 2)
                            continue;
                        std::fprintf(f, "%llu\t%s", (unsigned long long)count, key.first.c_str());
                        for (uint64_t address : key.second)
                        {
                            uint64_t base = 0;
                            const std::string module = profModuleOf(address, base);
                            std::fprintf(f, "\t%s+0x%llx", module.c_str(), (unsigned long long)(address - base));
                        }
                        std::fprintf(f, "\n");
                    }
                    std::fclose(f);
                }
            }
            Sleep(0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

void ps2StartHostProfiler()
{
    const char *path = std::getenv("PS2X_HOST_PROFILE");
    if (path == nullptr || *path == 0)
        return;
    std::thread(profLoop, std::string(path)).detach();
}
#else
void ps2StartHostProfiler()
{
}
#endif

namespace
{
    struct ThreadRule
    {
        std::string name;
        std::string value;
    };

    std::vector<ThreadRule> threadRules(const char *variable)
    {
        std::vector<ThreadRule> rules;
        const char *text = std::getenv(variable);
        std::string all = text != nullptr ? text : "";
        for (size_t at = 0; at < all.size();)
        {
            const size_t end = std::min(all.find(';', at), all.size());
            const std::string rule = all.substr(at, end - at);
            const size_t equals = rule.find('=');
            if (equals != std::string::npos && equals != 0)
                rules.push_back({rule.substr(0, equals), rule.substr(equals + 1)});
            at = end + 1;
        }
        return rules;
    }

    // "0-1,4" -> bits 0, 1 and 4.
    uint64_t processorMask(const std::string &list)
    {
        uint64_t mask = 0;
        const char *p = list.c_str();
        while (*p != 0)
        {
            char *end = nullptr;
            const unsigned long first = std::strtoul(p, &end, 10);
            if (end == p)
                break;
            unsigned long last = first;
            if (*end == '-')
                last = std::strtoul(end + 1, &end, 10);
            for (unsigned long bit = first; bit <= last && bit < 64u; ++bit)
                mask |= 1ull << bit;
            p = *end == ',' ? end + 1 : end;
            if (p == end && *end != 0)
                break;
        }
        return mask;
    }

    const ThreadRule *ruleFor(const std::vector<ThreadRule> &rules, const std::string &label)
    {
        for (const ThreadRule &rule : rules)
            if (rule.name == "*" || label.find(rule.name) != std::string::npos)
                return &rule;
        return nullptr;
    }

    bool placeThread(uint64_t id, uint64_t mask)
    {
#if defined(_WIN32)
        HANDLE thread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, static_cast<DWORD>(id));
        if (thread == nullptr)
            return false;
        const bool done = SetThreadAffinityMask(thread, static_cast<DWORD_PTR>(mask)) != 0;
        CloseHandle(thread);
        return done;
#elif defined(__linux__)
        cpu_set_t set;
        CPU_ZERO(&set);
        for (int bit = 0; bit < 64; ++bit)
            if ((mask >> bit) & 1u)
                CPU_SET(bit, &set);
        return sched_setaffinity(static_cast<pid_t>(id), sizeof(set), &set) == 0;
#else
        return false;
#endif
    }

    bool prioritizeThread(uint64_t id, int priority)
    {
#if defined(_WIN32)
        HANDLE thread = OpenThread(THREAD_SET_INFORMATION, FALSE, static_cast<DWORD>(id));
        if (thread == nullptr)
            return false;
        const bool done = SetThreadPriority(thread, priority) != 0;
        CloseHandle(thread);
        return done;
#else
        (void)id;
        (void)priority;
        return false;
#endif
    }
}

void ps2StartThreadPlacement()
{
    std::vector<ThreadRule> cpus = threadRules("PS2X_THREAD_CPUS"), priorities = threadRules("PS2X_THREAD_PRIO");
    if (cpus.empty() && priorities.empty())
        return;
    std::thread(
        [cpus = std::move(cpus), priorities = std::move(priorities)]
        {
            ThreadNaming::SetCurrentThreadName("Placement");
            // By id and label: a thread is often named only after it was first seen.
            std::vector<std::pair<uint64_t, std::string>> placed;
            for (;;)
            {
                for (const Ps2ThreadCpu &thread : ps2ThreadCpuTicks())
                {
                    const std::pair<uint64_t, std::string> key{thread.id, thread.label};
                    if (std::find(placed.begin(), placed.end(), key) != placed.end())
                        continue;
                    placed.push_back(key);
                    if (const ThreadRule *rule = ruleFor(cpus, thread.label))
                        if (const uint64_t mask = processorMask(rule->value); mask != 0)
                            std::fprintf(stderr, "[threads] %s: processors %s%s\n", thread.label.c_str(), rule->value.c_str(),
                                         placeThread(thread.id, mask) ? "" : " - refused");
                    if (const ThreadRule *rule = ruleFor(priorities, thread.label))
                        std::fprintf(stderr, "[threads] %s: priority %s%s\n", thread.label.c_str(), rule->value.c_str(),
                                     prioritizeThread(thread.id, std::atoi(rule->value.c_str())) ? "" : " - refused");
                }
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        })
        .detach();
}
