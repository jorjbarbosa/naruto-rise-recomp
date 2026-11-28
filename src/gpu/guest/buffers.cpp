// Copyright (C) 2026 Jorge Barbosa
// SPDX-License-Identifier: GPL-3.0-only
// Part of naruto-rise-recomp (https://github.com/jorjbarbosa/naruto-rise-recomp); see LICENSE.

// Vertex and index buffers on the host: which a draw reads from the host's copy, and their uploads.

#include "gpu/guest/buffers.h"

#include "gpu/gpu.h"
#include "gpu/guest/resources.h"
#include "gpu/guest/watch.h"
#include "gpu/renderer/renderer.h"
#include "memory.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace gpu::guest
{
    namespace
    {
        // A buffer (BufferKey). Its memory is checked for writes at its first use in a frame and after
        // the last unlock of a vertex or index buffer over it, as the textures are.
        struct Buffer
        {
            uint64_t lastCheck = 0;      // the previous write check; 0: none
            uint64_t lastCheckFrame = 0; // the frame it was made in, or the frame's sweep answered in
            uint64_t writtenFrame = 0;   // the frame of the last check that found a write; 0: none
            bool recheck = false;        // a buffer over it was unlocked since
            bool hosted = false;         // the host's copy holds the memory as of that check
        };

        // Posts to the renderer happen under g_mutex, so that the uploads and releases of one buffer
        // reach the owner thread in the order the entries changed.
        std::mutex g_mutex; // the state below (the render thread draws, any thread unlocks or frees)
        std::map<BufferKey, Buffer> g_buffers; // ordered by address first
        // The entries the draws found lately, by a hash of their key: most draws read the buffers an
        // earlier draw of the frame read. An entry is null when its slot is empty; all of them go when
        // an entry of g_buffers is erased.
        constexpr uint32_t kRecentBits = 9;
        std::array<std::pair<BufferKey, Buffer*>, 1u << kRecentBits> g_recent{};
        uint32_t g_largest = 0; // the largest size of an entry ever made, which bounds the overlap scans
        uint64_t g_frame = 1;
        // The latest write check when the previous frame began.
        uint64_t g_previousFrameStart = 0;
        uint64_t g_frameStart = 0;
        // Entries not hosted and unused for this many frames are dropped (the sub-ranges of the dynamic
        // vertex and index rings are new keys every frame).
        constexpr uint64_t kIdleFrames = 2;

        // Calls f(iterator) for each entry that overlaps the GPU addresses [begin, end); f returns the
        // next iterator. Under g_mutex.
        template <typename F>
        void ForEachOverlap(uint32_t begin, uint32_t end, F&& f)
        {
            uint32_t first = begin > g_largest ? begin - g_largest : 0;
            for (auto it = g_buffers.lower_bound(BufferKey{ first }); it != g_buffers.end() && it->first.address < end;)
            {
                if (uint64_t(it->first.address) + it->first.bytes > begin)
                    it = f(it);
                else
                    ++it;
            }
        }

        std::pair<BufferKey, Buffer*>& RecentSlot(const BufferKey& key)
        {
            uint32_t hash = (key.address ^ key.bytes * 0x9E3779B1u ^ uint32_t(key.format) << 8 ^ key.endian) * 0x85EBCA6Bu;
            return g_recent[hash >> (32 - kRecentBits)];
        }

        // The entry of a key, or null. Under g_mutex.
        Buffer* FindEntry(const BufferKey& key)
        {
            std::pair<BufferKey, Buffer*>& slot = RecentSlot(key);
            if (slot.second != nullptr && slot.first == key)
                return slot.second;
            auto it = g_buffers.find(key);
            if (it == g_buffers.end())
                return nullptr;
            slot = { key, &it->second };
            return &it->second;
        }

        // The host copy of a buffer: a vertex buffer as it is, an index buffer as host-order indices
        // (the whole indices its size holds).
        void Convert(const BufferKey& key, std::vector<uint8_t>& data)
        {
            uint32_t address = GuestPhysical(key.address);
            const uint8_t* memory = mem::Ptr(address);
            switch (key.format)
            {
            case BufferFormat::Vertex:
                data.assign(memory, memory + key.bytes);
                break;
            case BufferFormat::Index16:
            {
                Index16Swap swap = DecodeIndex16Swap(key.endian);
                data.resize(key.bytes & ~1u);
                for (uint32_t at = 0; at < data.size(); at += 2)
                {
                    uint16_t index;
                    memcpy(&index, mem::Ptr((address + at) ^ swap.exchange), 2);
                    if (swap.swapBytes)
                        index = __builtin_bswap16(index);
                    memcpy(data.data() + at, &index, 2);
                }
                break;
            }
            case BufferFormat::Index32:
                data.resize(key.bytes & ~3u);
                for (uint32_t at = 0; at < data.size(); at += 4)
                {
                    uint32_t index;
                    memcpy(&index, memory + at, 4);
                    index = SwapEndian32(index, key.endian);
                    memcpy(data.data() + at, &index, 4);
                }
                break;
            }
        }
    }

    bool UseHostedBuffer(const BufferKey& key)
    {
        Renderer* renderer = ActiveRenderer();
        uint32_t address = key.address;
        uint32_t bytes = key.bytes;
        if (renderer == nullptr || bytes == 0 || uint64_t(address) + bytes > kPhysicalEnd)
            return false;
        std::lock_guard lock(g_mutex);
        Buffer* entry = FindEntry(key);
        if (entry == nullptr)
        {
            // Memory a check found written in this frame or the previous one is dynamic: copied by the
            // draws, without an entry or a check of its own.
            if (LastWriteFound(address, bytes) > g_previousFrameStart)
                return false;
            entry = &g_buffers.emplace(key, Buffer()).first->second;
            RecentSlot(key) = { key, entry };
            g_largest = std::max(g_largest, bytes);
        }
        Buffer& buffer = *entry;
        // Checked in this frame: hosted, or written in this frame and copied by every draw of it
        // (dynamic vertices).
        if (buffer.lastCheckFrame == g_frame && !buffer.recheck)
            return buffer.hosted;
        // The copy of memory that was neither unlocked nor written lately stands while the frame's
        // sweep finds no write; the rest is checked now, which finds a write of this frame.
        if (buffer.hosted && !buffer.recheck && !WrittenLately(buffer.writtenFrame, g_frame) &&
            !WrittenBySweep(address, bytes, buffer.lastCheck))
        {
            buffer.lastCheckFrame = g_frame;
            return true;
        }
        bool sinceEarlierFrame = buffer.lastCheck != 0 && buffer.lastCheckFrame < g_frame;
        uint64_t check = 0;
        bool changed = CheckWrites({ { address, bytes } }, buffer.lastCheck, check);
        buffer.lastCheck = check;
        buffer.lastCheckFrame = g_frame;
        buffer.recheck = false;
        if (changed)
        {
            buffer.writtenFrame = g_frame;
            // The stale copy goes; the buffer is hosted again once it is stable.
            if (buffer.hosted)
                renderer->ReleaseBuffer(key);
            buffer.hosted = false;
            return false;
        }
        // A buffer gets a host copy once it went from a check in an earlier frame to this one
        // without writes.
        if (buffer.hosted || !sinceEarlierFrame)
            return buffer.hosted;

        // The copy holds every write the check found; a later write is found by a later check.
        auto upload = std::make_unique<BufferUpload>();
        upload->key = key;
        Convert(key, upload->data);
        renderer->UploadBuffer(std::move(upload));
        buffer.hosted = true;
        return true;
    }

    void ForgetBuffers(uint32_t begin, uint32_t end)
    {
        std::lock_guard lock(g_mutex);
        bool erased = false;
        ForEachOverlap(begin, end, [&erased](auto it) {
            erased = true;
            return g_buffers.erase(it);
        });
        if (erased)
            g_recent.fill({});
        if (Renderer* renderer = ActiveRenderer())
            renderer->ReleaseBuffers(begin, end);
    }

    void InvalidateBuffers(uint32_t begin, uint32_t end)
    {
        std::lock_guard lock(g_mutex);
        ForEachOverlap(begin, end, [](auto it) {
            it->second.recheck = true;
            return ++it;
        });
    }

    void EndBufferFrame()
    {
        std::lock_guard lock(g_mutex);
        if (std::erase_if(g_buffers,
                [](const auto& entry) { return !entry.second.hosted && entry.second.lastCheckFrame + kIdleFrames < g_frame; }) != 0)
            g_recent.fill({});
        g_frame++;
        g_previousFrameStart = g_frameStart;
        g_frameStart = LatestCheck();
    }
}
