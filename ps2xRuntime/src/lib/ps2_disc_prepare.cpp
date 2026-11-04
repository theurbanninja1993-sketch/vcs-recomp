#include "runtime/ps2_disc_prepare.h"
#include "runtime/ps2_platform.h"

#include "ps2x_iso9660.h"

#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

namespace
{
    struct Options
    {
        std::string image;
        std::string outDir;
        bool check = false; // --check: open and identify the image, write nothing
    };

    // `--prepare --game <image> [--out <dir>] [--check]`, and the image may also
    // be given as the first positional argument.
    bool parseOptions(int argc, char **argv, Options &options)
    {
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i] ? argv[i] : "";
            if (arg == "--prepare")
                continue;
            if (arg == "--check")
            {
                options.check = true;
                continue;
            }
            if ((arg == "--game" || arg == "--iso" || arg == "--image") && i + 1 < argc)
            {
                options.image = argv[++i] ? argv[i] : "";
                continue;
            }
            if (arg == "--out" && i + 1 < argc)
            {
                options.outDir = argv[++i] ? argv[i] : "";
                continue;
            }
            if (!arg.empty() && arg[0] != '-' && options.image.empty())
                options.image = arg;
        }
        return !options.image.empty();
    }

    bool isBootName(const std::string &name)
    {
        return name.size() == 11 && name[4] == '_' && name[8] == '.' &&
               (name[0] == 'S' || name[0] == 's');
    }

    // RecompLauncher reads "progress <0..1> <text>" from the step's output.
    void progress(double fraction, const std::string &text)
    {
        if (fraction < 0.0)
            fraction = 0.0;
        if (fraction > 1.0)
            fraction = 1.0;
        std::printf("progress %.3f %s\n", fraction, text.c_str());
        std::fflush(stdout);
    }

    void note(const std::string &text)
    {
        std::printf("%s\n", text.c_str());
        std::fflush(stdout);
    }
}

int ps2xPrepareDisc(int argc, char **argv)
{
    Options options;
    if (!parseOptions(argc, argv, options))
    {
        std::fprintf(stderr, "error: --prepare needs a disc image (--game <image>)\n");
        return 2;
    }

    ps2x::IsoImage image;
    std::string error;
    note("Reading " + options.image);
    if (!image.open(options.image, error))
    {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 3;
    }

    const std::string boot = ps2x::isoBootFile(image);
    if (boot.empty())
    {
        std::fprintf(stderr, "error: no PS2 boot file on this disc (SYSTEM.CNF)\n");
        return 4;
    }
    note("Disc: " + boot + " (" + std::to_string(image.totalFileBytes() / (1024u * 1024u)) + " MiB)");
    if (options.check)
        return 0;

    std::filesystem::path outDir;
    if (!options.outDir.empty())
        outDir = std::filesystem::path(options.outDir);
    else
        outDir = ps2ExecutableDirectory() / "game";

    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    if (ec)
    {
        std::fprintf(stderr, "error: cannot create %s: %s\n", outDir.string().c_str(), ec.message().c_str());
        return 5;
    }

    const auto &entries = image.entries();
    uint64_t total = image.totalFileBytes();
    if (total == 0)
        total = 1;
    uint64_t done = 0;
    bool haveBoot = false;

    for (const auto &entry : entries)
    {
        // IsoEntry::path is rooted ("/AUDIO/CUTSCENE/..."), so drop the leading
        // separator or the join would escape the output folder.
        const std::filesystem::path relative = std::filesystem::path(entry.path).relative_path();
        const std::filesystem::path dest = outDir / relative;
        if (entry.directory)
        {
            std::filesystem::create_directories(dest, ec);
            continue;
        }
        std::filesystem::create_directories(dest.parent_path(), ec);
        if (!image.extractFile(entry, dest.string(), error))
        {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return 6;
        }
        done += entry.size;
        if (isBootName(std::filesystem::path(entry.path).filename().string()))
            haveBoot = true;
        progress(static_cast<double>(done) / static_cast<double>(total), entry.path);
    }

    if (!haveBoot)
    {
        std::fprintf(stderr, "error: %s was listed but not written\n", boot.c_str());
        return 7;
    }
    note("Ready: " + outDir.string());
    progress(1.0, "Done");
    return 0;
}
