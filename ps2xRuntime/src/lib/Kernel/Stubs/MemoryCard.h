#pragma once

#include "ps2_stubs.h"
#include "runtime/ps2_platform.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ps2_stubs
{
    // A game override's veto on opening a card file for writing (guest path,
    // e.g. "/BASLUS-21423GTA30001/1: Home"): false refuses it (the game sees a
    // permission error). Used to keep a reserved save slot for the port.
    using McWriteGuard = bool (*)(const std::string &guestPath);
    void setMemoryCardWriteGuard(McWriteGuard guard);
    // The guest path of the last card file opened for reading (a save being
    // loaded), and a counter that changes with each such open.
    std::string memoryCardLastRead(uint32_t *serial = nullptr);

    // A card file's name on the host's drive, and back. They differ only on
    // Windows, for names it does not allow: LCS calls its saves
    // "1: <mission>", and NTFS takes what follows a colon for a second data
    // stream of a file named "1" - a folder listing then shows "1", 0 bytes.
    // The characters are stored as %3A and so on. PS2X_MC_SAFE_NAMES=1 does the
    // same elsewhere (tests). A card copied from Windows works elsewhere, too:
    // its names are read the same way, and a file that is there under such a
    // name is used and keeps it.
    std::string memoryCardHostName(const std::string &cardName);
    std::string memoryCardName(const std::filesystem::path &hostPath); // of its last part
    // Where `cardName` is, or would be created, in the host folder `dir`.
    std::filesystem::path memoryCardHostPath(const std::filesystem::path &dir, const std::string &cardName);

    // Versions before that one did write "1: <mission>" on Windows, so there the
    // save is in the stream " <mission>" of an empty file "1", which no listing
    // shows. Given that file and its streams: copies the save to the name it has
    // now and moves the empty file, with the original in it, to `backupDir`.
    // Nothing is deleted. A number that has a newer save keeps that one. True: the
    // empty file is gone from the card.
    bool memoryCardRescueStreams(const std::filesystem::path &file, const std::vector<Ps2FileStream> &streams,
                                 const std::filesystem::path &backupDir);

    struct MemoryCardDebugOpenFile
    {
        int32_t fd = 0;
        int32_t port = 0;
        std::filesystem::path hostPath;
    };

    struct MemoryCardDebugPort
    {
        int32_t port = 0;
        std::string currentDir;
        bool formatted = false;
        std::filesystem::path rootPath;
    };

    struct MemoryCardDebugSnapshot
    {
        int32_t nextFd = 0;
        int32_t lastCmd = 0;
        int32_t lastResult = 0;
        int32_t cvFileCursor = 0;
        std::array<MemoryCardDebugPort, 2> ports{};
        std::vector<MemoryCardDebugOpenFile> openFiles;
    };

    MemoryCardDebugSnapshot getMemoryCardDebugSnapshot();
    void sceMcChangeThreadPriority(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcChdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcDelete(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcFlush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcFormat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcGetDir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcGetEntSpace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcGetInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcGetSlotMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcMkdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcRename(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcSeek(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcSetFileInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcSync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcUnformat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMcWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCallMessageTypeSe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCheckReadStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCheckReadStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCheckWriteStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCheckWriteStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCreateConfigInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCreateFileSelectWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCreateIconInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcCreateSaveFileInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcDispFileName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcDispFileNumber(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcDisplayFileSelectWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcDisplaySelectFileInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcDisplaySelectFileInfoMesCount(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcDispWindowCurSol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcDispWindowFoundtion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mceGetInfoApdx(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mceIntrReadFixAlign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mceStorePwd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetConfigCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetFileSelectWindowCursol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetFreeCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetIconCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetIconFileCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetPortSelectDirInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetSaveFileCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcGetStringEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcMoveFileSelectWindowCursor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcNewCreateConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcNewCreateIcon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcNewCreateSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcReadIconData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcReadStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcReadStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcSelectFileInfoInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcSelectSaveFileCheck(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcSetFileSelectWindowCursol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcSetFileSelectWindowCursolInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcSetStringSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcSetTyepWriteMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcWriteIconData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcWriteStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void mcWriteStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
