#include "setup_platform.h"

#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#include <shellapi.h>
#else
#include <climits>
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace host
{
    std::string utf8(const fs::path &path)
    {
        const std::u8string text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    }

    fs::path fromUtf8(const std::string &text) { return fs::path(std::u8string(text.begin(), text.end())); }

    void Process::deliver(std::string &pending, bool all)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        size_t from = 0;
        for (size_t end; (end = pending.find_first_of("\r\n", from)) != std::string::npos; from = end + 1)
            if (end > from)
                m_lines.push_back(pending.substr(from, end - from));
        pending.erase(0, from);
        if (all && !pending.empty())
            m_lines.push_back(std::exchange(pending, {}));
    }

    std::vector<std::string> Process::lines()
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return std::exchange(m_lines, {});
    }

    bool Process::ended(int &code)
    {
        if (!m_active || !m_done)
            return false;
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_lines.empty())
                return false;
        }
        m_reader.join();
        m_active = false;
        code = m_code;
        return true;
    }

#if defined(_WIN32)
    namespace
    {
        std::wstring wide(const std::string &text)
        {
            const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            std::wstring out(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
            return out;
        }

        // Quoted the way the C runtime takes it apart again.
        std::wstring quoted(const std::wstring &argument)
        {
            std::wstring out = L"\"";
            size_t slashes = 0;
            for (const wchar_t c : argument)
            {
                if (c == L'\\')
                {
                    ++slashes;
                    continue;
                }
                out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
                slashes = 0;
                out += c;
            }
            out.append(slashes * 2, L'\\');
            return out + L"\"";
        }
    }

    fs::path programFolder()
    {
        std::wstring buffer(32768, L'\0');
        const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        buffer.resize(n);
        return fs::path(buffer).parent_path();
    }

    fs::path downloadsFolder()
    {
        const wchar_t *home = _wgetenv(L"USERPROFILE");
        return home != nullptr ? fs::path(home) / L"Downloads" : fs::path();
    }

    bool Process::start(const std::vector<std::string> &arguments, const fs::path &folder)
    {
        if (m_active || arguments.empty())
            return false;
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE from = nullptr, to = nullptr;
        if (!CreatePipe(&from, &to, &inherit, 0))
            return false;
        SetHandleInformation(from, HANDLE_FLAG_INHERIT, 0);
        HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
        std::wstring command;
        for (const std::string &argument : arguments)
            command += (command.empty() ? L"" : L" ") + quoted(wide(argument));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = nothing;
        startup.hStdOutput = to;
        startup.hStdError = to;
        PROCESS_INFORMATION info{};
        const BOOL ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                       folder.empty() ? nullptr : folder.c_str(), &startup, &info);
        CloseHandle(to);
        if (nothing != INVALID_HANDLE_VALUE)
            CloseHandle(nothing);
        if (!ok)
        {
            CloseHandle(from);
            return false;
        }
        CloseHandle(info.hThread);
        m_process = info.hProcess;
        m_pipe = from;
        m_done = false;
        m_active = true;
        m_reader = std::thread([this]
                               {
            std::string pending;
            char buffer[4096];
            // To the program's end, not the pipe's: a helper it left behind can keep that open.
            for (;;)
            {
                DWORD waiting = 0;
                const bool open = PeekNamedPipe(m_pipe, nullptr, 0, nullptr, &waiting, nullptr) != 0;
                if (open && waiting > 0)
                {
                    DWORD n = 0;
                    if (ReadFile(m_pipe, buffer, sizeof(buffer), &n, nullptr) && n > 0)
                        pending.append(buffer, n), deliver(pending, false);
                    continue;
                }
                if (WaitForSingleObject(m_process, 50) == WAIT_OBJECT_0)
                {
                    if (open && PeekNamedPipe(m_pipe, nullptr, 0, nullptr, &waiting, nullptr) && waiting > 0)
                        continue;
                    break;
                }
            }
            deliver(pending, true);
            DWORD code = 1;
            GetExitCodeProcess(m_process, &code);
            CloseHandle(m_process);
            CloseHandle(m_pipe);
            m_code = static_cast<int>(code);
            m_done = true; });
        return true;
    }

    Process::~Process()
    {
        if (m_reader.joinable())
            m_reader.detach(); // only at the program's own end
    }

    bool FileDialog::open(const fs::path &folder)
    {
        if (m_busy)
            return true;
        m_busy = true;
        m_shared = std::make_shared<Shared>();
        const HWND owner = GetActiveWindow();
        std::thread([shared = m_shared, start = folder.wstring(), owner]
                    {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            std::wstring file(32768, L'\0');
            OPENFILENAMEW ask{};
            ask.lStructSize = sizeof(ask);
            ask.hwndOwner = owner;
            ask.lpstrFilter = L"Disc images (*.iso; *.bin; *.cue; *.chd)\0*.iso;*.bin;*.cue;*.chd\0All files\0*.*\0";
            ask.lpstrFile = file.data();
            ask.nMaxFile = static_cast<DWORD>(file.size());
            ask.lpstrInitialDir = start.empty() ? nullptr : start.c_str();
            ask.lpstrTitle = L"Choose your disc image";
            ask.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_EXPLORER;
            if (GetOpenFileNameW(&ask))
                shared->chosen = fs::path(file.c_str());
            CoUninitialize();
            shared->done = true; })
            .detach();
        return true;
    }

    bool FileDialog::take(fs::path &chosen)
    {
        if (!m_busy || !m_shared->done)
            return false;
        chosen = m_shared->chosen;
        m_busy = false;
        return true;
    }

    std::vector<std::string> discDrives()
    {
        std::vector<std::string> drives;
        for (char letter = 'A'; letter <= 'Z'; ++letter)
            if (GetDriveTypeA((std::string(1, letter) + ":\\").c_str()) == DRIVE_CDROM)
                drives.push_back(std::string(1, letter) + ":");
        return drives;
    }

    void openFolder(const fs::path &folder) { ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }
    void letNextWindowTakeFront() { AllowSetForegroundWindow(ASFW_ANY); }

    std::string plainPath(const fs::path &path)
    {
        const std::wstring text = path.wstring();
        BOOL lost = FALSE;
        WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, nullptr, 0, nullptr, GetACP() == CP_UTF8 ? nullptr : &lost);
        if (lost)
        {
            std::wstring brief(32768, L'\0');
            const DWORD n = GetShortPathNameW(text.c_str(), brief.data(), static_cast<DWORD>(brief.size()));
            if (n > 0 && n < brief.size())
                return utf8(fs::path(brief.substr(0, n)));
        }
        return utf8(path);
    }

    std::vector<std::string> needsCheck() { return {}; }
    Needs needsFrom(const std::vector<std::string> &)
    {
        Needs needs;
        needs.known = true;
        return needs;
    }
#else
    fs::path programFolder()
    {
        std::error_code ec;
        const fs::path self = fs::read_symlink("/proc/self/exe", ec);
        return ec ? fs::current_path(ec) : self.parent_path();
    }

    fs::path downloadsFolder()
    {
        const char *home = std::getenv("HOME");
        return home != nullptr ? fs::path(home) / "Downloads" : fs::path();
    }

    bool Process::start(const std::vector<std::string> &arguments, const fs::path &folder)
    {
        int ends[2];
        if (m_active || arguments.empty() || pipe2(ends, O_CLOEXEC) != 0)
            return false;
        std::vector<char *> list;
        for (const std::string &argument : arguments)
            list.push_back(const_cast<char *>(argument.c_str()));
        list.push_back(nullptr);
        const std::string at = folder.string();
        const pid_t pid = fork();
        if (pid < 0)
        {
            close(ends[0]), close(ends[1]);
            return false;
        }
        if (pid == 0)
        {
            if (!at.empty() && chdir(at.c_str()) != 0)
                _exit(126);
            const int nothing = ::open("/dev/null", O_RDONLY);
            dup2(nothing, 0), dup2(ends[1], 1), dup2(ends[1], 2);
            execvp(list[0], list.data());
            _exit(127);
        }
        close(ends[1]);
        fcntl(ends[0], F_SETFL, O_NONBLOCK);
        m_pid = pid;
        m_pipe = ends[0];
        m_done = false;
        m_active = true;
        m_reader = std::thread([this]
                               {
            std::string pending;
            char buffer[4096];
            int status = 0;
            bool over = false;
            // To the program's end, not the pipe's: a helper it left behind can keep that open.
            for (;;)
            {
                const ssize_t n = read(m_pipe, buffer, sizeof(buffer));
                if (n > 0)
                {
                    pending.append(buffer, static_cast<size_t>(n));
                    deliver(pending, false);
                    continue;
                }
                if (over)
                    break;
                if (waitpid(m_pid, &status, WNOHANG) == m_pid)
                    over = true; // once more round, for what it wrote last
                else
                    usleep(30000);
            }
            deliver(pending, true);
            close(m_pipe);
            m_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            m_done = true; });
        return true;
    }

    Process::~Process()
    {
        if (m_reader.joinable())
            m_reader.detach(); // only at the program's own end
    }

    namespace
    {
        std::string onPath(const std::string &name)
        {
            const char *path = std::getenv("PATH");
            std::string all = path != nullptr ? path : "/usr/bin:/bin";
            for (size_t from = 0; from <= all.size();)
            {
                const size_t end = std::min(all.find(':', from), all.size());
                const std::string file = all.substr(from, end - from) + "/" + name;
                if (access(file.c_str(), X_OK) == 0)
                    return file;
                from = end + 1;
            }
            return {};
        }
    }

    bool FileDialog::open(const fs::path &folder)
    {
        if (m_busy)
            return true;
        const char *desktop = std::getenv("XDG_CURRENT_DESKTOP");
        const bool kde = desktop != nullptr && std::string(desktop).find("KDE") != std::string::npos;
        const std::string start = (folder.empty() ? fs::path("/") : folder).string() + "/";
        for (const bool k : {kde, !kde})
        {
            if (onPath(k ? "kdialog" : "zenity").empty())
                continue;
            const std::vector<std::string> ask =
                k ? std::vector<std::string>{"kdialog", "--title", "Choose your disc image", "--getopenfilename", start,
                                             "*.iso *.ISO *.bin *.BIN *.cue *.CUE *.chd *.CHD|Disc images"}
                  : std::vector<std::string>{"zenity", "--file-selection", "--title=Choose your disc image", "--filename=" + start,
                                             "--file-filter=Disc images | *.iso *.ISO *.bin *.BIN *.cue *.CUE *.chd *.CHD",
                                             "--file-filter=All files | *"};
            m_line.clear();
            m_busy = m_process.start(ask, {});
            if (m_busy)
                return true;
        }
        return false;
    }

    bool FileDialog::take(fs::path &chosen)
    {
        if (!m_busy)
            return false;
        for (const std::string &line : m_process.lines())
            if (!line.empty() && line[0] == '/') // the toolkits print warnings too
                m_line = line;
        int code = 0;
        if (!m_process.ended(code))
            return false;
        chosen = code == 0 ? fs::path(m_line) : fs::path();
        m_busy = false;
        return true;
    }

    std::vector<std::string> discDrives()
    {
        std::vector<std::string> drives;
        std::error_code ec;
        for (int i = 0; i < 8; ++i)
            if (const std::string drive = "/dev/sr" + std::to_string(i); fs::exists(drive, ec))
                drives.push_back(drive);
        return drives;
    }

    void openFolder(const fs::path &folder)
    {
        const std::string at = folder.string();
        if (fork() == 0)
        {
            if (fork() == 0) // the desktop's, not ours to wait for
            {
                execlp("xdg-open", "xdg-open", at.c_str(), nullptr);
                _exit(127);
            }
            _exit(0);
        }
        wait(nullptr);
    }

    void letNextWindowTakeFront() {}
    std::string plainPath(const fs::path &path) { return path.string(); }

    std::vector<std::string> needsCheck()
    {
        // Looks only. A header counts as there when the compiler finds it.
        static const char *const kScript = R"(
need() { command -v "$1" >/dev/null 2>&1 || echo "missing $2"; }
need cmake CMake; need make make; need git git; need pkg-config pkg-config
command -v c++ >/dev/null 2>&1 && command -v cc >/dev/null 2>&1 || { echo "missing a C++ compiler"; exit 0; }
head() { printf '#include <%s>\n' "$1" | c++ -E -x c++ - >/dev/null 2>&1 || echo "missing $2"; }
head GL/gl.h OpenGL; head GL/glu.h GLU; head EGL/egl.h EGL; head X11/Xlib.h X11
head X11/extensions/Xrandr.h Xrandr; head X11/extensions/Xinerama.h Xinerama
head X11/Xcursor/Xcursor.h Xcursor; head X11/extensions/XInput2.h Xi
head alsa/asoundlib.h ALSA; head pulse/pulseaudio.h PulseAudio
command -v pkg-config >/dev/null 2>&1 && { pkg-config --exists libavcodec libavformat libavutil libswresample libswscale || echo "missing FFmpeg"; }
exit 0
)";
        return {"/bin/sh", "-c", kScript};
    }

    Needs needsFrom(const std::vector<std::string> &lines)
    {
        Needs needs;
        needs.known = true;
        for (const std::string &line : lines)
            if (line.rfind("missing ", 0) == 0)
                needs.missing += (needs.missing.empty() ? "" : ", ") + line.substr(8);
        if (needs.missing.empty())
            return needs;

        std::string system = " ";
        std::ifstream release("/etc/os-release");
        for (std::string line; std::getline(release, line);)
            if (line.rfind("ID=", 0) == 0 || line.rfind("ID_LIKE=", 0) == 0)
            {
                for (const char c : line.substr(line.find('=') + 1))
                    if (c != '"')
                        system += c;
                system += ' ';
            }
        const auto is = [&](const char *name) { return system.find(std::string(" ") + name + " ") != std::string::npos; };
        // The same lists as in README.release.txt.
        std::string install;
        if (is("debian") || is("ubuntu"))
            install = "apt-get install -y build-essential cmake ninja-build git libgl-dev libglu1-mesa-dev libegl-dev mesa-common-dev "
                      "libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libasound2-dev libpulse-dev pkg-config "
                      "libavcodec-dev libavformat-dev libavutil-dev libswresample-dev libswscale-dev";
        else if (is("fedora"))
            install = "dnf install -y gcc-c++ cmake ninja-build git mesa-libGL-devel mesa-libGLU-devel mesa-libEGL-devel libX11-devel "
                      "libXrandr-devel libXinerama-devel libXcursor-devel libXi-devel alsa-lib-devel pulseaudio-libs-devel pkgconf "
                      "ffmpeg-free-devel";
        else if (is("arch"))
            install = "pacman -S --needed --noconfirm base-devel cmake ninja git mesa glu libx11 libxrandr libxinerama libxcursor libxi "
                      "alsa-lib libpulse ffmpeg";
        std::error_code ec;
        if (is("steamos") || fs::exists("/run/ostree-booted", ec))
        {
            needs.note = "This system does not let programs be added to it. Build inside a container (Distrobox), or on another PC.";
            return needs;
        }
        if (install.empty())
        {
            needs.note = "Install them with your system's package manager; README.txt has the names for the common systems.";
            return needs;
        }
        needs.command = "sudo " + install;
        if (!onPath("pkexec").empty())
            needs.install = {"pkexec", "/bin/sh", "-c", (is("debian") || is("ubuntu") ? "apt-get update; " : "") + install};
        return needs;
    }
#endif
}
