#pragma once
// What differs between Windows and Linux for the setup window. No raylib in here:
// it and <windows.h> cannot be seen by one file.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace host
{
    std::string utf8(const std::filesystem::path &path);
    std::filesystem::path fromUtf8(const std::string &text);

    std::filesystem::path programFolder();
    std::filesystem::path downloadsFolder(); // empty if there is none

    // A program without a window, and the lines it prints.
    class Process
    {
    public:
        Process() = default;
        ~Process();
        Process(const Process &) = delete;
        Process &operator=(const Process &) = delete;

        bool start(const std::vector<std::string> &arguments, const std::filesystem::path &folder);
        std::vector<std::string> lines(); // those since the last call
        // True once, when it has ended and every line was handed out.
        bool ended(int &code);
        bool active() const { return m_active; }

    private:
        void deliver(std::string &pending, bool all);
        std::thread m_reader;
        std::mutex m_mutex;
        std::vector<std::string> m_lines;
        std::atomic<bool> m_done{false};
        int m_code = 0;
        bool m_active = false;
#if defined(_WIN32)
        void *m_process = nullptr, *m_pipe = nullptr;
#else
        int m_pid = -1, m_pipe = -1;
#endif
    };

    // The desktop's own window for choosing a file. False if there is none here.
    // `take` gives the answer once: true with an empty path means none was chosen.
    class FileDialog
    {
    public:
        bool open(const std::filesystem::path &folder);
        bool take(std::filesystem::path &chosen);
        bool busy() const { return m_busy; }

    private:
        bool m_busy = false;
#if defined(_WIN32)
        struct Shared
        {
            std::atomic<bool> done{false};
            std::filesystem::path chosen;
        };
        std::shared_ptr<Shared> m_shared;
#else
        Process m_process;
        std::string m_line;
#endif
    };

    std::vector<std::string> discDrives(); // "D:" or "/dev/sr0"
    void openFolder(const std::filesystem::path &folder);
    void letNextWindowTakeFront();
    // As a program that reads its arguments in the system's own letters can take it.
    std::string plainPath(const std::filesystem::path &path);

    // What a build needs from this system. On Windows nothing: it is fetched.
    struct Needs
    {
        bool known = false;           // the check has run
        std::string missing;          // names for the player, empty if all is there
        std::vector<std::string> install; // the program that installs it, empty if we do not know how
        std::string command;          // the same for a terminal
        std::string note;             // why it cannot be installed from here
    };
    // The script that prints one `missing <name>` line for each; empty on Windows.
    std::vector<std::string> needsCheck();
    Needs needsFrom(const std::vector<std::string> &lines);
}
