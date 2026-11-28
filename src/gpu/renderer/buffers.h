// Copyright (C) 2026 Jorge Barbosa
// SPDX-License-Identifier: GPL-3.0-only
// Part of naruto-rise-recomp (https://github.com/jorjbarbosa/naruto-rise-recomp); see LICENSE.

#pragma once

#include "gpu/renderer/renderer.h"

#include <plume_render_interface.h>

#include <cstdint>
#include <map>
#include <memory>

namespace gpu
{
    class Context;

    // The host copies of guest vertex and index buffers, by BufferKey, filled from the uploads the
    // guest side posts. Owner thread only.
    class Buffers
    {
    public:
        explicit Buffers(Context& context) : context_(context) {}

        // Replaces the copy of upload.key with a new buffer holding the data; the old one is retired,
        // so draws recorded before keep reading it.
        void Upload(const BufferUpload& upload);
        // Releases the copies that overlap the GPU addresses [begin, end), once the GPU no longer
        // uses them.
        void Release(uint32_t begin, uint32_t end);
        // Releases the copy of a buffer, once the GPU no longer uses it.
        void Forget(const BufferKey& key);
        // The copy of a buffer, made readable by the vertex input (vertex buffers) or the index input
        // (index buffers); null when there is none.
        plume::RenderBuffer* Bind(plume::RenderCommandList& list, const BufferKey& key);

    private:
        // A host copy and whether a read barrier followed its upload (the only write it gets).
        struct Hosted
        {
            std::shared_ptr<plume::RenderBuffer> buffer;
            bool readable = false;
        };

        Context& context_;
        std::map<BufferKey, Hosted> buffers_; // ordered by address first
    };
}
