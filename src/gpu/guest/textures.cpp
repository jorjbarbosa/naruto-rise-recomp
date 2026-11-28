// Copyright (C) 2026 Jorge Barbosa
// SPDX-License-Identifier: GPL-3.0-only
// Part of naruto-rise-recomp (https://github.com/jorjbarbosa/naruto-rise-recomp); see LICENSE.

// Textures of the guest draws: the decoded fetch constants and the uploads of changed texture memory.

#include "gpu/guest/textures.h"

#include "gpu/gpu.h"
#include "gpu/guest/addresses.h"
#include "gpu/guest/buffers.h"
#include "gpu/guest/resources.h"
#include "gpu/guest/watch.h"
#include "gpu/renderer/renderer.h"
#include "gpu/textures/formats.h"
#include "gpu/textures/layout.h"
#include "kernel/kernel.h"

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

namespace gpu::guest
{
    namespace
    {
        constexpr uint32_t kFetchBytes = 24;
        // The fetch fields that place the texture in memory and give its texels meaning: pitch and
        // tiling, format, endian and base, size, border, mip range, dimension, packing and mip
        // address. Equal fields give an equal layout, so a content keeps the layout it was described
        // with.
        constexpr uint32_t kLayoutMask[6] = { 0xFFC00000, 0xFFFFFFFF, 0xFFFFFFFF, 0x80000000, 0x000003FC, 0xFFFFFE00 };

        // DimensionField of a cube texture.
        constexpr uint32_t kDimensionCube = 3;

        // A (GPU address, layout key): its layout, the memory it reads, and the write check its last
        // upload copied after.
        struct Content
        {
            textures::Layout layout;
            std::vector<std::pair<uint32_t, uint32_t>> ranges; // GPU address, bytes
            DrawTexture::Kind kind = DrawTexture::Kind::None;
            uint64_t uploadCheck = 0;  // 0: never uploaded
            uint64_t uploadFrame = 0;  // the frame of that upload
            uint64_t checkedFrame = 0; // 0: check at the next use
        };

        std::mutex g_mutex; // the state below (the render thread binds, any thread unlocks or frees)
        std::map<std::pair<uint32_t, uint64_t>, Content> g_contents; // ordered by address
        // A resolve into texture memory: the destination header, and the number of the resolve.
        struct Resolve
        {
            uint32_t header = 0;
            uint64_t number = 0;
        };
        std::unordered_map<uint32_t, Resolve> g_resolved;            // by GPU address
        uint64_t g_resolves = 0;
        uint64_t g_frame = 1;

        // Counts the changes to what a fetch constant can sample: a content erased (EraseContents), an
        // address that starts or stops being resolved (NoteResolved, EraseResolved). Nothing else
        // erases a content or changes which addresses are resolved.
        uint64_t g_epoch = 1;

        // The texture of a fetch constant as its last decode left it. A decode stays good until the
        // title changes the fetch constant (the device's dirty mask) or g_epoch moves.
        struct Slot
        {
            DrawTexture texture;        // kind None: not covered
            Content* content = nullptr; // an uploaded texture: its content, checked once a frame
        };

        // The dirty mask and the slot masks below hold one bit per fetch constant.
        static_assert(SharedConstants::kFetchSlots == 32);
        std::array<Slot, SharedConstants::kFetchSlots> g_slots;
        uint32_t g_textureSlots = 0; // bit i: fetch constant i is a texture
        uint32_t g_slotsDevice = 0;  // the device the slots were decoded from
        uint64_t g_slotsEpoch = 0;   // g_epoch when the texture slots were last decoded
        // Bit i: the title changed fetch constant i since its last decode. Set before a draw's commit
        // and taken by the capture of that draw. Drawing thread only: the title draws from one thread
        // at a time, as the device itself requires.
        uint32_t g_changedSlots = ~0u;

        // The words of a fetch constant as the guest holds them.
        using FetchWords = std::array<uint32_t, 6>;

        // The decodes of the fetch constants by their words: the title sets most texture fetch
        // constants again before each draw, mostly to the words they held. A decode depends on
        // nothing but the words and what g_epoch counts, so it stays good while g_epoch stays at its
        // epoch. One decode per entry, by a hash of the words; the later of two with the same entry
        // replaces the earlier.
        struct Decoded
        {
            FetchWords words{};
            uint64_t epoch = 0; // 0: empty (g_epoch starts at 1)
            Slot slot;
        };
        constexpr uint32_t kDecodedBits = 10;
        std::array<Decoded, 1u << kDecodedBits> g_decoded;

        Decoded& DecodedSlot(const FetchWords& words)
        {
            uint64_t hash = 0;
            for (uint32_t word : words)
                hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
            return g_decoded[hash >> (64 - kDecodedBits)];
        }

        FetchWords ReadFetchWords(uint32_t address)
        {
            FetchWords words;
            for (uint32_t i = 0; i < 6; i++)
                words[i] = mem::Load32(address + 4 * i);
            return words;
        }

        // A fetch constant with its base and mip addresses as GPU addresses (headers hold guest
        // addresses, the device the GPU ones).
        textures::Fetch GpuFetch(const FetchWords& words)
        {
            textures::Fetch fetch;
            for (uint32_t i = 0; i < 6; i++)
                fetch.d[i] = words[i];
            if (fetch.BaseAddress() != 0)
                fetch.d[1] = GpuAddress(fetch.BaseAddress()) | (fetch.d[1] & 0xFFF);
            if (fetch.MipAddress() != 0)
                fetch.d[5] = GpuAddress(fetch.MipAddress()) | (fetch.d[5] & 0xFFF);
            return fetch;
        }

        textures::Fetch ReadFetch(uint32_t address)
        {
            return GpuFetch(ReadFetchWords(address));
        }

        uint64_t LayoutKey(const textures::Fetch& fetch)
        {
            uint32_t words[6];
            for (uint32_t i = 0; i < 6; i++)
                words[i] = fetch.d[i] & kLayoutMask[i];
            return XXH3_64bits(words, sizeof(words));
        }

        // The address a texture's host copy is known by: its base, or its mips without a base.
        uint32_t KeyAddress(const textures::Fetch& fetch)
        {
            return fetch.BaseAddress() != 0 ? fetch.BaseAddress() : fetch.MipAddress();
        }

        void LogUncovered(const char* reason, uint32_t format)
        {
            static std::mutex mutex;
            static std::set<std::pair<const char*, uint32_t>> logged;
            std::lock_guard lock(mutex);
            if (logged.insert({ reason, format }).second)
                Log("gpu: a texture (format %u) is not covered, it reads as zero: %s", format, reason);
        }

        // Fetch fields the host does not apply yet. A component the swizzle reads with a sign is
        // uncovered, except a signed one of a float or depth format, which has no unsigned variant:
        // it reads the same data (the game's k_16_16_16_16_FLOAT textures are fetched signed).
        void CheckUnapplied(const textures::Fetch& fetch)
        {
            constexpr uint32_t kSignSigned = 1;
            const textures::Format* format = textures::FindFormat(fetch.Format());
            bool signFree = format != nullptr && format->SignFree();
            for (uint32_t i = 0; i < 4; i++)
            {
                uint32_t select = (fetch.Swizzle() >> (3 * i)) & 7;
                uint32_t sign = select < 4 ? (fetch.Signs() >> (2 * select)) & 3 : 0;
                if (sign != 0 && !(sign == kSignSigned && signFree))
                    LOG_ONCE("gpu: texture signs (signed, biased, gamma) are not applied yet; format %u", fetch.Format());
            }
            if (fetch.ExpAdjust() != 0)
                LOG_ONCE("gpu: the texture exponent adjustment is not applied yet");
        }

        // The ranges of a layout that lie in the physical heap, which is all the GPU addresses: a
        // fetch can describe memory past its end, which nothing can have written.
        std::vector<std::pair<uint32_t, uint32_t>> PhysicalRanges(const textures::Layout& layout)
        {
            std::vector<std::pair<uint32_t, uint32_t>> ranges;
            for (const auto& [address, bytes] : textures::MemoryRanges(layout))
            {
                uint64_t end = std::min<uint64_t>(uint64_t(address) + bytes, kPhysicalEnd);
                if (end > address)
                    ranges.emplace_back(address, uint32_t(end - address));
            }
            return ranges;
        }

        // Forgets the contents of the GPU addresses in [begin, end). Under g_mutex.
        void EraseContents(uint32_t begin, uint32_t end)
        {
            auto first = g_contents.lower_bound({ begin, 0 });
            auto last = first;
            while (last != g_contents.end() && last->first.first < end)
                ++last;
            if (first == last)
                return;
            g_contents.erase(first, last);
            g_epoch++;
        }

        // An address stops sampling its resolved texture. Under g_mutex.
        void EraseResolved(std::unordered_map<uint32_t, Resolve>::iterator resolved)
        {
            g_resolved.erase(resolved);
            g_epoch++;
        }

        // Marks the textures of an address to be checked at their next use. Under g_mutex.
        void Invalidate(uint32_t address)
        {
            for (auto it = g_contents.lower_bound({ address, 0 }); it != g_contents.end() && it->first.first == address; ++it)
                it->second.checkedFrame = 0;
        }

        // A resolve leaves its image in the destination's memory on the console; here the image stays
        // on the host until the CPU locks that memory. Writes the resolved region of level 0 back in
        // the layout of the header's fetch constant (resolves write no other level), leaving the
        // texels no resolve wrote as they are. The memory then holds the image, so the address stops
        // sampling the host texture: a CPU write through the lock must reach the draws. Any thread;
        // blocks until the GPU is idle.
        void WriteBackResolved(uint32_t header)
        {
            textures::Fetch fetch = ReadFetch(header + res::kTextureFetch);
            uint32_t address = fetch.BaseAddress();
            uint64_t number = 0;
            {
                std::lock_guard lock(g_mutex);
                auto it = address != 0 ? g_resolved.find(address) : g_resolved.end();
                if (it == g_resolved.end())
                    return;
                number = it->second.number;
            }

            // The image, read back before the lock: the readback waits for the GPU.
            Renderer* renderer = ActiveRenderer();
            textures::Layout layout;
            const char* reason = nullptr;
            ResolvedImage image;
            std::vector<uint8_t> colors;
            const textures::Format* format = textures::FindFormat(fetch.Format());
            bool ready = renderer != nullptr && format != nullptr && textures::DescribeTexture(fetch, layout, reason) &&
                layout.hasBase && renderer->ReadResolved(address, image) && image.width == layout.width &&
                image.height == layout.height && textures::PackColors(fetch.Format(), fetch.Swizzle(), image.rgba, colors);

            textures::GuestLevel level;
            uint8_t* memory = nullptr;
            if (ready)
            {
                const textures::LevelPlace& place = layout.levels[0];
                memory = mem::Ptr(GuestPhysical(place.address));
                level.memory = memory;
                level.bytes = place.extent;
                level.tiled = layout.tiled;
                level.rowPitch = place.rowPitch;
                level.endian = layout.endian;
                level.x0 = place.x0;
                level.y0 = place.y0;
                level.widthBlocks = image.width;
                level.heightBlocks = image.height;
                level.bytesPerBlock = format->bytesPerBlock;
            }

            // Under the lock, so that no upload copies the memory halfway through.
            std::lock_guard lock(g_mutex);
            std::vector<uint8_t> blocks;
            if (ready && textures::ReadLevel(level, blocks))
            {
                uint32_t bytes = level.bytesPerBlock;
                const Rect& region = image.region;
                for (int32_t y = region.top; y < region.bottom; y++)
                    memcpy(&blocks[(size_t(y) * image.width + region.left) * bytes],
                        &colors[(size_t(y) * image.width + region.left) * bytes], size_t(region.right - region.left) * bytes);
                ready = textures::WriteLevel(level, memory, blocks);
            }
            else
            {
                ready = false;
            }
            if (!ready)
            {
                LOG_ONCE("gpu: a resolve the CPU locks (format %u) is not written back; the CPU reads the old memory",
                    fetch.Format());
                return;
            }
            // A resolve noted since the readback is newer than what was written: it stays.
            auto it = g_resolved.find(address);
            if (it != g_resolved.end() && it->second.number == number)
                EraseResolved(it);
            Invalidate(address);
        }

        // The texture of a texture fetch constant (base and mip addresses as GPU addresses), with
        // its content when it is an uploaded one. Under g_mutex.
        Slot DecodeFetch(const textures::Fetch& fetch)
        {
            Slot entry;
            DrawTexture texture;
            texture.address = KeyAddress(fetch);
            texture.format = fetch.Format();
            texture.swizzle = fetch.Swizzle();
            texture.sampler.clamp = fetch.Clamp();
            texture.sampler.filter = fetch.Filter();
            texture.sampler.lodBias = fetch.LodBias();
            texture.sampler.border = fetch.BorderColor();
            if (texture.address != 0 && g_resolved.contains(texture.address))
            {
                texture.kind = fetch.DimensionField() == kDimensionCube ? DrawTexture::Kind::Cube : DrawTexture::Kind::Planar;
                texture.resolved = true;
                entry.texture = texture;
                return entry;
            }

            // A content is described once; its layout follows from its key.
            texture.layout = LayoutKey(fetch);
            auto it = g_contents.find({ texture.address, texture.layout });
            if (it == g_contents.end())
            {
                textures::Layout layout;
                const char* reason = nullptr;
                if (!textures::DescribeTexture(fetch, layout, reason))
                {
                    LogUncovered(reason, fetch.Format());
                    return entry;
                }
                CheckUnapplied(fetch);
                it = g_contents.emplace(std::pair(texture.address, texture.layout), Content()).first;
                Content& content = it->second;
                content.kind = layout.dimension == textures::Dimension::kCube ? DrawTexture::Kind::Cube
                                                                               : DrawTexture::Kind::Planar;
                content.ranges = PhysicalRanges(layout);
                content.layout = std::move(layout);
            }
            Content& content = it->second;
            texture.kind = content.kind;
            texture.mipMin = content.layout.mipMin;
            texture.mipMax = content.layout.mipMax;
            entry.texture = texture;
            entry.content = &content;
            return entry;
        }

        // Decodes a fetch constant of the device into its slot. Under g_mutex.
        void DecodeSlot(uint32_t device, uint32_t slot)
        {
            Slot& entry = g_slots[slot];
            uint32_t address = device + dev::kFetchConstants + kFetchBytes * slot;
            // The slots of the vertex streams change on most draws: the type is in the first dword.
            textures::Fetch type;
            type.d[0] = mem::Load32(address);
            if (type.Type() != textures::kFetchTypeTexture)
            {
                if ((g_textureSlots & (1u << slot)) != 0)
                {
                    g_textureSlots &= ~(1u << slot);
                    entry = {};
                }
                return;
            }
            g_textureSlots |= 1u << slot;
            const FetchWords words = ReadFetchWords(address);
            Decoded& decoded = DecodedSlot(words);
            if (decoded.epoch != g_epoch || decoded.words != words)
            {
                decoded.words = words;
                decoded.epoch = g_epoch;
                decoded.slot = DecodeFetch(GpuFetch(words));
            }
            entry = decoded.slot;
        }
    }

    void NoteChangedFetchConstants(uint32_t device)
    {
        // Slot i is bit 31 - i of the mask.
        g_changedSlots |= __builtin_bitreverse32(mem::Load32(device + dev::kFetchConstantsDirty));
    }

    void ReadDrawTextures(uint32_t device, DrawOp& op)
    {
        Renderer* renderer = ActiveRenderer();
        // The uploads are posted under the lock, so a texture found checked is already posted.
        std::lock_guard lock(g_mutex);
        uint32_t changed = g_changedSlots;
        g_changedSlots = 0;
        if (device != g_slotsDevice)
        {
            g_slotsDevice = device;
            changed = ~0u;
        }
        if (g_slotsEpoch != g_epoch)
        {
            g_slotsEpoch = g_epoch;
            changed |= g_textureSlots;
        }
        for (; changed != 0; changed &= changed - 1)
            DecodeSlot(device, uint32_t(std::countr_zero(changed)));

        for (uint32_t slots = g_textureSlots; slots != 0; slots &= slots - 1)
        {
            uint32_t slot = uint32_t(std::countr_zero(slots));
            Slot& entry = g_slots[slot];
            const DrawTexture& texture = entry.texture;
            op.textures[slot] = texture;
            if (texture.kind != DrawTexture::Kind::None)
                op.textureSlots |= 1u << slot;
            if (entry.content == nullptr || entry.content->checkedFrame == g_frame)
                continue;

            Content& content = *entry.content;
            // New or unlocked memory and memory written lately are checked now, which finds a write
            // of this frame; the frame's sweep answers for the rest.
            bool own = content.checkedFrame == 0 || WrittenLately(content.uploadFrame, g_frame);
            content.checkedFrame = g_frame;
            if (!own && !WrittenBySweep(content.ranges, content.uploadCheck))
                continue;
            uint64_t check = 0;
            if (!CheckWrites(content.ranges, content.uploadCheck, check) && content.uploadCheck != 0)
                continue;
            content.uploadCheck = check;
            content.uploadFrame = g_frame;

            auto upload = std::make_unique<TextureUpload>();
            upload->address = texture.address;
            upload->layoutKey = texture.layout;
            upload->layout = content.layout;
            upload->ranges = content.ranges;
            for (const auto& [address, bytes] : content.ranges)
            {
                const uint8_t* memory = mem::Ptr(GuestPhysical(address));
                upload->data.insert(upload->data.end(), memory, memory + bytes);
            }
            renderer->UploadTexture(std::move(upload));
        }
    }

    void NoteResolved(uint32_t address, uint32_t header)
    {
        std::lock_guard lock(g_mutex);
        auto [resolved, added] = g_resolved.try_emplace(address);
        resolved->second = { header, ++g_resolves };
        if (added)
            g_epoch++;
    }

    void ForgetTexture(uint32_t header)
    {
        textures::Fetch fetch = ReadFetch(header + res::kTextureFetch);
        uint32_t base = fetch.BaseAddress();
        {
            std::lock_guard lock(g_mutex);
            auto resolved = g_resolved.find(base);
            if (resolved != g_resolved.end() && resolved->second.header == header)
                EraseResolved(resolved);
            for (uint32_t address : { base, fetch.MipAddress() })
                EraseContents(address, address + 1);
        }
        if (Renderer* renderer = ActiveRenderer())
            renderer->ReleaseTexture(KeyAddress(fetch), header);
    }

    void ForgetMemory(uint32_t address, uint32_t size)
    {
        uint32_t begin = GpuAddress(address);
        uint32_t end = begin + size;
        // A texture can keep its base and its mips in different allocations: every content that
        // reads the freed memory goes, with the other layouts of its address (they share the host
        // textures released by address).
        std::set<uint32_t> outside;
        {
            std::lock_guard lock(g_mutex);
            for (const auto& [key, content] : g_contents)
            {
                if (key.first >= begin && key.first < end)
                    continue;
                for (const auto& [rangeAddress, bytes] : content.ranges)
                    if (rangeAddress < end && rangeAddress + bytes > begin)
                        outside.insert(key.first);
            }
            EraseContents(begin, end);
            for (uint32_t key : outside)
                EraseContents(key, key + 1);
            for (auto resolved = g_resolved.begin(); resolved != g_resolved.end();)
            {
                auto next = std::next(resolved);
                if (resolved->first >= begin && resolved->first < end)
                    EraseResolved(resolved);
                resolved = next;
            }
        }
        Renderer* renderer = ActiveRenderer();
        if (renderer == nullptr)
            return;
        renderer->ReleaseMemory(begin, end);
        // Header 0 made no resolve: only the uploaded textures of those addresses go.
        for (uint32_t key : outside)
            renderer->ReleaseTexture(key, 0);
    }

    void EndTextureFrame()
    {
        std::lock_guard lock(g_mutex);
        g_frame++;
    }
}

using namespace gpu::guest;

DECLARE_ORIGINAL(D3D_UNLOCK_RESOURCE);

// D3D::UnlockResource(resource, base, mip): decrements the lock count and, on the last unlock,
// flushes the CPU writes to the resource's memory. Replaced so that the textures, vertex buffers and
// index buffers of that memory are checked again at their next use, also within the frame.
PPC_FUNC(D3D_UNLOCK_RESOURCE)
{
    uint32_t resource = ctx.r3.u32;
    uint32_t common = mem::Load32(resource + res::kCommon);
    bool lastUnlock = ((common >> res::kLockCountShift) & res::kLockCountMask) == 1;
    ORIGINAL(D3D_UNLOCK_RESOURCE)(ctx, base);
    if (!lastUnlock)
        return;
    if ((common & res::kTypeMask) == res::kTypeVertexBuffer)
    {
        VertexFetch fetch = DecodeVertexFetch(mem::Load32(resource + res::kVertexBufferFetch),
            mem::Load32(resource + res::kVertexBufferFetch + 4));
        InvalidateBuffers(fetch.address, fetch.address + fetch.bytes);
        return;
    }
    if ((common & res::kTypeMask) == res::kTypeIndexBuffer)
    {
        if (std::optional<IndexData> data = ReadIndexData(resource))
            InvalidateBuffers(data->address, data->address + data->bytes);
        return;
    }
    if ((common & res::kTypeMask) != res::kTypeTexture)
        return;
    gpu::textures::Fetch fetch = ReadFetch(resource + res::kTextureFetch);
    std::lock_guard lock(g_mutex);
    // The CPU wrote the memory through another header: it no longer holds the resolved image.
    auto resolved = g_resolved.find(fetch.BaseAddress());
    if (resolved != g_resolved.end() && resolved->second.header != resource)
        EraseResolved(resolved);
    Invalidate(fetch.BaseAddress());
    if (fetch.MipAddress() != 0)
        Invalidate(fetch.MipAddress());
}

DECLARE_ORIGINAL(D3D_LOCK_SURFACE);

// D3D::LockSurface(texture, level, face, flags, data*, pitch*, ..., offset*): the address of a level
// and face for a CPU lock; every LockRect reaches it. Replaced so that a resolve's image is in the
// memory before the CPU reads it (the save thumbnail, D3DDevice_PersistDisplay's front buffer).
PPC_FUNC(D3D_LOCK_SURFACE)
{
    uint32_t texture = ctx.r3.u32;
    if (ctx.r4.u32 == 0 && ctx.r5.u32 == 0 && (mem::Load32(texture + res::kCommon) & res::kTypeMask) == res::kTypeTexture)
        WriteBackResolved(texture);
    ORIGINAL(D3D_LOCK_SURFACE)(ctx, base);
}
