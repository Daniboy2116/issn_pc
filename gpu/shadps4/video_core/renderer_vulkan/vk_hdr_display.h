// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

namespace Vulkan {

struct DisplayHdrInfo {
    float min_nits = 0.005f;
    float max_nits = 1000.0f;
    float max_full_frame_nits = 400.0f;
    bool from_dxgi = false;
    std::string device_name{"unknown"};
};

/// Queries the Windows DXGI display luminance (IDXGIOutput6::GetDesc1) for the monitor hosting
/// `hwnd`. Returns safe fallback values (min 0.005, max 1000, full-frame 400 nits) off Windows,
/// on query failure, or when the reported MaxLuminance is below 100 nits.
DisplayHdrInfo QueryDisplayHdrInfo(void* hwnd);

} // namespace Vulkan
