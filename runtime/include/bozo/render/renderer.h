// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// Native PC rendering: a port's adapter reads its game's own 3D and 2D data (meshes, matrices, materials, its HUD and
// menus) and submits it here; the platform layer draws the published frames with the PC GPU at the window's
// resolution. Moved from the fork's native_renderer.h (phase4-inventory.md section 1.4); the GS-stream drawing (groups
// drawn inside the GS front end's stream, GS-context batches, depth probes in GS targets) stayed behind with the
// emulation.
//
// Game thread: beginFrame(), draw(...) per mesh, endFrame() publishes the frame; drawOverlay(...) and publishOverlay()
// the 2D; setBackdrop() a movie's picture. The published lists are folded into the per-frame draw-list hash of the
// reference record (takeFrameDraws). Present thread (the platform layer's, with an OpenGL 3.3 context current and
// bozo/render/gl.h loaded): present() draws the latest published frame into the window (render/present_gl.cpp, the
// fork's GPU side moved from raylib's rlgl to plain OpenGL). Headless, nothing presents.
#pragma once

#include "bozo/render/texture.h"
#include "bozo/render/texture_upscale.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bozo::render
{
    struct Vertex
    {
        float x = 0, y = 0, z = 0; // the object's space: the draw's matrix takes it to PS2 screen space
        float u = 0, v = 0;        // texture coordinates, 0..1 across the texture (the GS's S / Q, T / Q)
        uint32_t rgba = 0;         // lit colour, R low byte; 0x80 is neutral modulation (or display RGB with directColour)
        float fog = 1.0f;          // the GS's F / 255: 1 keeps the colour, 0 is all fog colour (Material::fog)
        float q = 1.0f;            // the GS's Q (U / V across the triangle in perspective)
    };

    // How a draw blends and tests, from the GS registers a game sets (ALPHA, TEST) reduced to what a PC GPU does.
    struct Material
    {
        // Port-owned image operations, independent of console command streams.
        // A symmetric separable kernel uses weights[0] at the centre and
        // weights[i] at both +/- i * step (normalized image coordinates).
        struct ImageProcessing {
            uint8_t radius = 0;
            std::array<float,17> weights{1};
            std::array<float,2> step{};
            // Replace sampled colour with a grayscale lookup of the current
            // main-frame depth: floor((1-windowDepth) * depthScale), clamped.
            bool depthLookup = false;
            float depthScale = 255;
            std::array<float,256> depthWeights{};
            // With depthLookup: depthWeights holds 64 RGBA entries instead (each 0..1; alpha 1.0 is the GS's 0x80),
            // the index clamped to 63; the entry replaces the sampled texel (a port's depth fog ramp).
            bool depthColours = false;
            // Multiply output alpha by an auxiliary image's green channel.
            // Zero disables it; reading the draw target itself is rejected.
            uint8_t alphaSource = 0;
            float alphaScale = 1;
            // A game's blur drawn as GS sprites: a base copy, then lerps C = floor((S - C) * alpha / 128) + C in
            // 8-bit integers, as the GS blends them. Each step truncates, so no linear kernel gives the same image.
            // chainTaps > 0 replaces the kernel. The base is the texel under the pixel; sample i is the source at
            // chainOffset[i] texels (a multiple of 1/16) along step's axis, bilinear with 4-bit weights, edges
            // clamped. Each is modulated by chainColour (128 = 1), floored and clamped to 255. chainAlpha in 128ths.
            uint8_t chainTaps = 0;
            std::array<float,32> chainOffset{}, chainAlpha{};
            float chainColour = 128;
            // A game's colour grading through a CLUT: the draw's texture is a 256-entry palette (its first row, entry i
            // at x = i), looked up per pixel by the luminance of auxiliary image paletteSource there, as the GS builds it
            // from the frame's bytes in FIX-blend passes: index = floor(R wR / 128) + floor(G wG / 128) + floor(B wB / 128),
            // clamped to 255 (weights in 128ths, integers 0..128). The entry replaces the texel. Zero disables it;
            // reading the draw target itself is rejected.
            uint8_t paletteSource = 0;
            std::array<float,3> paletteWeights{38, 75, 14};
        };
        std::shared_ptr<const ImageProcessing> imageProcessing;
        // Optional per-draw auxiliary dimensions. Main-frame dimensions follow
        // the presentation; a shared-depth target must use that same size.
        uint16_t targetWidth = 0, targetHeight = 0;
        uint64_t tex0 = 0; // keys the texture's GPU copy (a port gives each asset its own value)
        uint64_t texa = 0;
        bool textured = true;
        // Untextured RGB is already in display byte units (0..255), rather
        // than 0x80-unit modulation. Alpha keeps its 0x80 unit; textured draws
        // retain modulation. Opt-in so existing native adapters are unchanged.
        bool directColour = false;
        enum class Blend : uint8_t
        {
            Opaque,                // no blending
            Alpha,                 // (Cs - Cd) * As + Cd
            Additive,              // Cs * As + Cd
            AdditiveByDestination, // Cs * Ad + Cd, Ad the target's alpha (0x80 is 1.0)
            DestinationBySource, // source + destination * source alpha
            AlphaOnly,           // preserve destination RGB; replace alpha
        } blend = Blend::Alpha;
        uint8_t alphaRef = 0; // texels at or below are discarded when alphaTest
        bool alphaTest = false;
        // TEST.DATE: the draw passes only where the target's alpha so far (GS units: 0x80, the 1.0 the target keeps, and
        // up) is below 0x80 (Clear: DATM 0) or 0x80 and up (Set: DATM 1). The target is copied for it before the draw.
        // A game's outlines: an inflated dark mesh drawn where the frame's alpha is set, not over the characters (their
        // pixels written with alpha 0).
        enum class DestinationAlpha : uint8_t { Off, Clear, Set };
        DestinationAlpha destinationAlpha = DestinationAlpha::Off;
        // The draw writes its own alpha into the target even when opaque, as the GS writes As (what a later draw's
        // destination alpha test or DST_ALPHA blend reads); without it an opaque draw's alpha is 1.
        bool frameAlpha = false;
        bool depthTest = true; // GS depth: larger is nearer (GEQUAL)
        bool depthWrite = true; // independent of depthTest; no test means an unconditional write
        bool clampU = false, clampV = false; // CLAMP's WMS / WMT: the texture's edge past 0..1 (else it repeats)
        // Optional normalized atlas region (min U/V, max U/V). Clamp sampling
        // after interpolation, preserving interior texel positions. Zero disables.
        float uvBounds[4] = {};
        uint64_t region = 0;                 // CLAMP, for a REGION_REPEAT window
        bool fog = false;                    // PRIM.FGE: the colour goes toward fogColour by 1 - Vertex::fog
        // The texture is the target being drawn into, as it is when this batch is drawn (a game's screen distortion:
        // heat haze sampling the frame); u, v in the target's GS pixels.
        bool sampleTarget = false;
        // Native render-to-texture operations. Targets 1..7 are independent images; source 0 is the main
        // frame so far, kPreviousFrame is its previous presentation. Coordinates span frameWidth/Height.
        // fromFrame != 0 samples source; its value is the main-frame mipmap LOD bias.
        // Aux/previous sources have no LOD bias. A same-target source is snapshotted before drawing.
        uint8_t fromFrame = 0, target = 0, source = 0;
        // With fromFrame, source 0 and not nearest: no LOD bias (fromFrame's value unused). A copy as large as the
        // frame's drawn size is then exact (bilinear on texel centres) and a smaller one averages the frame's pixels
        // under each of its own (trilinear): a GS-size image from a frame drawn at a render scale, which point
        // samples would leave sparkling as the camera moves.
        bool frameAverage = false;
        // With fromFrame and source 0: the frame's alpha as the target keeps it (GS units, 0x80 as 1.0) instead of 1.0,
        // as an auxiliary image's is: a GS pass weighting the frame by its own alpha (Shrek SuperSlam's glow, ALPHA
        // Cs x As after the game set the frame's alpha).
        bool frameSourceAlpha = false;
        // This draw's auxiliary target (target != 0) tests and writes the main frame's depth buffer instead of its
        // own, as a GS draw into another frame address with the same ZBUF would: a game's depth planes compared
        // with the scene into an image. The target takes the main frame's dimensions; its colour is its own.
        bool frameDepth = false;
        // The texture is a GS Z buffer image (each texel's R, G, B the Z's low, middle and high bytes, as a 24-bit Z
        // buffer holds it): the draw writes that Z as its depth, per texel, and no colour (a pre-rendered scene's depth
        // uploaded before the 3D, Onimusha's rooms). The depth test and write follow depthTest / depthWrite.
        bool depthFromTexture = false;
        uint16_t frameWidth = 0, frameHeight = 0;
        static constexpr uint8_t kPreviousFrame = 8;
        // Images 9..15 are auxiliary targets like 1..7 (not the previous frame). An image keeps its pixels until a
        // draw into it in a later frame: a game's frame snapshot drawn while it fades is copied once, then sampled.
        static constexpr uint8_t kAuxiliaryImages = 16;
        // Point sampling (the GS's TEX1 MMAG / MMIN 0), for frame draws and overlay quads alike; bilinear otherwise.
        bool nearest = false;
        // With nearest: point sampled where the texture is drawn as large as its texels or larger, and where it is
        // smaller, texture smoothing's levels (Renderer::setTextureSmoothing: trilinear, anisotropic past 1) when it is
        // on: a texture drawn texel for pixel or larger keeps its look, a distant one stops shimmering. The texture's
        // own levels are used when it has some (so its maker can average them by its alpha).
        bool smoothFar = false;
        // With smoothFar, uvBounds set: the draw's texels are that rectangle of a larger texture (a PS1 primitive's in
        // its page). Smoothed, its samples stay inside it (none of its neighbours averaged in where it is far).
        // Alpha-weighted filtering (a port's choice, for a 2D picture the GS draws texel for pixel): a bilinear, unmipped
        // texture blended by its own alpha (Cs x As: an alpha or additive blend) is filtered as colour x alpha, then
        // divided by the filtered alpha. Drawn larger than the GS draws it, the texture is sampled between the texels the
        // GS reads: filtered as they are, a fading edge (colour and alpha falling together, as in an anti-aliased font's
        // palette) multiplies two filtered values and loses light; weighted, the blend gives the texels' own colour x
        // alpha, interpolated. Not for a texture the GS itself filters between texels (a 3D draw's): there the GS's own
        // product is the darker one.
        bool alphaWeightedFilter = false;
        // The vertices are line segments (pairs, one pixel wide: the GS's LINE / LINE STRIP) instead of triangles.
        bool lines = false;
        // Native colour correction after texturing/fog, before blending:
        // RGB = clamp(gain * max(0, min(RGB, high) - low), 0, 1).
        // Alpha is preserved. Off by default; values are copied with the batch.
        struct ColourLevels
        {
            bool enabled = false;
            float gain[3] = {1, 1, 1};
            float high[3] = {1, 1, 1};
            float low[3] = {0, 0, 0};
        } levels;
        uint32_t fogColour = 0; // FOGCOL, R in the low byte
        // TEX0.TFX: the texel and the vertex colour Cf as the GS combines them. Modulate Ct * Cf; Decal Ct; Highlight
        // Ct * Cf + Af on colour and At + Af on alpha; Highlight2 the same colour, alpha At. textureAlpha is TEX0.TCC: off,
        // the alpha is the vertex's.
        enum class TextureFunction : uint8_t
        {
            Modulate,
            Decal,
            Highlight,
            Highlight2,
        } textureFunction = TextureFunction::Modulate;
        bool textureAlpha = true;
        // TEX1's mip levels. levels (MXL) 0 samples level 0 only. Otherwise levels 0..levels: Texture::levels when the port
        // gave them, else made from level 0 at upload. linearTexel filters within a level, linearLevels blends the two nearest
        // levels (MMIN). The level: Screen from the screen-space footprint plus bias (the PC's way); FromQ the GS's
        // -log2(|Q|) * 2^shift + bias (LCM 0, K and L), Q being Vertex::q with useQ and 1 / w otherwise; Fixed bias (LCM 1).
        struct Mipmap
        {
            uint8_t levels = 0;
            bool linearTexel = true;
            bool linearLevels = false;
            enum class Lod : uint8_t
            {
                Screen,
                FromQ,
                Fixed,
            } lod = Lod::Screen;
            uint8_t shift = 0;
            float bias = 0.0f;
        } mipmap;
        // Screen-space vertices with the GS's Q: texture coordinates interpolate in perspective by Vertex::q (u, v as S / Q,
        // T / Q), colour and fog across the screen, as the GS does. Off: the draw's matrix gives the perspective.
        bool useQ = false;
        // The GS's own blend (Cv = (A - B) * C + D, ALPHA's fields) instead of `blend`: A, B, D 0 Cs, 1 Cd, 2 zero; C 0 As, 1 Ad,
        // 2 fix (0x80 is 1.0). Destination alpha takes the source's, as on the GS.
        bool gsBlend = false;
        uint8_t blendA = 0, blendB = 1, blendC = 0, blendD = 1, blendFix = 0;
        // FRAME.FBMSK for the channels: R, G, B, A in bits 0..3.
        uint8_t colourMask = 0xFu;
        // TEST.ATST (with alphaTest): the texel passes when its alpha, 0x80 being 1.0, compares so with alphaRef.
        enum class AlphaFunc : uint8_t
        {
            Never,
            Always,
            Less,
            LessEqual,
            Equal,
            GreaterEqual,
            Greater,
            NotEqual,
        } alphaFunc = AlphaFunc::Greater;
        // TEST.ZTST GREATER (else GEQUAL), with depthTest.
        bool depthGreater = false;
        // Depth offset toward the camera for the depth test (glPolygonOffset): the slope part scales with how steep the
        // triangle is in depth, the units part is in the depth buffer's steps. 0, 0: none (as the GS). For marks laid
        // on a surface at its own depth (a decal), against a depth that anti-aliasing took at a sample point off the
        // pixel's centre: up to about half a pixel's depth slope away from the mark's centre depth.
        float depthOffsetSlope = 0.0f, depthOffsetUnits = 0.0f;
        // The target's stencil (a port's shadow volumes): a fragment passing the depth test counts up or down, wrapping, in the
        // stencil, or empties it (Zero: a surface that never receives a shadow, as the GS's alpha test keeps one out);
        // stencilNotZero draws only where the count is not 0, stencilPositive only where it is above 0 (1 to 127: as
        // the GS's alpha count from 0x70 reaching 0x80, a count below 0 stays out); stencilClear empties it first (the frame
        // starts empty).
        enum class StencilOp : uint8_t
        {
            None,
            IncrementWrap,
            DecrementWrap,
            Zero,
            // FirstOnly: the fragment lands only where the stencil is still empty and marks it, so each pixel takes the first
            // fragment that passes the depth, alpha and destination alpha tests (stencilClear empties it first). A GS draw
            // under TEST.DATE that writes an alpha failing its own test (DATM 1, As below 0x80) does the same: its first
            // fragment on a pixel shuts every later one out, also within one primitive list.
            FirstOnly,
        } stencilOp = StencilOp::None;
        bool stencilNotZero = false;
        bool stencilPositive = false;
        bool stencilClear = false;
        // stencilOp counts where the depth test fails instead (z-fail, "Carmack's reverse"): closed volumes then count
        // right when the camera is inside one or a volume crosses the near plane, where z-pass darkens a wedge.
        bool stencilDepthFail = false;
        // Kept for the draw-list hash's layout (the reference's GS-context batches); a native port never sets it.
        bool fromGsContext = false;
        bool alphaBlend = true;
        uint8_t context = 0;
    };

    // The blend of a draw with PRIM.ABE set, from the GS's ALPHA register.
    Material::Blend blendOf(uint64_t alpha);

    // The mip levels of a draw from the GS's TEX1 register (MXL, MMIN, LCM, L, K); MMIN 0 / 1 samples level 0 only.
    Material::Mipmap mipmapOf(uint64_t tex1);

    // PS2 screen space as the game draws to it: the screen point at the window's top-left corner and the size that
    // fills the window (the GS XYOFFSET and the frame size).
    struct Screen
    {
        float originX = 2048.0f - 320.0f, originY = 2048.0f - 256.0f;
        float width = 640.0f, height = 512.0f;
        float depthMax = 16777215.0f; // the Z buffer's range (24-bit)
        float gsZScale = 1.0f;        // GS Z per unit of the matrices' z / w
    };

    // The draw lists published during one game frame, folded as the reference record's `draws` field: per list (kind
    // 1 the 3D frame, 2 the 2D overlay, 3 a movie picture) h = XXH64 over the list, then d = XXH64({d, h}).
    struct FrameDraws
    {
        uint64_t hash = 0;
        uint32_t batches = 0, vertices = 0, lists = 0;
    };

    class Renderer
    {
    public:
        static Renderer &instance();

        // ---- Game thread ----
        void beginFrame(const Screen &screen);
        // Triangles (three vertices each) with an object-to-screen matrix: column c is matrix[4c..4c+3], screen point =
        // M * (x, y, z, 1), then divided by w (as a VU's projection).
        void draw(const Material &material, const float matrix[16], const Vertex *vertices, uint32_t count);
        // The same with the texture handed over, decoded by the port from its game's own data.
        void draw(const Material &material, const float matrix[16], const Vertex *vertices, uint32_t count,
                  std::shared_ptr<const Texture> texture);
        // Draws a port assembles in place (Shinobido's GS translator), without the copy draw() makes: appendVertices
        // gives room for `count` more vertices at the end of the frame being built (the pointer good until the next
        // append), builtVertices how many it holds; drawRange adds a batch over vertices already there (first, count:
        // two batches may share a range, as a two-pass draw's do). continueFrame starts the frame as beginFrame does
        // but keeps the vertices appended since the last frame ended (beginFrame empties them).
        Vertex *appendVertices(uint32_t count);
        uint32_t builtVertices() const { return static_cast<uint32_t>(m_building.vertices.size()); }
        void drawRange(const Material &material, const float matrix[16], uint32_t first, uint32_t count,
                       std::shared_ptr<const Texture> texture);
        void continueFrame(const Screen &screen);
        // A port's 2D drawn natively: screen-space triangles (the GS's primitive coordinates over 16) over the frame, in
        // submission order, without depth; publishOverlay at the game frame's end shows them until the next publish.
        void drawOverlay(const Material &material, const Vertex *vertices, uint32_t count, std::shared_ptr<const Texture> texture);
        void publishOverlay();
        // The overlay's GS coordinates mapped to the window by this screen instead of the frame being built's.
        void publishOverlay(const Screen &screen);
        // A picture under the overlay (a movie frame), at (x, y, width, height) in the screen's GS coordinates; held:
        // until clearBackdrop or the next one. (u, v): the part of the texture that is the picture, from its corner (1, 1:
        // all of it); a texture rounded up to powers of two (a 640 x 448 picture in a 1024 x 512 one) shows only that.
        void setBackdrop(std::shared_ptr<const Texture> picture, const Screen &screen, float x, float y, float width,
                         float height, bool held = false, float u = 1.0f, float v = 1.0f);
        void clearBackdrop();
        void endFrame();
        // Depth a game reads back (TMB's lens flares): asked for with wantDepth, given at a GS screen point as GS Z from
        // the frame presented last (read back one present late, by tiles around the points asked for). False while
        // nothing presents (headless) and for a point not read yet.
        void wantDepth();
        bool depthAt(float gsX, float gsY, uint32_t &gsZ);
        // Blocking depth reads, for a run that presents only when the port asks (a headless test run): each present
        // reads the tiles depthAt asked for since the last read at once, keeps only those, and takes no account of the
        // time. depthAt then answers from the frame presented last, whatever the GPU's pace: the same frames give the
        // same depth on every run. Off (the window): reads stay asynchronous and one present late.
        void setDepthBlocking(bool on);
        // The serial of the frame depthAt reads (0 before any read).
        uint64_t depthFrame();
        // The picture a game reads back from its frame buffer (Steambot Chronicles' menus, drawn over a half-size copy of
        // the screen): the next present's picture (the frame, the movie and display pictures and the 2D, before anything
        // the window draws over them), its rectangle (x, y, width, height) in the frame's screen pixels (from the Screen's
        // origin, 0 .. width / height, rows top-down) averaged down to outWidth x outHeight, RGBA (R in the low byte, rows
        // top-down, alpha 0x80). Waits up to timeoutMs for that present; false at once when nothing has presented in the
        // last second (headless), and on a timeout.
        bool readPicture(float x, float y, float width, float height, int outWidth, int outHeight, std::vector<uint32_t> &rgba,
                         int timeoutMs = 500);
        // An auxiliary image a game reads back (Material::target 1..7, 9..15: a draw that copied the frame so far into it,
        // Breath of Fire: Dragon Quarter's memory card picture, taken in the middle of a frame that is presented faded):
        // the image as it is once a frame published by now has been drawn, all of it, RGBA (R in the low byte, rows
        // top-down as the screen's, alpha 0x80), and its size. Called on the game's thread after the frame drawing into
        // the image was published (its end); waits up to timeoutMs for a present showing that frame or a later one. False
        // at once when nothing has presented in the last second (headless), for an image no frame has drawn, and on a
        // timeout.
        bool readImage(uint8_t image, int &width, int &height, std::vector<uint32_t> &rgba, int timeoutMs = 500);
        // The frame being built's GS Z per unit of z / w.
        float gsZScale() const { return m_building.screen.gsZScale; }
        // A port's numbering of its draw groups (kept: the platform layer may sort by it).
        void setStreamDraws(bool on) { m_streamDraws = on; }
        void beginGroup(uint64_t group) { m_group = group; }
        // The port's frame is the whole picture (the window shows only what is presented: its frame, a movie's
        // backdrop, the 2D).
        void setPresentsAlone(bool on) { m_presentsAlone = on; }
        bool presentsAlone() const { return m_enabled && m_presentsAlone; }
        // The rectangle the next draws are clipped to, in GS primitive coordinates, until set again; clearClip: none.
        void setClip(float x0, float y0, float x1, float y1)
        {
            m_clip[0] = x0;
            m_clip[1] = y0;
            m_clip[2] = x1;
            m_clip[3] = y1;
        }
        void clearClip() { setClip(0, 0, 0, 0); }
        // What the frame starts from (the game's clear: a background or fog colour, R in the low byte).
        void setClearColour(uint32_t rgb) { m_clearColour.store(rgb, std::memory_order_relaxed); }
        uint32_t clearColour() const { return m_clearColour.load(std::memory_order_relaxed); }
        // Frames faster than the game's: each object's batches keyed by something stable from one game frame to the
        // next (setKey), drawn between the two frames' matrices. base: what the object is without telling alike ones
        // apart (0: the key alone). setKey also ends the parts setParts gave.
        void setKey(uint64_t key, uint64_t base = 0)
        {
            m_key = key;
            m_keyBase = base != 0u ? base : key;
            m_hasParts = false;
        }
        // The keyed batches that follow are camera x object (columns, as draw()'s matrix, which must be their product).
        void setParts(const float camera[16], const float object[16])
        {
            std::copy(camera, camera + 16, m_camera);
            std::copy(object, object + 16, m_object);
            m_hasParts = true;
        }
        // Screen-space triangles whose vertices move from frame to frame: triangle i is ids[i] (0: none).
        void drawTracked(const Material &material, const Vertex *vertices, uint32_t count, std::shared_ptr<const Texture> texture,
                         const uint64_t *ids);
        // A keyed draw whose vertices move in its object's space from frame to frame (a skinned character's pose): as
        // draw(), the key and parts kept; triangle i is ids[i] (0: none, ids unique in the frame). While the object is
        // matched to the older frame (setKey: not new, not a teleport or a cut), each tracked triangle's corners are
        // drawn between where the older frame had them and where the newer has them, in the object's space, under the
        // matrix between the two.
        void drawTracked(const Material &material, const float matrix[16], const Vertex *vertices, uint32_t count,
                         std::shared_ptr<const Texture> texture, const uint64_t *ids);
        // The window's frame rate: 0 the game's (each published frame shown once, as it comes: the default), -1 the
        // monitor's (vsync; frames between the game's drawn interpolated), n > 0 that many a second (no vsync).
        // Interpolation needs the port's own frame (presentsAlone); otherwise frames are shown as they come whatever
        // the rate. present() then draws the window's clock one game frame behind the newest frame: each keyed object
        // found in the older frame too with its matrix between the two (setKey, setParts), each tracked triangle with
        // its corners between (drawTracked). Moved from the fork's native_renderer (phase 4, M4b).
        void setFrameRate(int rate) { m_frameRate.store(rate, std::memory_order_relaxed); }
        int frameRate() const { return m_frameRate.load(std::memory_order_relaxed); }
        // The game's own frame rate as it publishes (its frames a second, smoothed; 0 before two frames came in a row).
        double gameFrameRate() const;
        // At the monitor's rate on a monitor at the game's own (the window decides: within 1 %), there is nothing to draw
        // between: each game frame is shown once on its refresh, as at the game's rate, the game's frames ending on the
        // refreshes (FramePacer::displayPeriodUs). Interpolated instead, the game's 60 and the refreshes' drifted apart
        // and 4 to 18 pictures in 2 s held a refresh too long at 60 game frames a second (VP2S user, 2026-12-08).
        void setMonitorAtGameRate(bool on) { m_monitorAtGameRate.store(on, std::memory_order_relaxed); }
        bool monitorAtGameRate() const { return m_monitorAtGameRate.load(std::memory_order_relaxed); }
        bool interpolating() const
        {
            return frameRate() != 0 && !(frameRate() < 0 && monitorAtGameRate()) && m_presentsAlone && !m_streamDraws && m_enabled;
        }
        // What the last present() drew: when, the two published frames (their serials, from = 0: none) and how far
        // between them (1: the newer as it is).
        struct PresentInfo
        {
            double time = 0.0;
            uint64_t from = 0, to = 0;
            float alpha = 1.0f;
            uint32_t interpolatedBatches = 0, keyedBatches = 0, trackedTriangles = 0, trackedInterpolated = 0;
        };
        PresentInfo lastPresent() const { return m_lastPresent; }
        bool enabled() const { return m_enabled; }
        void setEnabled(bool on) { m_enabled = on; }

        void setTargetSize(uint8_t n, uint16_t width, uint16_t height) {
            if (n > 0 && n < Material::kAuxiliaryImages && n != Material::kPreviousFrame) m_targetSize[n].store(uint32_t(width) << 16 | height);
        }
        void setTargetSharesDepth(uint8_t n, bool share) {
            if (n > 0 && n < Material::kAuxiliaryImages && n != Material::kPreviousFrame) {
                if (share) m_sharedDepth.fetch_or(1u << n);
                else m_sharedDepth.fetch_and(~(1u << n));
            }
        }

        // ---- What a frame is ----
        struct Batch
        {
            Material material;
            float matrix[16] = {};
            uint32_t first = 0, count = 0;
            uint64_t group = 0;
            uint64_t key = 0;
            uint64_t base = 0;
            bool hasParts = false;
            float camera[16] = {}, object[16] = {};
            int32_t idFirst = -1; // drawTracked: its triangles' ids from Frame::triangleIds[idFirst]
            float clip[4] = {0, 0, 0, 0}; // setClip's (x0, y0, x1, y1); x1 <= x0: none
            std::shared_ptr<const Texture> texture;
        };
        struct Frame
        {
            Screen screen;
            std::vector<Vertex> vertices;
            std::vector<Batch> batches;
            std::vector<uint64_t> triangleIds;
            uint64_t serial = 0;
            double time = 0.0; // when it was published (seconds, the host's steady clock); a held backdrop: 1e300
            // Interpolation, built at publishing while the frame rate is not the game's: key -> its first batch, base ->
            // each object's first batch, a tracked triangle's id -> its first vertex; the frame's time on the smoothed
            // clock the window follows, and whether it follows the one before it (false after a pause in publishing: a
            // load, nothing to interpolate across).
            std::unordered_map<uint64_t, uint32_t> keys;
            std::unordered_map<uint64_t, std::vector<uint32_t>> bases;
            std::unordered_map<uint64_t, uint32_t> tracked;
            double pts = 0.0;
            bool continuous = false;
            // The 2D published with it (publishOverlay before its endFrame): drawn with it while interpolating, so the
            // 2D keeps step with the 3D shown a game frame behind.
            std::shared_ptr<const Frame> overlay;
        };

        // ---- Present thread ----
        // Draws the latest frame (with the movie picture, the display picture and the 2D) into the given rectangle of
        // the window (pixels from its top left; the current framebuffer, its viewport the window); false when there is
        // nothing to draw yet.
        bool present(float x, float y, float width, float height);
        // Called by present() when it draws to the window (framebuffer 0), once the 3D picture (or a movie's) is there
        // and before the 2D (HUD, menus) goes over it: a post-process injector renders its effects at that point so
        // they leave the 2D alone (ReShade, bozo/app/reshade_bridge). width, height: the window's, in pixels.
        // present() binds its own state again afterwards.
        using BeforeOverlay = void (*)(void *user, int width, int height);
        void setBeforeOverlay(BeforeOverlay hook, void *user)
        {
            m_beforeOverlay = hook;
            m_beforeOverlayUser = user;
        }
        // Waits up to timeout seconds for a frame (or a movie picture) published after the one counted in seen, and
        // counts it there: the window shows each game frame once, on the game's clock.
        bool waitForFrame(uint64_t &seen, double timeout);
        // The 3D's own resolution against the window rectangle's (0.25 to 4), drawn at that size then filtered to it.
        void setRenderScale(float scale) { m_renderScale.store(std::clamp(scale, 0.25f, 4.0f), std::memory_order_relaxed); }
        float renderScale() const { return m_renderScale.load(std::memory_order_relaxed); }
        // Texture assets (Texture::asset) drawn from scaled copies (bozo/render/texture_upscale.h); off (factor 1) by default.
        // Independent of the render scale. A copy not made yet draws the texture as it is meanwhile.
        void setTextureUpscale(TextureUpscale upscale)
        {
            m_textureUpscale.store(static_cast<uint32_t>(upscale.factor) | static_cast<uint32_t>(upscale.filter) << 8, std::memory_order_relaxed);
        }
        TextureUpscale textureUpscale() const
        {
            const uint32_t packed = m_textureUpscale.load(std::memory_order_relaxed);
            return TextureUpscale{static_cast<uint8_t>(packed & 0xffu), static_cast<UpscaleFilter>(packed >> 8)};
        }
        // Texture smoothing (a PC option, off by default): a frame draw whose material has no mip levels of its own
        // (Material::mipmap.levels 0, not nearest) samples levels made from its texture at upload, trilinear, by the screen
        // footprint: distant textures stop shimmering. 0 off (level 0 only, as the GS samples a texture without levels),
        // 1 trilinear, 2..16 trilinear with that much anisotropic filtering (as far as the GPU goes). Live.
        void setTextureSmoothing(int level) { m_textureSmoothing.store(std::clamp(level, 0, 16), std::memory_order_relaxed); }
        int textureSmoothing() const { return m_textureSmoothing.load(std::memory_order_relaxed); }
        // Sharp pixels (a PC option, off by default): a magnified draw the GS samples point by point (Material::nearest:
        // a HUD, menus, fonts) samples between texels only within one screen pixel of their edges, so every texel is
        // drawn the same size at a scale that is not whole (point sampled, some took a pixel more than others) and its
        // edges stay sharp. Within Material::uvBounds when the draw has them. Live.
        void setSharpPixels(bool on) { m_sharpPixels.store(on, std::memory_order_relaxed); }
        bool sharpPixels() const { return m_sharpPixels.load(std::memory_order_relaxed); }
        // GS colour arithmetic (a port's choice, off by default): scene draws compute in bytes and truncate where the GS
        // does: the filtered texel, the interpolated vertex colour, texel x colour / 128 and the fog
        // ((F x C + (255 - F) x FOG) / 256). Image passes (frame copies, filters, levels, chains) store their result
        // truncated to bytes, where the target would round. Off, all compute exactly (rounded once, on store), a little
        // brighter. Live.
        // On, a GS blend whose C is the source alpha also blends in the shader (against a copy of the target) when its As
        // can pass 0x80 (a texel's or a vertex's alpha above it): the GS reads As up to 0xFF, (Cs - Cd) x 1.56 + Cd for 0xC8,
        // where the GPU's blender holds alpha to 1.0.
        void setGsArithmetic(bool on) { m_gsArithmetic.store(on, std::memory_order_relaxed); }
        bool gsArithmetic() const { return m_gsArithmetic.load(std::memory_order_relaxed); }

        // The GS's additive blend in bytes (a port's choice, off by default): a Material::Blend::Additive draw adds
        // floor(Cs x As / 128), as the GS adds each layer (ALPHA 0x48), where the blender would add Cs x As exactly and
        // round once. A faint layer the GS truncates to nothing then adds nothing: a stack of them (Steambot
        // Chronicles' light beams, eight layers of a few levels each) no longer brightens what the GS leaves dark. Exact:
        // the shader truncates the term, the blender adds it (ONE, ONE). Live.
        void setGsAdditiveArithmetic(bool on) { m_gsAdditiveArithmetic.store(on, std::memory_order_relaxed); }
        bool gsAdditiveArithmetic() const { return m_gsAdditiveArithmetic.load(std::memory_order_relaxed); }
        // The GS's alpha blend in bytes (a port's choice, off by default): a Material::Blend::Alpha draw, or a GS blend
        // of that form ((Cs - Cd) x As / 128 + Cd, ALPHA 0x44), ends as floor(...) where the blender rounds to nearest.
        // Many faint layers into one image (Jade Cocoon 2's Wind Forest dust: thousands of low-alpha squares a frame)
        // then build up as the GS builds them, where rounding each to nearest came out 7% brighter. The shader sends the
        // source term premultiplied, Cs x As / 128 less just under half a level (not below 0), and the blender adds
        // Cd x (1 - As / 128) and rounds: the floor of the sum. As above 0x80 counts as 0x80. Live.
        void setGsAlphaArithmetic(bool on) { m_gsAlphaArithmetic.store(on, std::memory_order_relaxed); }
        bool gsAlphaArithmetic() const { return m_gsAlphaArithmetic.load(std::memory_order_relaxed); }
        // Anti-aliasing (a PC option, off by default): the frame's 3D drawn into a multisampled target with that many
        // samples a pixel (2, 4 or 8, as far as the GPU goes; 0 or 1 none), resolved wherever the frame is read (its
        // copies, the depth tiles, the present). Live.
        void setAntiAliasing(int samples) { m_antiAliasing.store(std::clamp(samples, 0, 16), std::memory_order_relaxed); }
        int antiAliasing() const { return m_antiAliasing.load(std::memory_order_relaxed); }
        // Present thread: frees the GPU objects (before the context goes).
        void releaseGpu();

        // ---- The published frames ----
        // The latest published 3D frame, overlay and backdrop (null: none yet).
        std::shared_ptr<const Frame> published() const;
        std::shared_ptr<const Frame> publishedOverlay() const;
        std::shared_ptr<const Frame> backdrop() const;
        uint64_t publishes() const;
        // The draw lists published since the last call, folded (the reference record's `draws`), and restarted: the
        // host takes it at each game frame's end.
        FrameDraws takeFrameDraws();
        // Whether the draw lists are folded into that digest (on by default: the call-log checks and a record need it).
        // A host that never takes it (free play, no record written) turns it off: hashing every vertex a frame is
        // ~0.25 ms of a busy 1P frame.
        void setDrawDigest(bool on) { m_digestDraws = on; }

    private:
        Renderer();
        ~Renderer();
        void startBuilding(const Screen &screen);
        void noteDrawList(const Frame &frame, uint64_t kind);
        struct Gpu;
        void drawOverlay(const Frame &overlay, float x, float y, float width, float height); // present thread
        void readDepthTiles(int width, int height, const Screen &screen, uint64_t frame);                    // present thread

        Frame m_building;
        Frame m_overlayBuilding;
        bool m_digestDraws = true;
        // Published frames come back here when their last holder lets go (their vectors' capacity kept), and the next
        // frame is built in one: a busy frame's vertices (several MB) were a fresh allocation, grown by doubling and
        // its pages touched for the first time, every frame. Shared with the frames' deleters (any thread).
        struct FramePool
        {
            std::mutex mutex;
            std::vector<Frame *> free;
            ~FramePool();
        };
        std::shared_ptr<FramePool> m_pool = std::make_shared<FramePool>();
        // A published frame holding m_building's content (m_building gets a recycled frame's emptied vectors).
        std::shared_ptr<Frame> takeBuilt(Frame &building);
        bool m_enabled = false;
        bool m_presentsAlone = false;
        BeforeOverlay m_beforeOverlay = nullptr; // present thread
        void *m_beforeOverlayUser = nullptr;
        bool m_streamDraws = false;
        uint64_t m_group = 0;
        float m_clip[4] = {0, 0, 0, 0};
        std::atomic<uint32_t> m_clearColour{0};
        std::atomic<uint32_t> m_targetSize[Material::kAuxiliaryImages]{};
        std::atomic<uint32_t> m_sharedDepth{0};
        std::atomic<int> m_frameRate{0};
        std::atomic<bool> m_monitorAtGameRate{false};
        uint64_t m_key = 0, m_keyBase = 0;
        bool m_hasParts = false;
        float m_camera[16] = {}, m_object[16] = {};
        mutable std::mutex m_mutex;
        std::shared_ptr<const Frame> m_published, m_overlayPublished, m_backdrop;
        uint64_t m_publishes = 0, m_serial = 0;
        std::condition_variable m_publishedChanged;
        FrameDraws m_draws;
        std::atomic<float> m_renderScale{1.0f};
        std::atomic<uint32_t> m_textureUpscale{1u};
        std::atomic<int> m_textureSmoothing{0};
        std::atomic<bool> m_sharpPixels{false};
        std::atomic<bool> m_gsArithmetic{false};
        std::atomic<bool> m_gsAdditiveArithmetic{false};
        std::atomic<bool> m_gsAlphaArithmetic{false};
        std::atomic<int> m_antiAliasing{0};

        // Interpolation's frames (newest last, a few game frames' worth) and the clock they are placed on, under m_mutex.
        std::deque<std::shared_ptr<const Frame>> m_history;
        double m_interval = 1.0 / 60.0; // the publishing interval, smoothed (whatever the frame rate)
        double m_lastPublish = 0.0;     // the last endFrame's time
        bool m_intervalKnown = false;
        double m_late = 0.0;            // how late frames come against their place on the clock, recent worst (decaying)
        // Present thread: picks the two frames to draw between and how far; false: none yet.
        bool pickInterpolated(std::shared_ptr<const Frame> &from, std::shared_ptr<const Frame> &to, float &alpha, double now);
        // Present thread: which of the older frame's objects each keyed batch of the newer one is, once per pair of
        // frames, and how it is drawn between them.
        enum : uint8_t
        {
            kUnmatched = 0,
            kLerp = 1,     // between the two
            kSpin = 2,     // turned over 90 degrees (a wheel): its place between, its turn the newer frame's
            kTeleport = 3, // moved too far (a respawn): as the newer frame has it
        };
        struct Match
        {
            uint64_t from = 0, to = 0;     // the frames' serials
            std::vector<int32_t> previous; // per batch of the newer: the older's batch with its matrix (-1: none)
            std::vector<uint8_t> kind;
            std::vector<uint8_t> cut;      // its view cut away (the camera): as the newer frame has it
            std::unordered_map<uint64_t, bool> cutViews;
        } m_match;
        void matchFrames(const Frame &from, const Frame &to);
        std::vector<Vertex> m_trackedScratch; // present thread: a tracked batch's vertices as drawn
        PresentInfo m_lastPresent;            // present thread

        // Present thread.
        std::shared_ptr<Gpu> m_gpu;
        std::shared_ptr<const Frame> m_shown;
        // The window depth read back, by tiles of kDepthTile x kDepthTile pixels (top-down, key ty << 32 | tx; rows
        // top-down in the tile, 1 past the target's edge): only around the pixels depthAt was asked for lately (the lens
        // flares' few samples), not the whole frame each present.
        static constexpr int kDepthTile = 32;
        std::atomic<double> m_depthWantedAt{-10.0}; // wantDepth()'s time (seconds)
        std::mutex m_depthMutex;
        std::unordered_map<uint64_t, std::vector<float>> m_depthTiles; // of the frame presented last (or the one before)
        std::unordered_map<uint64_t, double> m_depthTilesWanted;       // tile -> when depthAt last asked for it (seconds)
        int m_depthWidth = 0, m_depthHeight = 0;
        bool m_depthBlocking = false;
        uint64_t m_depthFrame = 0;
        Screen m_depthScreen;
        // readPicture's request, taken by the next present (readPictureNow).
        struct PictureRequest
        {
            float x = 0, y = 0, width = 0, height = 0;
            int outWidth = 0, outHeight = 0;
            uint64_t serial = 0, served = 0;
            std::vector<uint32_t> rgba;
        };
        std::mutex m_pictureMutex;
        std::condition_variable m_pictureServed;
        PictureRequest m_picture;
        std::atomic<bool> m_pictureWanted{false};
        std::atomic<double> m_presentedAt{-10.0}; // the last present's time (seconds)
        void readPictureNow(float x, float y, float width, float height, const Screen &screen, unsigned framebuffer);
        // readImage's request, taken by the first present showing a frame of serial `after` or later (readImageNow).
        struct ImageRequest
        {
            uint8_t image = 0;
            uint64_t after = 0; // the latest published frame's serial when asked
            uint64_t serial = 0, served = 0;
            int width = 0, height = 0;
            bool ok = false;
            std::vector<uint32_t> rgba;
        };
        std::mutex m_imageMutex;
        std::condition_variable m_imageServed;
        ImageRequest m_image;
        std::atomic<bool> m_imageWanted{false};
        void readImageNow();
    };
}
