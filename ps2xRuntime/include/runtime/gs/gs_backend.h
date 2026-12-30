#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <memory>
#include <vector>

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    // The GS frontend's form of Submit. `stateChanged` false promises that
    // batch.state equals the state of this backend's previous Submit or
    // SubmitDraw, so the backend may skip comparing it (LCS sends ~60k
    // primitives a frame, nearly all in runs with one state). Default: Submit.
    virtual void SubmitDraw(const GSPrimitiveBatch &batch, bool stateChanged)
    {
        (void)stateChanged;
        Submit(batch);
    }
    // A run of primitiveCount primitives with one state, vertexCount vertices
    // each, back to back in `vertices`: what SubmitDraw of each in turn would
    // give (`stateChanged` belongs to the first; the rest share its state). The
    // GS frontend hands primitives over this way, a GIF packet's worth at a
    // time, instead of one locked call per primitive. Default: SubmitDraw each.
    virtual void SubmitDrawRun(const GSDrawState &state, uint8_t vertexCount, const GSVertex *vertices,
                               uint32_t primitiveCount, bool stateChanged)
    {
        GSPrimitiveBatch batch;
        batch.state = state;
        batch.vertexCount = vertexCount;
        for (uint32_t p = 0; p < primitiveCount; ++p)
        {
            for (uint8_t i = 0; i < vertexCount; ++i)
                gsCopyVertex(batch.vertices[i], vertices[static_cast<size_t>(p) * vertexCount + i]);
            SubmitDraw(batch, p == 0u && stateChanged);
        }
    }
    // SubmitDrawRun for triangles that share corners, as those of a strip do:
    // three `indices` into `vertices` each. Default: written out in full.
    virtual void SubmitIndexedTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t vertexCount,
                                        const uint16_t *indices, uint32_t triangleCount, bool stateChanged)
    {
        (void)vertexCount;
        constexpr uint32_t kChunk = 64u;
        GSVertex corners[kChunk * 3u];
        for (uint32_t done = 0; done < triangleCount;)
        {
            const uint32_t count = triangleCount - done < kChunk ? triangleCount - done : kChunk;
            for (uint32_t i = 0; i < count * 3u; ++i)
                gsCopyVertex(corners[i], vertices[indices[done * 3u + i]]);
            SubmitDrawRun(state, 3u, corners, count, done == 0u && stateChanged);
            done += count;
        }
    }
    // Pictures drawn beside the game's own (the ones in between, for rates above
    // 60), each to its own copy of every target ("layer" 1 and up). SetLayers: so
    // many from here on, whatever is drawn belongs to all it is sent for; 0: only
    // the game's own again. SetLayer: what is submitted next is for that one.
    virtual unsigned MaxLayers() const { return 0u; }
    virtual void SetLayers(unsigned count, const GSLayerTimes &times) { (void)count, (void)times; }
    virtual void SetLayer(unsigned layer) { (void)layer; }
    virtual void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) = 0;

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;
    // BeginTransfer and the whole image's UploadImage in one. `hash`: XXH3_64bits
    // of the bytes, 0 when not known.
    virtual void TransferImage(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes, uint64_t hash)
    {
        (void)hash;
        BeginTransfer(command);
        UploadImage(data, sizeBytes);
    }
    // UploadImage of bytes that stay where they are, unchanged, until
    // EndStableImages: the same pointer and size again are the same image.
    virtual void UploadStableImage(const uint8_t *data, uint32_t sizeBytes) { UploadImage(data, sizeBytes); }
    virtual void EndStableImages() {}

    virtual void Flush() = 0;
    // For a backend that queues its work: more is queued than should be, and
    // WaitForSpace returns when that is over. Asked and waited for between
    // packets, without the GS's locks, which the VBlank needs.
    virtual bool QueueFull() const { return false; }
    virtual void WaitForSpace() {}
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;
    // A VBlank with nothing new to present: lets a backend whose presents
    // finish later (queued, or read back asynchronously) hand over the newest
    // finished frame the caller has not had yet. False: keep the current one.
    virtual bool PollPresentation(PresentationFrame &out)
    {
        (void)out;
        return false;
    }

    // Frame interpolation: warp the last composed frame forward by half the last
    // camera motion and return the texture to draw (0 if it cannot make one),
    // with its size. This is a *blocking* round trip where Present is not: the
    // caller has to have the texture before it draws. Backends that cannot do it
    // leave it alone.
    virtual uint32_t SynthesizeFrame(float phase, uint32_t &width, uint32_t &height)
    {
        (void)phase;
        (void)width;
        (void)height;
        return 0;
    }

    // The non-blocking form: ask for an interpolated frame for the moment it
    // will be displayed (steady_clock seconds), and fetch the newest finished
    // one. The host then never waits on a busy render thread - it shows the
    // latest result, repeating it for a frame at worst.
    virtual void RequestSynthesis(double displayTime) { (void)displayTime; }
    // The same frame as pixels, for a host that cannot be handed a texture - see
    // the note in gs_gpu_renderer.h. Empty (`false`) means the texture route is in
    // use, which is every backend that is not the GPU one and every platform where
    // the contexts share. A default here so no other backend needs to know.
    virtual bool LatestSynthesisPixels(std::vector<uint8_t> &pixels)
    {
        pixels.clear();
        return false;
    }
    virtual bool LatestSynthesis(uint32_t &texture, uint32_t &width, uint32_t &height, uint64_t &seq)
    {
        (void)texture;
        (void)width;
        (void)height;
        (void)seq;
        return false;
    }

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;

    // Restrict drawing to the 8-row strips with (y / 8) % count == index, for
    // banded multi-threaded rasterization. Transfers and clears are unaffected.
    virtual void SetRowBand(uint32_t index, uint32_t count) { (void)index; (void)count; }
    // Banded workers share VRAM: only one of them performs a host->local
    // upload's writes; the others call UploadImage with writes disabled so
    // their transfer bookkeeping still advances.
    virtual void SetUploadWrites(bool enabled) { (void)enabled; }
};

// The renderer picked in the settings or by PS2X_GS_* (gs_default_backend.cpp).
std::unique_ptr<GSRasterBackend> gsMakeDefaultBackend();
