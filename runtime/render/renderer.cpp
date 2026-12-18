// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The native renderer's game-thread side (bozo/render/renderer.h), moved from the fork's native_renderer.cpp: frames,
// batches, the overlay and the backdrop, published for the platform layer (render/present_gl.cpp draws them); published
// lists are hashed as the reference harness does (the `draws` field: TMB_Recomp docs/REFERENCE_HARNESS.md).
#include "bozo/render/renderer.h"

#include "bozo/hash.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace bozo::render
{
    namespace
    {
        // A texture's identity in the draw-list hash: XXH64 of its RGBA texels seeded with XXH64 of {width, height}
        // (0 for none), remembered per texture object while it lives.
        uint64_t textureIdentity(const std::shared_ptr<const Texture> &texture)
        {
            if (!texture)
                return 0u;
            struct Known
            {
                std::weak_ptr<const Texture> texture;
                uint64_t hash = 0;
            };
            static std::mutex s_mutex;
            static std::unordered_map<const Texture *, Known> s_known;
            std::lock_guard<std::mutex> lock(s_mutex);
            Known &known = s_known[texture.get()];
            if (known.texture.expired() || known.texture.lock() != texture)
            {
                const uint32_t size[2] = {texture->width, texture->height};
                known.texture = texture;
                known.hash = hash::xxh64(texture->rgba.data(), texture->rgba.size() * sizeof(uint32_t),
                                         hash::xxh64(size, sizeof(size), 0));
                for (const std::vector<uint32_t> &level : texture->levels)
                    known.hash = hash::xxh64(level.data(), level.size() * sizeof(uint32_t), known.hash);
                if (s_known.size() > 65536u) // a long run: start again rather than grow
                {
                    const uint64_t h = known.hash;
                    s_known.clear();
                    s_known[texture.get()] = Known{texture, h};
                    return h;
                }
            }
            return known.hash;
        }

        constexpr float kScreenSpace[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

        double secondsNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    }

    Material::Blend blendOf(uint64_t alpha)
    {
        const uint32_t a = alpha & 3u, b = (alpha >> 2) & 3u, c = (alpha >> 4) & 3u, d = (alpha >> 6) & 3u;
        if (a == b && d == 1u) return Material::Blend::AlphaOnly;
        if (a == 1u && b == 2u && c == 0u && d == 0u) return Material::Blend::DestinationBySource;
        if (a == b && d == 0u)
            return Material::Blend::Opaque;
        if (a == 0u && b == 2u && d == 1u)
            return c == 1u ? Material::Blend::AdditiveByDestination : Material::Blend::Additive;
        return Material::Blend::Alpha;
    }

    Material::Mipmap mipmapOf(uint64_t tex1)
    {
        Material::Mipmap mip;
        const uint32_t mmin = (tex1 >> 6) & 7u;
        if (mmin < 2u || mmin > 5u)
            return mip;
        mip.levels = static_cast<uint8_t>(std::min<uint64_t>((tex1 >> 2) & 7u, 6u));
        mip.linearTexel = mmin >= 4u;
        mip.linearLevels = (mmin & 1u) != 0u;
        mip.lod = (tex1 & 1u) != 0u ? Material::Mipmap::Lod::Fixed : Material::Mipmap::Lod::FromQ;
        mip.shift = static_cast<uint8_t>((tex1 >> 19) & 3u);
        const int32_t k = static_cast<int32_t>(static_cast<uint32_t>(tex1 >> 32) << 20) >> 20;
        mip.bias = static_cast<float>(k) / 16.0f;
        return mip;
    }

    Renderer::Renderer() = default;
    Renderer::~Renderer() = default;

    Renderer &Renderer::instance()
    {
        static Renderer renderer;
        return renderer;
    }

    Renderer::FramePool::~FramePool()
    {
        for (Frame *f : free)
            delete f;
    }

    std::shared_ptr<Renderer::Frame> Renderer::takeBuilt(Frame &building)
    {
        Frame *out = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_pool->mutex);
            if (!m_pool->free.empty())
            {
                out = m_pool->free.back();
                m_pool->free.pop_back();
            }
        }
        if (!out)
            out = new Frame;
        std::swap(*out, building); // building now holds the recycled frame's old content (emptied by startBuilding)
        std::shared_ptr<FramePool> pool = m_pool;
        return std::shared_ptr<Frame>(out, [pool](Frame *f)
        {
            // Emptied here, by whichever thread let go last (as the frame's destruction was); the capacity stays.
            f->vertices.clear();
            f->batches.clear();
            f->triangleIds.clear();
            f->keys.clear();
            f->bases.clear();
            f->tracked.clear();
            std::lock_guard<std::mutex> lock(pool->mutex);
            if (pool->free.size() < 8u)
                pool->free.push_back(f);
            else
                delete f;
        });
    }

    void Renderer::noteDrawList(const Frame &frame, uint64_t kind)
    {
        if (!m_digestDraws)
            return;
        static_assert(sizeof(Vertex) == 32u, "Vertex: eight 4-byte fields, no padding");
        uint64_t h = hash::xxh64(&kind, sizeof(kind), 0);
        for (const Batch &batch : frame.batches)
        {
            const Material &m = batch.material;
            const uint64_t words[8] = {m.tex0, m.texa, m.region,
                                       static_cast<uint64_t>(m.textured) | static_cast<uint64_t>(m.blend) << 8 |
                                           static_cast<uint64_t>(m.alphaRef) << 16 | static_cast<uint64_t>(m.alphaTest) << 24 |
                                           static_cast<uint64_t>(m.depthTest) << 25 | static_cast<uint64_t>(m.depthWrite) << 26 |
                                           static_cast<uint64_t>(m.clampU) << 27 | static_cast<uint64_t>(m.clampV) << 28 |
                                           static_cast<uint64_t>(m.fog) << 29 | static_cast<uint64_t>(m.sampleTarget) << 30 |
                                           static_cast<uint64_t>(m.fromGsContext) << 31 | static_cast<uint64_t>(m.alphaBlend) << 32 |
                                           static_cast<uint64_t>(m.context) << 40 | static_cast<uint64_t>(m.smoothFar) << 48,
                                       m.fogColour, textureIdentity(batch.texture), batch.count, 0u};
            h = hash::xxh64(words, sizeof(words), h);
            if (m.uvBounds[2] > m.uvBounds[0] && m.uvBounds[3] > m.uvBounds[1])
                h = hash::xxh64(m.uvBounds, sizeof(m.uvBounds), h);
            if (m.directColour)
                h = hash::xxh64(&m.directColour, sizeof(m.directColour), h);
            if(m.fromFrame || m.target || m.source || m.nearest) {
                const uint64_t extended=uint64_t(m.fromFrame) | uint64_t(m.target)<<8 | uint64_t(m.source)<<16 |
                    uint64_t(m.nearest)<<24 | uint64_t(m.frameWidth)<<32 | uint64_t(m.frameHeight)<<48;
                h=hash::xxh64(&extended,sizeof(extended),h);
            }
            if(m.frameDepth)
                h=hash::xxh64(&m.frameDepth,sizeof(m.frameDepth),h);
            if(m.frameAverage)
                h=hash::xxh64(&m.frameAverage,sizeof(m.frameAverage),h);
            if(m.frameSourceAlpha)
                h=hash::xxh64(&m.frameSourceAlpha,sizeof(m.frameSourceAlpha),h);
            if (m.alphaWeightedFilter)
                h = hash::xxh64(&m.alphaWeightedFilter, sizeof(m.alphaWeightedFilter), h);
            if(m.depthFromTexture)
                h=hash::xxh64(&m.depthFromTexture,sizeof(m.depthFromTexture),h);
            if (m.depthOffsetSlope != 0.0f || m.depthOffsetUnits != 0.0f)
            {
                const float offset[2] = {m.depthOffsetSlope, m.depthOffsetUnits};
                h = hash::xxh64(offset, sizeof(offset), h);
            }
            if (m.useQ || m.gsBlend || m.colourMask != 0xFu || m.alphaFunc != Material::AlphaFunc::Greater || m.depthGreater)
            {
                const uint64_t gs = uint64_t(m.useQ) | uint64_t(m.gsBlend) << 1 | uint64_t(m.depthGreater) << 2 | uint64_t(m.alphaFunc) << 8 |
                                    uint64_t(m.colourMask) << 16 | uint64_t(m.blendA) << 24 | uint64_t(m.blendB) << 32 | uint64_t(m.blendC) << 40 |
                                    uint64_t(m.blendD) << 48 | uint64_t(m.blendFix) << 56;
                h = hash::xxh64(&gs, sizeof(gs), h);
            }
            if (m.textureFunction != Material::TextureFunction::Modulate || !m.textureAlpha)
            {
                const uint64_t tfx = uint64_t(m.textureFunction) | uint64_t(m.textureAlpha) << 8;
                h = hash::xxh64(&tfx, sizeof(tfx), h);
            }
            if (m.stencilOp != Material::StencilOp::None || m.stencilNotZero || m.stencilPositive || m.stencilClear)
            {
                const uint64_t stencil = uint64_t(m.stencilOp) | uint64_t(m.stencilNotZero) << 8 | uint64_t(m.stencilClear) << 9 |
                                         uint64_t(m.stencilDepthFail) << 10 | uint64_t(m.stencilPositive) << 11;
                h = hash::xxh64(&stencil, sizeof(stencil), h);
            }
            if (m.mipmap.levels != 0u)
            {
                uint32_t bias = 0;
                std::memcpy(&bias, &m.mipmap.bias, sizeof(bias));
                const uint64_t mip = uint64_t(m.mipmap.levels) | uint64_t(m.mipmap.linearTexel) << 8 | uint64_t(m.mipmap.linearLevels) << 9 |
                                     uint64_t(m.mipmap.lod) << 16 | uint64_t(m.mipmap.shift) << 24 | uint64_t(bias) << 32;
                h = hash::xxh64(&mip, sizeof(mip), h);
            }
            h = hash::xxh64(batch.matrix, sizeof(batch.matrix), h);
            if (m.lines)
            {
                const uint64_t tag = 0x4c494e4553000000ull;
                h = hash::xxh64(&tag, sizeof(tag), h);
            }
            if (m.levels.enabled)
            {
                const uint64_t tag = 0x434f4c4f55524c56ull;
                h = hash::xxh64(&tag, sizeof(tag), h);
                h = hash::xxh64(m.levels.gain, sizeof(m.levels.gain), h);
                h = hash::xxh64(m.levels.high, sizeof(m.levels.high), h);
                h = hash::xxh64(m.levels.low, sizeof(m.levels.low), h);
            }
            if (m.targetWidth || m.targetHeight) {
                const uint32_t size=uint32_t(m.targetWidth)<<16 | m.targetHeight;
                h=hash::xxh64(&size,sizeof(size),h);
            }
            if (m.imageProcessing) {
                const auto &p=*m.imageProcessing;
                const uint64_t tag=0x494d41474550524full;
                h=hash::xxh64(&tag,sizeof(tag),h);
                h=hash::xxh64(&p.radius,sizeof(p.radius),h);
                h=hash::xxh64(p.weights.data(),sizeof(float)*(p.radius+1),h);
                h=hash::xxh64(p.step.data(),sizeof(float)*2,h);
                h=hash::xxh64(&p.depthLookup,sizeof(p.depthLookup),h);
                if(p.depthLookup){h=hash::xxh64(&p.depthScale,sizeof(float),h);h=hash::xxh64(p.depthWeights.data(),sizeof(float)*256,h);
                    if(p.depthColours){const uint64_t colours=0x4445505448524742ull;h=hash::xxh64(&colours,sizeof(colours),h);}}
                h=hash::xxh64(&p.alphaSource,sizeof(p.alphaSource),h);
                h=hash::xxh64(&p.alphaScale,sizeof(float),h);
                if(p.paletteSource){h=hash::xxh64(&p.paletteSource,sizeof(p.paletteSource),h);h=hash::xxh64(p.paletteWeights.data(),sizeof(float)*3,h);}
                if(p.chainTaps){h=hash::xxh64(&p.chainTaps,sizeof(p.chainTaps),h);h=hash::xxh64(&p.chainColour,sizeof(float),h);
                    h=hash::xxh64(p.chainOffset.data(),sizeof(float)*p.chainTaps,h);h=hash::xxh64(p.chainAlpha.data(),sizeof(float)*p.chainTaps,h);}
            }
            h = hash::xxh64(batch.clip, sizeof(batch.clip), h);
            if (batch.first + static_cast<size_t>(batch.count) <= frame.vertices.size())
                h = hash::xxh64(frame.vertices.data() + batch.first, batch.count * sizeof(Vertex), h);
        }
        const uint64_t fold[2] = {m_draws.hash, h};
        m_draws.hash = hash::xxh64(fold, sizeof(fold), 0);
        m_draws.batches += static_cast<uint32_t>(frame.batches.size());
        m_draws.vertices += static_cast<uint32_t>(frame.vertices.size());
        ++m_draws.lists;
    }

    FrameDraws Renderer::takeFrameDraws()
    {
        const FrameDraws d = m_draws;
        m_draws = FrameDraws{};
        return d;
    }

    void Renderer::beginFrame(const Screen &screen) { startBuilding(screen); }

    void Renderer::startBuilding(const Screen &screen)
    {
        std::vector<Vertex> vertices = std::move(m_building.vertices);
        std::vector<Batch> batches = std::move(m_building.batches);
        std::vector<uint64_t> triangleIds = std::move(m_building.triangleIds);
        vertices.clear();
        batches.clear();
        triangleIds.clear();
        m_building = Frame{};
        m_building.screen = screen;
        m_building.vertices = std::move(vertices);
        m_building.batches = std::move(batches);
        m_building.triangleIds = std::move(triangleIds);
    }

    void Renderer::draw(const Material &material, const float matrix[16], const Vertex *vertices, uint32_t count)
    {
        draw(material, matrix, vertices, count, nullptr);
    }

    void Renderer::draw(const Material &material, const float matrix[16], const Vertex *vertices, uint32_t count,
                        std::shared_ptr<const Texture> texture)
    {
        if (count == 0u)
            return;
        const uint32_t first = builtVertices();
        m_building.vertices.insert(m_building.vertices.end(), vertices, vertices + count);
        try
        {
            drawRange(material, matrix, first, count, std::move(texture));
        }
        catch (...)
        {
            m_building.vertices.resize(first); // a batch refused: its vertices not kept
            throw;
        }
    }

    Vertex *Renderer::appendVertices(uint32_t count)
    {
        const size_t at = m_building.vertices.size();
        m_building.vertices.resize(at + count);
        return m_building.vertices.data() + at;
    }

    void Renderer::continueFrame(const Screen &screen)
    {
        std::vector<Vertex> kept = std::move(m_building.vertices);
        startBuilding(screen);
        m_building.vertices = std::move(kept);
    }

    void Renderer::drawRange(const Material &material, const float matrix[16], uint32_t first, uint32_t count,
                             std::shared_ptr<const Texture> texture)
    {
        if (count == 0u)
            return;
        if (static_cast<size_t>(first) + count > m_building.vertices.size())
            throw std::invalid_argument("native draw range past the frame's vertices");
        if (material.lines && (count % 2u != 0u || material.imageProcessing))
            throw std::invalid_argument("invalid native line batch");
        if ((material.targetWidth==0)!=(material.targetHeight==0) ||
            (material.targetWidth && (!material.target || material.targetWidth>4096 || material.targetHeight>4096)))
            throw std::invalid_argument("invalid per-draw image dimensions");
        if(material.imageProcessing){
            const auto &p=*material.imageProcessing;
            if(p.radius>16 || p.alphaSource>7 || (p.alphaSource && p.alphaSource==material.target) ||
               !std::isfinite(p.alphaScale) || p.alphaScale<0 || !std::isfinite(p.depthScale) || p.depthScale<0 ||
               !std::isfinite(p.step[0]) || !std::isfinite(p.step[1]) ||
               (p.radius && !material.fromFrame) || (p.depthLookup && p.radius))
                throw std::invalid_argument("invalid native image operation");
            for(unsigned i=0;i<=p.radius;++i)if(!std::isfinite(p.weights[i]) || p.weights[i]<0)
                throw std::invalid_argument("invalid native image kernel");
            if(p.depthColours && !p.depthLookup)throw std::invalid_argument("invalid native depth colours");
            if(p.paletteSource){
                if(p.paletteSource>7 || p.paletteSource==material.target || p.depthLookup || p.radius || p.chainTaps ||
                   !material.textured || !texture || texture->width < 256)
                    throw std::invalid_argument("invalid native palette lookup");
                for(float weight:p.paletteWeights)if(!(weight>=0 && weight<=128) || weight!=std::floor(weight))
                    throw std::invalid_argument("invalid native palette weights");
            }
            if(p.depthLookup)for(float weight:p.depthWeights)if(!std::isfinite(weight) || weight<0 || weight>1)
                throw std::invalid_argument("invalid native depth opacity");
            if(p.chainTaps){
                const bool axis=(p.step[0]!=0)!=(p.step[1]!=0);
                if(p.chainTaps>32 || p.radius || p.depthLookup || !material.fromFrame || !axis ||
                   !(p.chainColour>=0 && p.chainColour<=255) || p.chainColour!=std::floor(p.chainColour))
                    throw std::invalid_argument("invalid native image lerp chain");
                for(unsigned i=0;i<p.chainTaps;++i){const float sixteenths=p.chainOffset[i]*16;
                    if(!(std::abs(p.chainOffset[i])<=64) || sixteenths!=std::floor(sixteenths) ||
                       !(p.chainAlpha[i]>=0 && p.chainAlpha[i]<=128) || p.chainAlpha[i]!=std::floor(p.chainAlpha[i]))
                        throw std::invalid_argument("invalid native image lerp chain tap");}
            }
        }
        if (material.levels.enabled)
            for (unsigned c = 0; c < 3; ++c)
                if (!std::isfinite(material.levels.gain[c]) || material.levels.gain[c] < 0 ||
                    !std::isfinite(material.levels.high[c]) || material.levels.high[c] < 0 || material.levels.high[c] > 1 ||
                    !std::isfinite(material.levels.low[c]) || material.levels.low[c] < 0 || material.levels.low[c] > 1)
                    throw std::invalid_argument("native colour levels require finite nonnegative gain and normalized thresholds");
        Batch batch;
        batch.material = material;
        if(material.imageProcessing)batch.material.imageProcessing=std::make_shared<const Material::ImageProcessing>(*material.imageProcessing);
        std::memcpy(batch.matrix, matrix, sizeof(batch.matrix));
        batch.texture = std::move(texture);
        batch.first = first;
        batch.count = count;
        batch.key = m_key;
        batch.base = m_key != 0u ? m_keyBase : 0u;
        if (m_key != 0u && m_hasParts)
        {
            batch.hasParts = true;
            std::memcpy(batch.camera, m_camera, sizeof(batch.camera));
            std::memcpy(batch.object, m_object, sizeof(batch.object));
        }
        std::memcpy(batch.clip, m_clip, sizeof(batch.clip));
        batch.group = m_streamDraws ? m_group : 0u;
        m_building.batches.push_back(batch);
    }

    void Renderer::drawTracked(const Material &material, const Vertex *vertices, uint32_t count, std::shared_ptr<const Texture> texture,
                               const uint64_t *ids)
    {
        const size_t before = m_building.batches.size();
        const uint64_t key = m_key;
        const bool parts = m_hasParts;
        m_key = 0; // screen space: no matrix to interpolate
        m_hasParts = false;
        draw(material, kScreenSpace, vertices, count, std::move(texture));
        m_key = key;
        m_hasParts = parts;
        if (ids && m_building.batches.size() == before + 1u)
        {
            Batch &batch = m_building.batches.back();
            batch.idFirst = static_cast<int32_t>(m_building.triangleIds.size());
            m_building.triangleIds.insert(m_building.triangleIds.end(), ids, ids + count / 3u);
        }
    }

    void Renderer::drawTracked(const Material &material, const float matrix[16], const Vertex *vertices, uint32_t count,
                               std::shared_ptr<const Texture> texture, const uint64_t *ids)
    {
        const size_t before = m_building.batches.size();
        draw(material, matrix, vertices, count, std::move(texture));
        if (ids && m_building.batches.size() == before + 1u)
        {
            Batch &batch = m_building.batches.back();
            batch.idFirst = static_cast<int32_t>(m_building.triangleIds.size());
            m_building.triangleIds.insert(m_building.triangleIds.end(), ids, ids + count / 3u);
        }
    }

    void Renderer::drawOverlay(const Material &material, const Vertex *vertices, uint32_t count, std::shared_ptr<const Texture> texture)
    {
        if (material.levels.enabled)
            throw std::invalid_argument("native colour levels require a frame draw");
        if(material.imageProcessing || material.targetWidth || material.targetHeight)
            throw std::invalid_argument("native image processing requires a frame draw");
        if (material.lines)
            throw std::invalid_argument("native line batches require a frame draw");
        if (count == 0u || m_overlayBuilding.vertices.size() > (1u << 20))
            return; // (never published: a port that does not publish keeps the latest million vertices' worth out)
        Batch batch;
        batch.material = material;
        batch.material.depthTest = false;
        batch.material.depthWrite = false;
        std::memcpy(batch.matrix, kScreenSpace, sizeof(batch.matrix));
        batch.texture = std::move(texture);
        batch.first = static_cast<uint32_t>(m_overlayBuilding.vertices.size());
        batch.count = count;
        m_overlayBuilding.vertices.insert(m_overlayBuilding.vertices.end(), vertices, vertices + count);
        m_overlayBuilding.batches.push_back(batch);
    }

    void Renderer::publishOverlay() { publishOverlay(m_building.screen); }

    void Renderer::publishOverlay(const Screen &screen)
    {
        noteDrawList(m_overlayBuilding, 2u);
        auto overlay = std::make_shared<Frame>(std::move(m_overlayBuilding));
        m_overlayBuilding = Frame{};
        overlay->screen = screen;
        overlay->time = secondsNow();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_overlayPublished = std::move(overlay);
    }

    void Renderer::setBackdrop(std::shared_ptr<const Texture> picture, const Screen &screen, float x, float y, float width,
                               float height, bool held, float u, float v)
    {
        auto frame = std::make_shared<Frame>();
        frame->screen = screen;
        frame->time = held ? 1e300 : secondsNow(); // a picture not renewed for 0.2 s is no longer shown, unless held
        Batch batch;
        batch.material.textured = true;
        batch.material.blend = Material::Blend::Opaque;
        batch.material.depthTest = false;
        batch.material.depthWrite = false;
        std::memcpy(batch.matrix, kScreenSpace, sizeof(batch.matrix));
        batch.texture = std::move(picture);
        batch.first = 0;
        batch.count = 6;
        const float xs[2] = {x, x + width}, ys[2] = {y, y + height};
        Vertex corners[4];
        for (int i = 0; i < 4; ++i)
        {
            corners[i].x = xs[i & 1];
            corners[i].y = ys[i >> 1];
            corners[i].u = static_cast<float>(i & 1) * u;
            corners[i].v = static_cast<float>(i >> 1) * v;
            corners[i].rgba = 0x80808080u;
            corners[i].fog = 1.0f;
        }
        frame->vertices = {corners[0], corners[1], corners[2], corners[1], corners[3], corners[2]};
        frame->batches.push_back(batch);
        noteDrawList(*frame, 3u); // a movie's picture, by its content
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_backdrop = std::move(frame);
            ++m_publishes; // a movie's picture: shown when it comes (waitForFrame), as a game frame is
        }
        m_publishedChanged.notify_all();
    }

    void Renderer::clearBackdrop()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_backdrop.reset();
    }

    void Renderer::endFrame()
    {
        noteDrawList(m_building, 1u);
        std::shared_ptr<Frame> frame = takeBuilt(m_building);
        startBuilding(Screen{});
        m_key = 0;
        frame->time = secondsNow();
        // The keys only serve the frames drawn between the game's (present's matchFrames): a map entry per object each
        // frame otherwise. Moved from the fork's native_renderer.cpp, as the clock below.
        const bool interpolate = frameRate() != 0;
        if (interpolate)
        {
            for (uint32_t i = 0; i < frame->batches.size(); ++i)
                if (frame->batches[i].key != 0u)
                    frame->keys.emplace(frame->batches[i].key, i);
            for (const auto &[key, index] : frame->keys)
                frame->bases[frame->batches[index].base].push_back(index);
            for (const Batch &batch : frame->batches)
                if (batch.idFirst >= 0)
                    for (uint32_t i = 0; i < batch.count / 3u; ++i)
                        if (const uint64_t id = frame->triangleIds[static_cast<size_t>(batch.idFirst) + i]; id != 0u)
                            frame->tracked.emplace(id, batch.first + 3u * i);
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            frame->serial = ++m_serial;
            frame->overlay = m_overlayPublished;
            // The publishing interval, followed at every rate: the window's clock is right as soon as interpolation
            // starts, and the settings can show the game's rate.
            const double sinceLast = frame->time - m_lastPublish;
            if (m_lastPublish > 0.0 && sinceLast > 0.0 && sinceLast < 0.25)
            {
                m_interval += (std::clamp(sinceLast, 1.0 / 250.0, 1.0 / 15.0) - m_interval) * 0.05;
                m_intervalKnown = true;
            }
            m_lastPublish = frame->time;
            if (interpolate)
            {
                // Its place on the window's clock: the publishing times smoothed (the game publishes a frame when its
                // work is done, a few milliseconds early or late against its 60 Hz), so the frames shown between are
                // evenly spaced. After a pause (a load) or a hitch the clock starts again from this frame.
                const double t = frame->time;
                const std::shared_ptr<const Frame> last = m_history.empty() ? nullptr : m_history.back();
                if (last && t > last->time && t - last->time < 0.25)
                {
                    const double predicted = last->pts + m_interval;
                    double pts = predicted + (t - predicted) * 0.1;
                    if (std::fabs(t - pts) > 4.0 * m_interval)
                        pts = t;
                    frame->pts = std::max(pts, last->pts + 0.25 * m_interval);
                    frame->continuous = true;
                    m_late = std::max(t - frame->pts, m_late - 0.0001);
                }
                else
                {
                    frame->pts = t;
                    frame->continuous = false;
                    m_late = 0.0;
                }
                m_history.push_back(frame);
                while (m_history.size() > 6u)
                    m_history.pop_front();
            }
            else if (!m_history.empty())
                m_history.clear();
            m_published = std::move(frame);
            ++m_publishes;
        }
        m_publishedChanged.notify_all();
    }

    double Renderer::gameFrameRate() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_intervalKnown ? 1.0 / m_interval : 0.0;
    }

    bool Renderer::waitForFrame(uint64_t &seen, double timeout)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        const bool fresh = m_publishedChanged.wait_for(lock, std::chrono::duration<double>(timeout), [&] { return m_publishes != seen; });
        seen = m_publishes;
        return fresh;
    }

    std::shared_ptr<const Renderer::Frame> Renderer::published() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_published;
    }

    std::shared_ptr<const Renderer::Frame> Renderer::publishedOverlay() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_overlayPublished;
    }

    std::shared_ptr<const Renderer::Frame> Renderer::backdrop() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_backdrop;
    }

    uint64_t Renderer::publishes() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_publishes;
    }
}
