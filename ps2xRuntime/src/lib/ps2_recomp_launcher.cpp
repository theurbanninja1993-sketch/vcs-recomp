#include "runtime/ps2_recomp_launcher.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace
{
#if defined(_WIN32)
    using Connection = HANDLE;
    const Connection kNone = INVALID_HANDLE_VALUE;
#else
    using Connection = int;
    constexpr Connection kNone = -1;
#endif
    constexpr size_t kMaxWaiting = 1024;       // lines kept while the launcher is away
    constexpr size_t kMaxLine = 1024 * 1024;   // a longer answer is not one of its messages

    std::string s_address; // empty: not started by RecompLauncher
    std::string s_hello;
    Connection s_connection = kNone;
    std::deque<std::string> s_waiting; // whole lines, oldest first
    size_t s_sent = 0;                 // of the oldest one
    std::string s_received;
    bool s_skipping = false; // inside an overlong line
    bool s_quiet = false;
    uint64_t s_frame = 0;
    std::chrono::steady_clock::time_point s_nextTry{};

    std::string quoted(const std::string &text)
    {
        std::string out = "\"";
        for (const char c : text)
        {
            if (c == '"' || c == '\\')
                out += '\\';
            if (static_cast<unsigned char>(c) >= 0x20u)
                out += c;
        }
        return out + "\"";
    }

    Connection openConnection()
    {
#if defined(_WIN32)
        const std::string prefix = "\\\\.\\pipe\\";
        const std::string path = s_address.compare(0, prefix.size(), prefix) == 0 ? s_address : prefix + s_address;
        const HANDLE pipe = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE)
        {
            DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT; // a full pipe must not hold the game up
            if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr))
            {
                CloseHandle(pipe);
                return kNone;
            }
        }
        return pipe;
#else
        sockaddr_un address{};
        if (s_address.size() >= sizeof address.sun_path)
            return kNone;
        const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0)
            return kNone;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, s_address.c_str(), s_address.size() + 1);
        if (connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address) != 0)
        {
            close(fd);
            return kNone;
        }
        return fd;
#endif
    }

    void closeConnection()
    {
        if (s_connection == kNone)
            return;
#if defined(_WIN32)
        CloseHandle(s_connection);
#else
        close(s_connection);
#endif
        s_connection = kNone;
        s_sent = 0; // a line cut short goes again, whole
        s_received.clear();
        s_skipping = false;
        s_quiet = false; // the port shows its own again until told otherwise
        std::fprintf(stderr, "[launcher] connection to RecompLauncher lost; looking for it again\n");
    }

    // Bytes moved, 0 when that would mean waiting, -1 when the connection is gone.
    long sendSome(const char *data, size_t size)
    {
#if defined(_WIN32)
        DWORD done = 0;
        return WriteFile(s_connection, data, static_cast<DWORD>(size), &done, nullptr) ? static_cast<long>(done) : -1;
#else
        const ssize_t done = send(s_connection, data, size, MSG_NOSIGNAL);
        if (done >= 0)
            return static_cast<long>(done);
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
#endif
    }

    long receiveSome(char *data, size_t size)
    {
#if defined(_WIN32)
        DWORD ready = 0, done = 0;
        if (!PeekNamedPipe(s_connection, nullptr, 0, nullptr, &ready, nullptr))
            return -1;
        if (ready == 0)
            return 0;
        if (!ReadFile(s_connection, data, ready < size ? ready : static_cast<DWORD>(size), &done, nullptr))
            return -1;
        return static_cast<long>(done);
#else
        const ssize_t done = recv(s_connection, data, size, 0);
        if (done > 0)
            return static_cast<long>(done);
        if (done == 0)
            return -1;
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
#endif
    }

    // The value of the message's own "t" field: a string directly inside the outermost
    // braces, wherever it stands. Nothing else of an answer matters to an events game.
    std::string messageType(const std::string &line)
    {
        int depth = 0;
        for (size_t i = 0; i < line.size(); ++i)
        {
            const char c = line[i];
            if (c == '{' || c == '[')
                ++depth;
            else if (c == '}' || c == ']')
                --depth;
            else if (c == '"')
            {
                const size_t start = ++i;
                while (i < line.size() && line[i] != '"')
                    i += line[i] == '\\' ? 2 : 1;
                if (depth != 1 || i != start + 1 || line[start] != 't')
                    continue;
                size_t at = line.find_first_not_of(" \t", i + 1);
                if (at == std::string::npos || line[at] != ':')
                    continue;
                at = line.find_first_not_of(" \t", at + 1);
                if (at == std::string::npos || line[at] != '"')
                    return {};
                const size_t end = line.find('"', at + 1);
                return end == std::string::npos ? std::string{} : line.substr(at + 1, end - at - 1);
            }
        }
        return {};
    }

    void readAnswers()
    {
        char buffer[4096];
        for (int i = 0; i < 16 && s_connection != kNone; ++i) // the rest next frame
        {
            const long got = receiveSome(buffer, sizeof buffer);
            if (got < 0)
                closeConnection();
            if (got <= 0)
                return;
            for (long at = 0; at < got; ++at)
            {
                if (buffer[at] != '\n')
                {
                    if (!s_skipping)
                        s_received += buffer[at];
                    if (s_received.size() > kMaxLine)
                    {
                        s_received.clear();
                        s_skipping = true;
                    }
                    continue;
                }
                // "list" holds memory rules, which an events game has none of, and
                // "peek" is for games that offered their memory, which this one does not.
                if (!s_skipping && messageType(s_received) == "quiet" && !std::exchange(s_quiet, true))
                    std::fprintf(stderr, "[launcher] RecompLauncher shows the unlocks\n");
                s_received.clear();
                s_skipping = false;
            }
        }
    }

    void sendWaiting()
    {
        while (s_connection != kNone && !s_waiting.empty())
        {
            const std::string &line = s_waiting.front();
            const long done = sendSome(line.data() + s_sent, line.size() - s_sent);
            if (done < 0)
                closeConnection();
            if (done <= 0)
                return;
            s_sent += static_cast<size_t>(done);
            if (s_sent == line.size())
            {
                s_waiting.pop_front();
                s_sent = 0;
            }
        }
    }

    void say(const std::string &json)
    {
        if (s_address.empty())
            return;
        if (s_waiting.size() < kMaxWaiting)
            s_waiting.push_back(json + "\n");
        sendWaiting();
    }

    std::string frameField() { return ",\"frame\":" + std::to_string(s_frame); }
}

void ps2LauncherStart(const std::string &game, const std::string &version)
{
    const char *session = std::getenv("RL_SESSION");
    if (session == nullptr || session[0] == '\0' || !s_address.empty())
        return;
    s_address = session;
    s_hello = "{\"t\":\"hello\",\"sdk\":1,\"console\":\"\",\"memory\":false";
    if (!game.empty())
        s_hello += ",\"game\":" + quoted(game);
    if (!version.empty())
        s_hello += ",\"version\":" + quoted(version);
    s_hello += "}\n";
    ps2LauncherFrame();
}

void ps2LauncherFrame()
{
    if (s_address.empty())
        return;
    ++s_frame;
    if (s_connection == kNone)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now < s_nextTry)
            return;
        s_nextTry = now + std::chrono::seconds(2);
        s_connection = openConnection();
        if (s_connection == kNone)
            return;
        // Every connection starts with hello, ahead of what waited for it. One that
        // was itself cut short is still at the front.
        if (s_waiting.empty() || s_waiting.front() != s_hello)
            s_waiting.push_front(s_hello);
        std::fprintf(stderr, "[launcher] connected to RecompLauncher\n");
    }
    sendWaiting();
    if (s_connection != kNone)
        readAnswers();
}

void ps2LauncherEvent(const std::string &name, bool earlier)
{
    if (!name.empty())
        say("{\"t\":\"event\",\"name\":" + quoted(name) + (earlier ? ",\"earlier\":true" : "") + frameField() + "}");
}

void ps2LauncherSaveLoaded() { say("{\"t\":\"save_loaded\"" + frameField() + "}"); }
void ps2LauncherCasual(const std::string &reason) { say("{\"t\":\"casual\",\"reason\":" + quoted(reason) + "}"); }
bool ps2LauncherShowsUnlocks() { return s_quiet && s_connection != kNone; }
