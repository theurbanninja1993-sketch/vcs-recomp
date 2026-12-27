#pragma once

#include "ps2_stubs.h"

namespace ps2_stubs
{
    void resetMpegStubState();
    void enqueueMpegDecodedFrameForTesting(uint32_t mpegAddr);
    void notifyMpegCdStreamStart(PS2Runtime *runtime = nullptr);
    void notifyMpegCdStreamDataProduced(uint32_t byteCount, bool endOfStream);
    void notifyMpegCdStreamEof(PS2Runtime *runtime = nullptr);
    // The game stopped the disc stream. LCS and VCS do so when a movie has ended and
    // when it is skipped (sceMpegReset: only when skipped; sceMpegDelete: never).
    void notifyMpegCdStreamStop(PS2Runtime *runtime);
    // Black out this many rows of the displayed buffer when a movie is over (0 = off).
    // LCS and VCS show movies half as high, stretched by the display; they set the
    // display back to full height some frames before they draw their next screen, and
    // a skipped movie's last picture was squashed into the top half meanwhile.
    void setMpegClearScreenAfterMovie(uint32_t height);
    // True once the stream feeding this MPEG has hit producer EOF and its end code
    // and every decoded picture and audio packet has been delivered (or stalled).
    bool isMpegStreamFinished(uint32_t mpegAddr, PS2Runtime *runtime);
    // True while a movie is being shown: the player asks for a picture every
    // movie frame and gameplay serves none, so a recent serve means a movie
    // (the opening logos / credits) is on screen.
    bool isMpegMovieActive(uint64_t currentFrame);
    // The same, but over soon after the game has closed the movie, so that what
    // follows (a loading screen) is not taken for a part of it.
    bool isMpegMovieShown(uint64_t currentFrame);
    // Offers the next queued audio packet to the game (normally done by demux
    // calls, which stop once the whole movie file has been read).
    // Pace demuxing by the audio the game has taken (0 = off; see MPEG.cpp).
    void setMpegAudioThrottle(size_t maxQueuedPackets);
    void pumpMpegAudio(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegFlush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegAddBs(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegAddCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegAddStrCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegClearRefBuff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegCreate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegDelete(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegDemuxPss(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegDemuxPssRing(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegDispCenterOffX(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegDispCenterOffY(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegDispHeight(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegDispWidth(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegGetDecodeMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegGetPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegGetPictureRAW8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegGetPictureRAW8xy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegIsEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegIsRefBuffEmpty(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegReset(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegResetDefaultPtsGap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegSetDecodeMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegSetDefaultPtsGap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void sceMpegSetImageBuff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
