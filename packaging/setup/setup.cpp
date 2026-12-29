// The setup window of a release: choose your disc image, build, play.
//
// It stands beside ps2x_build and lets that do everything, as RecompLauncher does;
// here is only the asking and the showing. The look is the game's own settings menu
// (setup_ui.cpp), with the art of the game this download is for.
#include "setup_platform.h"
#include "setup_ui.h"

#include "raylib.h"
#include "rlImGui.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    struct Game
    {
        const char *id, *name, *serial, *file, *picture;
    };
    constexpr Game kGames[] = {
        {"lcs", "Liberty City Stories", "SLUS-214.23", "SLUS_214.23", "home-sweet-home"},
        {"vcs", "Vice City Stories", "SLUS-215.90", "SLUS_215.90", "soldier"},
    };

    // ------------------------------------------------------------------ the disc

    enum class Disc { None, Right, Unread, Wrong };
    struct DiscCheck
    {
        Disc result = Disc::None;
        std::string text;
    };

    // The name of the disc's program, from the root folder of its ISO 9660 file
    // system; empty when this is no plain image (the build looks closer).
    std::string discProgram(const fs::path &image)
    {
        std::ifstream in(image, std::ios::binary);
        if (!in)
            return {};
        // 2048 bytes a sector, or raw ones (2352, with subcode 2448) with the data further in.
        for (const auto &[sector, skip] : {std::pair<uint64_t, uint64_t>{2048, 0}, {2352, 24}, {2352, 16}, {2448, 0}, {2448, 24}, {2448, 16}})
        {
            const auto read = [&](uint64_t number, unsigned char *to)
            {
                in.clear();
                in.seekg(static_cast<std::streamoff>(number * sector + skip));
                return static_cast<bool>(in.read(reinterpret_cast<char *>(to), 2048));
            };
            const auto word = [](const unsigned char *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
            unsigned char block[2048];
            if (!read(16, block) || std::memcmp(block + 1, "CD001", 5) != 0)
                continue;
            const uint32_t root = word(block + 156 + 2), bytes = std::min<uint32_t>(word(block + 156 + 10), 64 * 2048);
            for (uint32_t i = 0; i * 2048 < bytes && read(root + i, block); ++i)
                for (size_t at = 0; at + 33 < sizeof(block) && block[at] != 0; at += block[at])
                {
                    const size_t length = block[at + 32];
                    if (at + 33 + length > sizeof(block))
                        break;
                    std::string name(reinterpret_cast<char *>(block + at + 33), length);
                    name = name.substr(0, name.find(';'));
                    // SLUS_214.23, SLES_541.35 and their like
                    if (name.size() == 11 && name[0] == 'S' && name[4] == '_' && name[8] == '.')
                        return name;
                }
            return "?";
        }
        return {};
    }

    DiscCheck checkDisc(const fs::path &image, const Game &game)
    {
        std::error_code ec;
        if (image.empty())
            return {};
        if (!fs::exists(image, ec))
            return {Disc::Wrong, "This file is not there any more. Choose it again."};
        const std::string program = discProgram(image);
        if (program == game.file)
            return {Disc::Right, std::string("This is ") + game.name + ", the USA release (" + game.serial + ")."};
        if (program.empty())
            return {Disc::Unread, "This kind of image is checked at the start of the build."};
        for (const Game &other : kGames)
            if (program == other.file)
                return {Disc::Wrong, std::string("This is ") + other.name + ". This download builds " + game.name + "; the other game has its own."};
        if (program != "?")
            return {Disc::Wrong, "This disc is " + program + ". The build needs the USA release of " + game.name + ", " + game.serial + "."};
        return {Disc::Wrong, std::string("This is not a PlayStation 2 game disc. The build needs ") + game.name + ", " + game.serial + "."};
    }

    bool isImage(const fs::path &file)
    {
        std::string end = host::utf8(file.extension());
        for (char &c : end)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return end == ".iso" || end == ".bin" || end == ".cue" || end == ".chd";
    }

    // An image that is certainly this game, in one of the likely places.
    fs::path findDisc(const std::vector<fs::path> &folders, const Game &game)
    {
        std::error_code ec;
        for (const fs::path &folder : folders)
            if (!folder.empty())
                for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
                    if (std::error_code file; it->is_regular_file(file) && isImage(it->path()) && discProgram(it->path()) == game.file)
                        return it->path();
        return {};
    }

    // ------------------------------------------------------------ an older version

    fs::path gameFolder(const fs::path &home) { return home / "src" / "build" / "ps2xRuntime"; }

    bool hasFiles(const fs::path &folder)
    {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
            if (std::error_code file; it->is_regular_file(file))
                return true;
        return false;
    }

    // A new download unzips into a folder of its own. The last one of this game
    // beside it that was played, so that its saves can come along.
    fs::path findOlder(const fs::path &home, const Game &game)
    {
        std::error_code ec;
        fs::path found;
        fs::file_time_type latest{};
        // Unzipping often makes a folder in a folder, so one level more on both sides.
        std::vector<fs::path> candidates;
        const auto add = [&](const fs::path &folder, bool deeper, const auto &self) -> void
        {
            std::error_code e;
            for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied, e), end; !e && it != end; it.increment(e))
            {
                std::error_code file;
                if (!it->is_directory(file) || it->is_symlink(file))
                    continue;
                if (fs::exists(it->path() / "recomplauncher.json", file))
                    candidates.push_back(it->path());
                else if (deeper)
                    self(it->path(), false, self);
            }
        };
        add(home.parent_path(), true, add);
        if (const fs::path above = home.parent_path().parent_path(); home.parent_path().filename() == home.filename())
            add(above, true, add);
        for (const fs::path &folder : candidates)
        {
            if (fs::equivalent(folder, home, ec) || !fs::exists(folder / "src" / "build" / "disc" / game.file, ec) || !hasFiles(gameFolder(folder) / "mc0"))
                continue;
            const fs::file_time_type when = fs::last_write_time(gameFolder(folder) / "mc0", ec);
            if (found.empty() || when > latest)
                found = folder, latest = when;
        }
        return found;
    }

    // Copies, never moves, and never over anything that is here already.
    bool bringOver(const fs::path &from, const fs::path &to)
    {
        std::error_code ec;
        for (const char *name : {"mc0", "mc1", "config", "mods", "music"})
        {
            const fs::path source = gameFolder(from) / name;
            if (!fs::is_directory(source, ec))
                continue;
            for (fs::recursive_directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec))
            {
                const fs::path part = it->path().lexically_relative(source);
                const std::string first = host::utf8(*part.begin());
                if (std::string(name) == "config" && (first == "logs" || first == "vu_learn"))
                {
                    if (it->is_directory(ec))
                        it.disable_recursion_pending();
                    continue;
                }
                const fs::path target = gameFolder(to) / name / part;
                if (it->is_directory(ec))
                    fs::create_directories(target, ec);
                else
                {
                    fs::create_directories(target.parent_path(), ec);
                    fs::copy_file(it->path(), target, fs::copy_options::skip_existing, ec);
                }
                if (ec)
                    return false;
            }
            if (ec)
                return false;
        }
        return true;
    }

    // ----------------------------------------------------------------- the build

    // The engine's steps by its own names (builder::stepName), for people; `weight` is
    // about how much of the time each takes.
    struct Step
    {
        const char *engine, *name, *about;
        float weight;
    };
    constexpr Step kSteps[] = {
        {"Compiler", "Fetch the compiler", "About 200 MB, only the first time. It stays in this folder.", 10.0f},
        {"Tools", "Make the tools", "The programs that the next steps use.", 17.0f},
        {"Check the disc", "Check the disc", "Is it the right release?", 1.0f},
        {"Extract", "Copy the files off the disc", "Your own copy, into this folder.", 5.0f},
        {"Recompile", "Translate the game", "From PlayStation 2 code to C++.", 3.0f},
        {"Install", "Put it in place", "Beside the rest of the source.", 1.0f},
        {"Compile the port", "Compile the game", "The long one. Your PC is busy with it.", 60.0f},
        {"Learn the VU1 microprograms", "Compile the graphics programs", "For the console's vector unit.", 3.0f},
    };
#if defined(_WIN32)
    constexpr int kFirstStep = 0;
#else
    constexpr int kFirstStep = 1; // the system has the compiler
#endif
    constexpr int kStepCount = static_cast<int>(std::size(kSteps));

    enum class Work { None, Build, Play, Look, Install };

    struct App
    {
        const Game *game = &kGames[0];
        fs::path home, driver;
        bool complete = false; // the download is unpacked as a whole
        bool writable = true;

        fs::path image;
        DiscCheck disc;
        bool built = false, update = false;
        fs::path older; // an older version's folder with saves, while there are none here

        host::Process process;
        Work work = Work::None;
        bool stopping = false, started = false; // started: the game itself runs
        int step = -1;
        float part = 0.0f; // of the step
        double began = 0.0, took = 0.0;
        std::string note;    // what else the engine is at
        std::string problem; // why it did not finish
        std::string lastLine;
        std::deque<std::string> log;
        std::ofstream logFile;

        host::Needs needs;
        std::vector<std::string> needsLines;
        bool checkedNeeds = false;
        host::FileDialog dialog;
        std::vector<std::string> drives;

        int page = 0; // 0 setup, 1 help, 2 choosing a file in here
        int tab = 0;
        fs::path folder; // page 2
        double popup = -1.0;
        const char *popupHeading = "", *popupTitle = "", *popupText = "";
        bool quit = false;
        double copied = -10.0;

        bool busy() const { return work == Work::Build || work == Work::Play || work == Work::Install; }
    };

    fs::path stopFile(const App &app) { return app.home / ".stop-setup"; }
    fs::path logPath(const App &app) { return app.home / "setup-log.txt"; }

    void say(App &app, const std::string &line)
    {
        app.log.push_back(line);
        if (app.log.size() > 4000)
            app.log.pop_front();
        if (app.logFile)
            app.logFile << line << '\n';
    }

    void announce(App &app, const char *heading, const char *title, const char *text)
    {
        app.popup = GetTime();
        app.popupHeading = heading, app.popupTitle = title, app.popupText = text;
    }

    void look(App &app); // what Play would do

    bool begin(App &app, Work work, const std::vector<std::string> &arguments)
    {
        std::error_code ec;
        fs::remove(stopFile(app), ec);
        app.work = work;
        app.stopping = app.started = false;
        app.step = -1, app.part = 0.0f;
        app.began = GetTime();
        app.note.clear(), app.lastLine.clear();
        if (work == Work::Build || work == Work::Play || work == Work::Install)
        {
            app.problem.clear();
            app.log.clear();
            app.logFile.close();
            app.logFile.open(logPath(app), std::ios::trunc);
        }
        if (app.process.start(arguments, app.home))
            return true;
        app.work = Work::None;
        app.problem = "Could not start " + arguments[0] + ". Security software may have removed it: unzip the download again.";
        return false;
    }

    void build(App &app)
    {
        begin(app, Work::Build, {host::utf8(app.driver), "--prepare", "--game", host::plainPath(app.image), "--id", app.game->id, "--stop-file", ".stop-setup"});
    }

    void play(App &app)
    {
        host::letNextWindowTakeFront();
        begin(app, Work::Play, {host::utf8(app.driver), "--stop-file", ".stop-setup", "--play", "--",
                                host::plainPath(app.home / "src" / "build" / "disc" / app.game->file)});
    }

    void look(App &app)
    {
        app.built = app.update = false;
        begin(app, Work::Look, {host::utf8(app.driver), "--status"});
    }

    void stop(App &app)
    {
        app.stopping = true;
        std::ofstream(stopFile(app)) << "stop\n";
    }

    void chooseDisc(App &app, const fs::path &image)
    {
        app.image = image;
        app.disc = checkDisc(image, *app.game);
        app.problem.clear();
    }

    // How far a line of the compiler's says the step is: "[ 45%] ..." or "[12/246] ...".
    float partOf(const std::string &line)
    {
        int a = 0, b = 0;
        if (line.find("populate") != std::string::npos) // fetching a library: its own small count
            return -1.0f;
        if (std::sscanf(line.c_str(), "[%d%%]", &a) == 1 && line.find('%') < 6)
            return static_cast<float>(a) / 100.0f;
        if (std::sscanf(line.c_str(), "[%d/%d]", &a, &b) == 2 && b >= 30)
            return static_cast<float>(a) / static_cast<float>(b);
        return -1.0f;
    }

    void hear(App &app, const std::string &line)
    {
        if (app.work == Work::Look)
        {
            if (line == "built 1")
                app.built = true;
            else if (line.rfind("image ", 0) == 0 && line.size() > 6)
            {
                app.update = true;
                chooseDisc(app, host::fromUtf8(line.substr(6)));
            }
            return;
        }
        if (line.rfind("starting ", 0) == 0 && app.work == Work::Play)
        {
            app.started = true;
            return;
        }
        if (app.started)
            return; // the game keeps its own logs
        say(app, line);
        float fraction = 0.0f;
        int used = 0;
        if (std::sscanf(line.c_str(), "progress %f %n", &fraction, &used) == 1 && used > 0)
        {
            const std::string name = line.substr(static_cast<size_t>(used));
            for (int i = 0; i < kStepCount; ++i)
                if (name == kSteps[i].engine)
                    app.step = i, app.part = 0.0f, app.note.clear();
            if (app.step < 0 || name.rfind("Compiling the VU", 0) == 0)
                app.note = name;
            return;
        }
        if (const float part = partOf(line); part > app.part)
            app.part = std::min(part, 1.0f);
        if (line.rfind("error: ", 0) == 0)
            app.lastLine = line.substr(7);
        else if (app.lastLine.empty() && line.find("rror:") != std::string::npos)
            app.lastLine = line;
    }

    float progress(const App &app)
    {
        float all = 0.0f, done = 0.0f;
        for (int i = kFirstStep; i < kStepCount; ++i)
        {
            all += kSteps[i].weight;
            done += i < app.step ? kSteps[i].weight : i == app.step ? kSteps[i].weight * app.part : 0.0f;
        }
        return done / all;
    }

    std::string clock(double seconds)
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%d:%02d", static_cast<int>(seconds) / 60, static_cast<int>(seconds) % 60);
        return text;
    }

    void finish(App &app, int code)
    {
        const Work work = std::exchange(app.work, Work::None);
        app.took = GetTime() - app.began;
        std::error_code ec;
        fs::remove(stopFile(app), ec);
        app.logFile.flush();
        if (work == Work::Look)
            return;
        if (work == Work::Install)
        {
            app.checkedNeeds = false;
            if (code != 0)
                app.problem = code == 126 || code == 127 ? "Nothing was installed." : "Not everything could be installed. The Log tab has the reason.";
            return;
        }
        const bool stopped = app.stopping;
        const bool ran = app.started;
        look(app);
        if (stopped)
            app.problem = "Stopped. Build goes on where it was.";
        else if (work == Work::Play && ran)
        {
            if (code == 0)
                app.quit = true; // played, and closed as usual
            else
                app.problem = "The game ended with an error (" + std::to_string(code) + "). In the game, PC Options > Help can save a report.";
        }
        else if (code != 0)
            app.problem = app.lastLine.empty() ? "The build did not finish. The Log tab has the reason." : app.lastLine;
        else if (work == Work::Build)
            announce(app, "Ready to play", app.game->name, "Your game is built. Press Play.");
    }

    // ------------------------------------------------------------------- drawing

    void setupPage(App &app)
    {
        using namespace ps2menu;
        const bool working = app.work == Work::Build || (app.work == Work::Play && !app.started);
        if (!app.complete)
        {
            card(Mark::Problem, "Unzip the download first", "This program needs the files that came with it.", -1.0f);
            info("Unzip the whole download into a folder of its own, then open this program there.");
            return;
        }
        if (working && (app.step >= 0 || app.work == Work::Build))
        {
            char percent[16];
            const float done = progress(app);
            std::snprintf(percent, sizeof(percent), "%d", static_cast<int>(done * 100.0f));
            const std::string title = app.stopping ? "Stopping" : "Building";
            const std::string right = std::string(percent) + "%   " + clock(GetTime() - app.began);
            card(Mark::Work, title.c_str(), "Usually 5 to 20 minutes. You can use your PC meanwhile.", done, right.c_str());
            for (int i = kFirstStep; i < kStepCount; ++i)
            {
                char part[16] = "";
                if (i == app.step && app.part > 0.0f)
                    std::snprintf(part, sizeof(part), "%d%%", static_cast<int>(app.part * 100.0f));
                line(i < app.step ? State::Done : i == app.step ? State::Now : State::Waiting, kSteps[i].name,
                     i == app.step && app.part >= 0.99f && kSteps[i].weight > 50.0f ? "Joining all of it into one program. This last part takes a few minutes."
                                                                                    : kSteps[i].about,
                     part);
            }
            return;
        }
        if (app.work == Work::Play)
        {
            card(Mark::Work, "Starting", app.note.empty() ? "The game opens in a moment." : "Compiling graphics programs met while playing. About a minute.", -1.0f);
            return;
        }
        if (app.work == Work::Install)
        {
            card(Mark::Work, "Installing", "Your system may ask for your password.", -1.0f, clock(GetTime() - app.began).c_str());
            if (!app.log.empty())
                info("%s", app.log.back().c_str());
            return;
        }

        const bool stopped = app.problem.rfind("Stopped", 0) == 0;
        if (!app.problem.empty() && !stopped)
            card(Mark::Problem, "That did not work", app.problem.c_str(), -1.0f);
        else if (app.built)
            card(Mark::Ready, "Ready to play", "Your game is built. Choose Play.", -1.0f);
        else if (app.update)
            card(Mark::Disc, "New version", "Choose Build to bring your game up to date. Saves and settings stay.", -1.0f);
        else if (app.needs.known && !app.needs.missing.empty())
            card(Mark::Problem, "Something is missing", "Your system needs a few more tools first: see the list below.", -1.0f);
        else if (app.disc.result == Disc::Right || app.disc.result == Disc::Unread)
            card(Mark::Disc, "Ready to build", stopped ? app.problem.c_str() : "Choose Build. It usually takes 5 to 20 minutes.", -1.0f);
        else
            card(Mark::Disc, "Choose your disc image", "The game is made here, on your PC, from your own copy.", -1.0f);

        section("Your disc");
        const std::string name = app.image.empty() ? "Choose..." : host::utf8(app.image.has_filename() ? app.image.filename() : app.image);
        if (action("Disc image", name.c_str()))
        {
            fs::path start = app.image.has_parent_path() ? app.image.parent_path() : host::downloadsFolder();
            std::error_code ec;
            if (!fs::is_directory(start, ec))
                start = app.home;
            // A second click while the desktop's window is asked for: it may never have come.
            if (app.dialog.busy() || !app.dialog.open(start))
                app.folder = start, app.page = 2;
        }
        help(app.dialog.busy() ? "No window to choose a file in? Choose this again for a list in here."
                               : "Your own copy of the game as a file: .iso, .bin, .cue or .chd. You can also drop it on this window.");
        for (const std::string &drive : app.drives)
        {
            if (action(("Read the disc in " + drive).c_str()))
                chooseDisc(app, host::fromUtf8(drive));
            help("A PlayStation 2 DVD in this PC's own drive. Reading it takes about 17 minutes more.");
        }
        if (app.disc.result == Disc::Wrong)
            warn("%s", app.disc.text.c_str());
        else if (app.disc.result != Disc::None)
            info("%s", app.disc.text.c_str());

        if (!app.older.empty())
        {
            section("Your older version");
            if (action("Bring its saves and settings here", host::utf8(app.older.filename()).c_str()))
            {
                if (bringOver(app.older, app.home))
                    announce(app, "Done", "Saves and settings are here", "The older folder stays as it was.");
                else
                    app.problem = "Not everything could be copied from " + host::utf8(app.older) + ".";
                app.older.clear();
            }
            help("Copies the memory card, settings, achievements and mods. The older folder stays as it was; you can delete it later.");
        }

        section("This PC");
        if (!app.writable)
            warn("Files cannot be written in this folder. Move it, for example into your Documents or Games folder.");
        std::error_code ec;
        const fs::space_info space = fs::space(app.home, ec);
        if (!ec)
        {
            char text[64];
            std::snprintf(text, sizeof(text), "%.0f GB free", static_cast<double>(space.available) / 1e9);
            const bool enough = app.built || space.available > 6000000000ull;
            line(enough ? State::Done : State::Problem, "Room on the drive", "The build needs about 6 GB in this folder.", text);
        }
#if defined(_WIN32)
        line(State::Done, "Compiler", "The first build fetches it (about 200 MB). Nothing is installed on your system.");
        if (app.home.native().size() > 110)
            warn("This folder's name is very long, and Windows may refuse files in it. Move it somewhere shorter, like C:\\Games.");
#else
        if (!app.needs.known)
            line(State::Now, "Build tools", "Looking for them.");
        else if (app.needs.missing.empty())
            line(State::Done, "Build tools", "Everything the build needs is there.");
        else
        {
            line(State::Problem, "Build tools", "Something is missing.");
            warn("Missing: %s.", app.needs.missing.c_str());
            if (!app.needs.note.empty())
                info("%s", app.needs.note.c_str());
            if (!app.needs.install.empty())
            {
                if (action("Install what is missing"))
                    begin(app, Work::Install, app.needs.install);
                help("Your system's own package manager installs them. It asks for your password.");
            }
            if (!app.needs.command.empty())
            {
                if (action("Copy the command instead", GetTime() - app.copied < 2.0 ? "Copied" : nullptr))
                    SetClipboardText(app.needs.command.c_str()), app.copied = GetTime();
                help("For those who would rather do it in a terminal.");
            }
            if (action("Look again"))
                app.checkedNeeds = false;
        }
#endif
        if (app.built)
        {
            section("More");
            if (action("Build again") && app.disc.result != Disc::Wrong)
            {
                if (app.disc.result == Disc::None)
                    chooseDisc(app, app.home / "src" / "build" / "disc"); // the files are here already
                build(app);
            }
            help("Only needed if something is wrong with the build. Saves and settings stay.");
            if (action("Open the game's folder"))
                host::openFolder(app.home / "src" / "build" / "ps2xRuntime");
            help("Saves are in mc0, settings in config.");
        }
    }

    void logPage(App &app)
    {
        ps2menu::beginPlain("##log");
        if (app.log.empty())
            ImGui::TextDisabled("Nothing yet.");
        // The newest first: what matters is at the top.
        ImGui::PushTextWrapPos(0.0f);
        const size_t shown = std::min<size_t>(app.log.size(), 200);
        for (size_t i = 0; i < shown; ++i)
            ImGui::TextUnformatted(app.log[app.log.size() - 1 - i].c_str());
        ImGui::PopTextWrapPos();
        ps2menu::endPlain();
        if (!app.log.empty())
            ps2menu::info("The whole log is setup-log.txt, beside this program.");
    }

    void helpPage(App &app)
    {
        using namespace ps2menu;
        section("How it works");
        info("1. Choose your disc image: your own USA copy of %s (%s).", app.game->name, app.game->serial);
        info("2. Choose Build. The game is compiled on this PC. No game files come with the download.");
        info("3. Choose Play. Next time, open this program and choose Play.");
        section("Updates");
        info("Unzip the new download next to this folder and open the program in it. It offers to bring your saves and settings along.");
        section("Good to know");
        info("The game's settings are in its pause menu: Display and PC > PC Options.");
        info("You can stop a build and go on later. It keeps what is done.");
        info("Reading .chd, .iso, .bin and .cue images all works. Only the USA releases can be built.");
        if (action("Open this folder"))
            host::openFolder(app.home);
    }

    // Without a file window of the desktop's: folders and images as rows.
    void browsePage(App &app)
    {
        using namespace ps2menu;
        section("Choose your disc image", host::utf8(app.folder).c_str());
        if (app.folder.has_parent_path() && app.folder != app.folder.root_path() && action("Up one folder"))
        {
            app.folder = app.folder.parent_path();
            return;
        }
        std::vector<fs::path> folders, images;
        std::error_code ec;
        for (fs::directory_iterator it(app.folder, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code file;
            if (host::utf8(it->path().filename()).rfind(".", 0) == 0)
                continue;
            if (it->is_directory(file))
                folders.push_back(it->path());
            else if (isImage(it->path()))
                images.push_back(it->path());
        }
        std::sort(folders.begin(), folders.end()), std::sort(images.begin(), images.end());
        for (const fs::path &image : images)
            if (action(host::utf8(image.filename()).c_str(), "Disc image"))
            {
                chooseDisc(app, image);
                app.page = 0;
                return;
            }
        for (const fs::path &folder : folders)
            if (action((host::utf8(folder.filename()) + "/").c_str()))
            {
                app.folder = folder;
                return;
            }
        if (images.empty() && folders.empty())
            info("Nothing here.");
    }

    bool canBuild(const App &app)
    {
        return app.complete && app.writable && app.work == Work::None && (app.disc.result == Disc::Right || app.disc.result == Disc::Unread) &&
               app.needs.known && app.needs.missing.empty();
    }

    void draw(App &app)
    {
        using namespace ps2menu;
        ps2menu::begin(true);
        const bool building = app.work == Work::Build || (app.work == Work::Play && !app.started && app.step >= 0);
        const char *first = building ? "Stop" : app.built ? "Play" : "Build";
        const char *const entries[] = {first, "Setup", "Help", "Quit"};
        const int chosen = list(entries, 4, app.page == 1 ? 2 : 1);
        const char *idle = "Point at something to read what it does.";
        if (app.page == 1)
        {
            const char *const tabs[] = {"Help"};
            ps2menu::tabs(tabs, 1, 0);
            beginRows("help"), helpPage(app), endRows();
        }
        else if (app.page == 2)
        {
            const char *const tabs[] = {"Setup"};
            ps2menu::tabs(tabs, 1, 0);
            beginRows(host::utf8(app.folder).c_str()), browsePage(app), endRows();
            idle = "Esc: back without choosing.";
        }
        else
        {
            const char *const tabs[] = {"Setup", "Log"};
            app.tab = ps2menu::tabs(tabs, 2, app.tab);
            beginRows(app.tab == 1 ? "log" : building ? "building" : "setup");
            app.tab == 1 ? logPage(app) : setupPage(app);
            endRows();
            if (building)
                idle = "You can stop and go on later: what is done stays done.";
        }
        helpStrip(idle);
        end();
        if (app.popup >= 0.0 && GetTime() - app.popup < 8.0)
            achievementPopup(0, app.popupTitle, app.popupText, app.game->picture, 0, GetTime() - app.popup, 8.0, app.popupHeading);

        if (chosen == 0)
        {
            app.page = 0, app.tab = 0;
            if (building)
                stop(app);
            else if (app.built && app.work == Work::None)
                play(app);
            else if (canBuild(app))
                build(app);
            else if (app.work == Work::None && app.complete)
                announce(app, "Not yet", app.disc.result == Disc::Right || app.disc.result == Disc::Unread ? "Something is missing" : "Choose your disc image first",
                         "See the list at the right.");
        }
        else if (chosen == 1)
            app.page = 0, app.tab = 0;
        else if (chosen == 2)
            app.page = 1;
        else if (chosen == 3)
            app.quit = true;
    }

    // --------------------------------------------------------------------- start

    void openUp(App &app)
    {
        app.home = host::programFolder();
#if defined(_WIN32)
        app.driver = app.home / "ps2x_build.exe";
#else
        app.driver = app.home / "ps2x_build";
#endif
        std::error_code ec;
        app.complete = fs::exists(app.driver, ec) && fs::exists(app.home / "src" / "games", ec);
        // Which game this download is for: as its manifest tells RecompLauncher.
        std::ifstream manifest(app.home / "recomplauncher.json");
        const std::string text((std::istreambuf_iterator<char>(manifest)), {});
        for (const Game &game : kGames)
            if (text.find(std::string("\"--id\", \"") + game.id + "\"") != std::string::npos)
                app.game = &game;
        ps2menu::useGameFolder(app.home / "src" / "games" / app.game->id);
        if (!app.complete)
            return;
        {
            std::ofstream test(stopFile(app));
            app.writable = static_cast<bool>(test << "test" << std::flush);
        }
        fs::remove(stopFile(app), ec);
        if (!hasFiles(gameFolder(app.home) / "mc0"))
            app.older = findOlder(app.home, *app.game);
        app.drives = host::discDrives();
        chooseDisc(app, findDisc({app.home, app.home.parent_path(), host::downloadsFolder()}, *app.game));
    }
}

int main()
{
    App app;
    openUp(app);
    const auto variable = [](const char *name) { const char *v = std::getenv(name); return std::string(v != nullptr ? v : ""); };
    // For tests: a disc image, "build", "play" or "build,play" by itself, and pictures of the window.
    const std::string testImage = variable("PS2X_SETUP_IMAGE"), shots = variable("PS2X_SETUP_SHOTS");
    std::string testDo = variable("PS2X_SETUP_DO");
    double testStop = std::atof(variable("PS2X_SETUP_STOP_AFTER").c_str()); // seconds into the first build

    SetTraceLogLevel(LOG_WARNING);
    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_MSAA_4X_HINT | FLAG_VSYNC_HINT | FLAG_WINDOW_HIDDEN);
    InitWindow(1180, 664, TextFormat("%s - setup", app.game->name));
    if (!IsWindowReady())
        return 1;
    {
        // About two thirds of the screen, whatever its size.
        const int monitor = GetCurrentMonitor(), mw = GetMonitorWidth(monitor), mh = GetMonitorHeight(monitor);
        if (mw > 0 && mh > 0)
        {
            const int h = std::clamp(mh * 2 / 3, 480, 1440), w = std::min(h * 16 / 9, mw * 9 / 10);
            SetWindowSize(w, h);
            const Vector2 at = GetMonitorPosition(monitor);
            SetWindowPosition(static_cast<int>(at.x) + (mw - w) / 2, static_cast<int>(at.y) + (mh - h) / 2);
        }
        SetWindowMinSize(720, 440);
    }
    const bool hidden = std::getenv("PS2X_HIDDEN_WINDOW") != nullptr;
    if (!hidden)
        ClearWindowState(FLAG_WINDOW_HIDDEN);
    SetExitKey(KEY_NULL);
    Image icon = LoadImage((host::utf8(app.home / "src" / "games" / app.game->id / "achievements" / app.game->picture) + ".png").c_str());
    if (icon.data != nullptr)
    {
        ImageFormat(&icon, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        SetWindowIcon(icon);
        UnloadImage(icon);
    }
    rlImGuiSetup(true);
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    ps2menu::initialize();
    ps2menu::focusList(true);
    if (!testImage.empty())
        chooseDisc(app, host::fromUtf8(testImage));
    if (app.complete)
        look(app);

    host::Process checking; // of the build tools, beside whatever else runs
    double closeAsked = -1.0, shotAt = 0.0;
    int shot = 0;
    bool away = false;
    while (true)
    {
        if (WindowShouldClose())
            app.quit = true;
        for (const std::string &line : app.process.lines())
            hear(app, line);
        if (int code = 0; app.process.ended(code))
            finish(app, code);

        if (app.quit)
        {
            // A build is told to end first: its compiler must not run on alone.
            if (!app.process.active() || app.started || app.work == Work::Look || app.work == Work::Install)
                break;
            if (closeAsked < 0.0)
                stop(app), closeAsked = GetTime();
            else if (GetTime() - closeAsked > 15.0)
                break;
        }

        if (!app.checkedNeeds && !checking.active())
        {
            app.checkedNeeds = true;
            app.needs = {}, app.needsLines.clear();
            const std::vector<std::string> check = host::needsCheck();
            if (check.empty() || !checking.start(check, {}))
                app.needs = host::needsFrom({});
        }
        for (const std::string &line : checking.lines())
            app.needsLines.push_back(line);
        if (int code = 0; checking.ended(code))
            app.needs = host::needsFrom(app.needsLines);

        if (fs::path chosen; app.dialog.take(chosen) && !chosen.empty() && !app.busy())
            chooseDisc(app, chosen);
        if (IsFileDropped())
        {
            const FilePathList files = LoadDroppedFiles();
            if (files.count > 0 && !app.busy())
                chooseDisc(app, host::fromUtf8(files.paths[0])), app.page = 0, app.tab = 0;
            UnloadDroppedFiles(files);
        }

        if (app.work == Work::None && !app.quit && app.needs.known && !testDo.empty())
        {
            const std::string now = testDo.substr(0, testDo.find(','));
            testDo.erase(0, std::min(testDo.size(), now.size() + 1));
            if (now == "build" && canBuild(app))
                build(app);
            else if (now == "play" && app.built)
                play(app);
            else
                std::fprintf(stderr, "[setup] cannot %s: %s %s\n", now.c_str(), app.disc.text.c_str(), app.problem.c_str());
        }

        if (testStop > 0.0 && app.work == Work::Build && GetTime() - app.began > testStop)
            testStop = 0.0, stop(app);

        // Out of the way while the game runs.
        if (app.started != away && !hidden)
            app.started ? SetWindowState(FLAG_WINDOW_HIDDEN) : ClearWindowState(FLAG_WINDOW_HIDDEN);
        away = app.started;
        if (away)
        {
            PollInputEvents();
            WaitTime(0.1);
            continue;
        }

        if (IsKeyPressed(KEY_ESCAPE) && !ImGui::GetIO().WantTextInput)
            app.page = 0;
        SetTargetFPS(app.work == Work::Build && !IsWindowFocused() ? 10 : 60);
        ps2menu::feedStick(IsGamepadAvailable(0) ? 0 : -1);
        BeginDrawing();
        ClearBackground(BLACK);
        rlImGuiBegin();
        draw(app);
        rlImGuiEnd();
        if (!shots.empty() && GetTime() >= shotAt)
        {
            shotAt = GetTime() + (shot < 3 ? 1.0 : 10.0);
            Image picture = LoadImageFromScreen();
            ExportImage(picture, TextFormat("%s-%03d.png", shots.c_str(), shot++));
            UnloadImage(picture);
        }
        EndDrawing();
    }
    std::error_code ec;
    if (!app.process.active())
        fs::remove(stopFile(app), ec);
    ps2menu::shutdown();
    rlImGuiShutdown();
    CloseWindow();
    std::fflush(nullptr);
    std::_Exit(0); // a program that still runs keeps its reader's thread
}
