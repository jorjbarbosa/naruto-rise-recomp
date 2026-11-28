// Copyright (C) 2026 Jorge Barbosa
// SPDX-License-Identifier: GPL-3.0-only
// Part of naruto-rise-recomp (https://github.com/jorjbarbosa/naruto-rise-recomp); see LICENSE.

#pragma once

// Host paths of the runtime.

#include <filesystem>
#include <string>

namespace host
{
    // The folder of the running executable, or an empty path when the OS cannot give it (logged
    // once). Any thread; does not throw.
    std::filesystem::path ExecutableDirectory();

    // A path as UTF-8, for the log. Does not throw (a path the conversion rejects gives "?").
    std::string PathText(const std::filesystem::path& path);
}
