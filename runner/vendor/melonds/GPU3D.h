#include "../../src/display_limits.h"
/*
    Copyright 2016-2024 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#ifndef GPU3D_H
#define GPU3D_H

#include <array>
#include <memory>
#include <vector>

#include "Savestate.h"
#include "FIFO.h"
#include "GPU3D_ProjectionCache.h"

namespace melonDS
{
class GPU;

struct Vertex
{
    s32 Position[4];
    s32 Color[3];
    s16 TexCoords[2];

    bool Clipped;

    // final vertex attributes.
    // allows them to be reused in polygon strips.

    s32 FinalPosition[2];
    s32 FinalColor[3];

    // hi-res position (4-bit fractional part)
    // TODO maybe: hi-res color? (that survives clipping)
    s32 HiresPosition[2];

    void DoSavestate(Savestate* file) noexcept;
};

// Host only: a polygon of the frame flushed last as a title plugin sees it
// (what a frame is made of and where; see GetHostFramePolygons).
struct HostFramePolygon
{
    u32 TexParam, TexPalette, Attr;
    u32 NumVertices;      // after clipping, up to 10
    bool Translucent;
    bool Hidden;          // left out by SetHostHiddenPolygons
    s32 X[10], Y[10];     // screen position, 16.4 fixed, in the frame's raster
    s32 U[10], V[10];     // texture coordinates, 1/16 texel
};

struct Polygon
{
    Vertex* Vertices[10];
    u32 NumVertices;

    s32 FinalZ[10];
    s32 FinalW[10];
    bool WBuffer;

    u32 Attr;
    u32 TexParam;
    u32 TexPalette;

    bool Degenerate;

    bool FacingView;
    bool Translucent;
    bool PerspectiveProjection = false;
    // Host only (never saved): submitted while the host view roll was on.
    bool HostRolled = false;
    // Host only (never saved): hidden, but its depth kept (rendered first,
    // depth without colour), so what it covered stays covered.
    bool HostDepthOnly = false;

    bool IsShadowMask;
    bool IsShadow;

    int Type; // 0=regular 1=line

    u32 VTop, VBottom; // vertex indices
    s32 YTop, YBottom; // Y coords
    s32 XTop, XBottom; // associated X coords

    u32 SortKey;

    void DoSavestate(Savestate* file) noexcept;
};

class Renderer3D;
class NDS;

class GPU3D
{
public:
    GPU3D(melonDS::NDS& nds, std::unique_ptr<Renderer3D>&& renderer = nullptr) noexcept;
    ~GPU3D() noexcept = default;
    void Reset() noexcept;

    void DoSavestate(Savestate* file) noexcept;

    void SetEnabled(bool geometry, bool rendering) noexcept;

    void ExecuteCommand() noexcept;

    s32 CyclesToRunFor() const noexcept;
    void Run() noexcept;
    void CheckFIFOIRQ() noexcept;
    void CheckFIFODMA() noexcept;

    void VCount144(GPU& gpu) noexcept;
    void VBlank() noexcept;
    void VCount215(GPU& gpu) noexcept;

    void RestartFrame(GPU& gpu) noexcept;
    void Stop(const GPU& gpu) noexcept;

    void SetRenderXPos(u16 xpos) noexcept;
    [[nodiscard]] u16 GetRenderXPos() const noexcept { return RenderXPos; }
    void SetRenderWidth(u32 width) noexcept;
    [[nodiscard]] u32 GetRenderWidth() const noexcept { return RenderWidth; }
    void SetGuestWideProjection(bool enable) noexcept;
    [[nodiscard]] bool GetGuestWideProjection() const noexcept { return GuestWideProjection; }
    // Host-only view roll (title presentation layers): turn clip space by
    // `quarters` quarter turns and spread the viewport across the whole
    // RenderWidth band with square pixels, the turned view filling the
    // viewport's height. 0 = off.
    void SetHostViewRoll(int quarters) noexcept { HostViewRoll = quarters & 3; }
    [[nodiscard]] int GetHostViewRoll() const noexcept { return HostViewRoll; }
    // Host only: while set, vertices are submitted unrolled although a roll
    // stays requested (a pass the title reads back or shows elsewhere).
    void SetHostViewRollSkip(bool skip) noexcept { HostViewRollSkip = skip; }
    [[nodiscard]] bool GetHostViewRollSkip() const noexcept { return HostViewRollSkip; }
    // Host only: polygons whose TEXIMAGE_PARAM matches one of `count`
    // {mask, value} pairs ((param & mask) == value) are left out of the
    // frames latched while set, and with `clear_transparent` the clear
    // colour renders with alpha 0; with `keep_depth` the opaque ones stay
    // in the frame as depth alone, drawn before the other opaque polygons,
    // so whatever they covered stays hidden. For a title plugin that draws a frame's
    // parts itself (a character without the backdrop the game draws behind
    // it, a picture with the 3D in front of it); what the guest displays and
    // captures changes too.
    [[nodiscard]] const std::vector<u32>& GetHostFrameTextures() const noexcept
    {
        return HostFrameTextures;
    }
    // Host only: every polygon the guest submitted for the frame flushed
    // last (hidden ones included), with its clipped vertices' positions and
    // texture coordinates: a title plugin that draws a frame's parts itself
    // places them where the frame has them.
    [[nodiscard]] const std::vector<HostFramePolygon>& GetHostFramePolygons() const noexcept
    {
        return HostFramePolygons;
    }
    void SetHostHiddenPolygons(const u32* mask_value, u32 count, bool clear_transparent,
                               bool keep_depth = false)
    {
        HostHiddenPolygons.assign(mask_value, mask_value + 2 * count);
        HostClearTransparent = clear_transparent;
        HostHiddenKeepDepth = keep_depth;
    }
    // Whether the last frame rendered (VCount 215) has polygons submitted
    // under the view roll: a title that shares the 3D engine between passes
    // rolls only some of them, and the host keeps showing the last one.
    [[nodiscard]] bool LastRenderHostRolled() const noexcept { return RenderedHostRolled; }
    // Host only: counts frames rendered (VCount 215), to tell a new image
    // from the same one read again.
    [[nodiscard]] u64 GetRenderSerial() const noexcept { return RenderSerial; }
    [[nodiscard]] bool RenderFrameHasPerspectiveProjection() const noexcept;
    u32* GetLine(int line) noexcept;
    const u32* GetAttrLine(int line) noexcept;

    void WriteToGXFIFO(u32 val) noexcept;
    // Native ingress supplies predecoded packed words; effects still enter
    // the ordinary FIFO and execute through the unchanged geometry engine.
    static const u8* CommandParamCounts() noexcept;
    void WriteDecodedGXFIFO(u32 value, const u8* commands, u32 count) noexcept;
    ProjectionCache NativeProjectionCache;
    void ProjectVertex(Vertex* vertex) noexcept;

    [[nodiscard]] bool IsRendererAccelerated() const noexcept;
    [[nodiscard]] Renderer3D& GetCurrentRenderer() noexcept { return *CurrentRenderer; }
    [[nodiscard]] const Renderer3D& GetCurrentRenderer() const noexcept { return *CurrentRenderer; }
    void SetCurrentRenderer(std::unique_ptr<Renderer3D>&& renderer) noexcept;

    u8 Read8(u32 addr) noexcept;
    u16 Read16(u32 addr) noexcept;
    u32 Read32(u32 addr) noexcept;
    void Write8(u32 addr, u8 val) noexcept;
    void Write16(u32 addr, u16 val) noexcept;
    void Write32(u32 addr, u32 val) noexcept;
    void Blit(const GPU& gpu) noexcept;
private:
    melonDS::NDS& NDS;
    typedef union
    {
        u64 _contents;
        struct
        {
            u32 Param;
            // FIFO snapshots copy the full eight-byte entry. A byte command
            // left three host-padding bytes undefined at every producer.
            u32 Command;
        };

    } CmdFIFOEntry;
    static_assert(sizeof(CmdFIFOEntry) == sizeof(u64));

    void UpdateClipMatrix() noexcept;
    void ResetRenderingState() noexcept;
    void AddCycles(s32 num) noexcept;
    void NextVertexSlot() noexcept;
    void StallPolygonPipeline(s32 delay, s32 nonstalldelay) noexcept;
    void SubmitPolygon() noexcept;
    void SubmitVertex() noexcept;
    void CalculateLighting() noexcept;
    void BoxTest(const u32* params) noexcept;
    void PosTest() noexcept;
    void VecTest(u32 param) noexcept;
    void CmdFIFOWrite(const CmdFIFOEntry& entry) noexcept;
    CmdFIFOEntry CmdFIFORead() noexcept;
    void FinishWork(s32 cycles) noexcept;
    void VertexPipelineSubmitCmd() noexcept
    {
        // vertex commands 0x24, 0x25, 0x26, 0x27, 0x28
        if (!(VertexSlotsFree & 0x1)) NextVertexSlot();
        else                          AddCycles(1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed6() noexcept
    {
        // commands 0x20, 0x30, 0x31, 0x72 that can run 6 cycles after a vertex
        if (VertexPipeline > 2) AddCycles((VertexPipeline - 2) + 1);
        else                    AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed8() noexcept
    {
        // commands 0x29, 0x2A, 0x2B, 0x33, 0x34, 0x41, 0x60, 0x71 that can run 8 cycles after a vertex
        if (VertexPipeline > 0) AddCycles(VertexPipeline + 1);
        else                    AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed4() noexcept
    {
        // all other commands can run 4 cycles after a vertex
        // no need to do much here since that is the minimum
        AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    std::unique_ptr<Renderer3D> CurrentRenderer = nullptr;

    u16 RenderXPos = 0;
    // Host-only enhanced output width. The hardware-visible viewport and
    // registers remain untouched; 256 is the exact native path.
    u32 RenderWidth = 256;
    // Asserted per frame by the title-patch layer while the guest itself has
    // been patched to build band-wide frusta. Guest screen X 0..256 then
    // already spans RenderWidth, so the host must not rescale clip X on top of
    // it, and every viewport (full or partial) maps linearly across the band.
    bool GuestWideProjection = false;
    // See SetHostViewRoll. Applies to any non-empty viewport with RenderWidth
    // above 256, where it replaces the full-viewport clip X widening.
    int HostViewRoll = 0;
    bool HostViewRollSkip = false;
    std::vector<u32> HostHiddenPolygons;  // {mask, value} pairs
    // Host only: {TexParam, TexPalette} of each polygon the guest submitted
    // for the frame flushed last, hidden ones included (title plugins
    // identify what a frame shows).
    std::vector<u32> HostFrameTextures;
    std::vector<HostFramePolygon> HostFramePolygons;
    bool HostClearTransparent = false;
    bool HostHiddenKeepDepth = false;
    bool RenderEmptyHostRolled = false;  // swapped in empty under the roll
    bool RenderedHostRolled = false;
    u64 RenderSerial = 0;
    [[nodiscard]] bool HostViewRollActive() const noexcept
    {
        return HostViewRoll != 0 && !HostViewRollSkip && RenderWidth > 256 &&
               Viewport[4] != 0 && Viewport[5] != 0;
    }

public:
    FIFO<CmdFIFOEntry, 256> CmdFIFO {};
    FIFO<CmdFIFOEntry, 4> CmdPIPE {};

    FIFO<CmdFIFOEntry, 64> CmdStallQueue {};

    u32 ZeroDotWLimit = 0xFFFFFF;

    u32 GXStat = 0;

    u32 ExecParams[32] {};
    u32 ExecParamCount = 0;

    s32 CycleCount = 0;
    s32 VertexPipeline = 0;
    s32 NormalPipeline = 0;
    s32 PolygonPipeline = 0;
    s32 VertexSlotCounter = 0;
    u32 VertexSlotsFree = 0;

    u32 NumPushPopCommands = 0;
    u32 NumTestCommands = 0;


    u32 MatrixMode = 0;

    s32 ProjMatrix[16] {};
    s32 PosMatrix[16] {};
    s32 VecMatrix[16] {};
    s32 TexMatrix[16] {};

    s32 ClipMatrix[16] {};
    bool ClipMatrixDirty = false;

    u32 Viewport[6] {};

    s32 ProjMatrixStack[16] {};
    s32 PosMatrixStack[32][16] {};
    s32 VecMatrixStack[32][16] {};
    s32 TexMatrixStack[16] {};
    s32 ProjMatrixStackPointer = 0;
    s32 PosMatrixStackPointer = 0;
    s32 TexMatrixStackPointer = 0;

    u32 NumCommands = 0;
    u32 CurCommand = 0;
    u32 ParamCount = 0;
    u32 TotalParams = 0;

    bool GeometryEnabled = false;
    bool RenderingEnabled = false;

    u32 DispCnt = 0;
    u8 AlphaRefVal = 0;
    u8 AlphaRef = 0;

    u16 ToonTable[32] {};
    u16 EdgeTable[8] {};

    u32 FogColor = 0;
    u32 FogOffset = 0;
    u8 FogDensityTable[32] {};

    u32 ClearAttr1 = 0;
    u32 ClearAttr2 = 0;

    u32 RenderDispCnt = 0;
    u8 RenderAlphaRef = 0;

    u16 RenderToonTable[32] {};
    u16 RenderEdgeTable[8] {};

    u32 RenderFogColor = 0;
    u32 RenderFogOffset = 0;
    u32 RenderFogShift = 0;
    u8 RenderFogDensityTable[34] {};

    u32 RenderClearAttr1 = 0;
    u32 RenderClearAttr2 = 0;

    bool RenderFrameIdentical = false; // not part of the hardware state, don't serialize

    bool AbortFrame = false;

    u64 Timestamp = 0;


    u32 PolygonMode = 0;
    s16 CurVertex[3] {};
    u8 VertexColor[3] {};
    s16 TexCoords[2] {};
    s16 RawTexCoords[2] {};
    s16 Normal[3] {};

    s16 LightDirection[4][3] {};
    s32 SpecRecip[4] {};
    u8 LightColor[4][3] {};
    u8 MatDiffuse[3] {};
    u8 MatAmbient[3] {};
    u8 MatSpecular[3] {};
    u8 MatEmission[3] {};

    bool UseShininessTable = false;
    u8 ShininessTable[128] {};

    u32 PolygonAttr = 0;
    u32 CurPolygonAttr = 0;

    u32 TexParam = 0;
    u32 TexPalette = 0;

    s32 PosTestResult[4] {};
    s16 VecTestResult[3] {};

    Vertex TempVertexBuffer[4] {};
    u32 VertexNum = 0;
    u32 VertexNumInPoly = 0;
    u32 NumConsecutivePolygons = 0;
    Polygon* LastStripPolygon = nullptr;
    u32 NumOpaquePolygons = 0;

    Vertex VertexRAM[6144 * 2] {};
    Polygon PolygonRAM[2048 * 2] {};

    Vertex* CurVertexRAM = nullptr;
    Polygon* CurPolygonRAM = nullptr;
    u32 NumVertices = 0;
    u32 NumPolygons = 0;
    u32 CurRAMBank = 0;

    std::array<Polygon*,2048> RenderPolygonRAM {};
    u32 RenderNumPolygons = 0;

    u32 FlushRequest = 0;
    u32 FlushAttributes = 0;
    u32 ScrolledLine[kNdsMaxAdaptiveWidth]; // not part of the hardware state, don't serialize
    u32 ScrolledAttrLine[kNdsMaxAdaptiveWidth]; // host presentation metadata
};

class Renderer3D
{
public:
    virtual ~Renderer3D() = default;

    Renderer3D(const Renderer3D&) = delete;
    Renderer3D& operator=(const Renderer3D&) = delete;

    virtual void Reset(GPU& gpu) = 0;

    // This "Accelerated" flag currently communicates if the framebuffer should
    // be allocated differently and other little misc handlers. Ideally there
    // are more detailed "traits" that we can ask of the Renderer3D type
    const bool Accelerated;

    virtual void VCount144(GPU& gpu) {};
    virtual void Stop(const GPU& gpu) {}
    virtual void RenderFrame(GPU& gpu) = 0;
    virtual void RestartFrame(GPU& gpu) {};
    virtual u32* GetLine(int line) = 0;
    virtual const u32* GetAttrLine(int line) { return nullptr; }
    virtual void SetRenderWidth(u32 width) {}
    virtual void Blit(const GPU& gpu) {};

    virtual void SetupAccelFrame() {}
    virtual void PrepareCaptureFrame() {}
    virtual void BindOutputTexture(int buffer) {}

    virtual bool NeedsShaderCompile() { return false; }
    virtual void ShaderCompileStep(int& current, int& count) {}

protected:
    Renderer3D(bool Accelerated);
};

}

#endif
