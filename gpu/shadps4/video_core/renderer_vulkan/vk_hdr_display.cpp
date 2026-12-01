// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_hdr_display.h"

#ifdef _WIN32
#include <cmath>
#include <windows.h>
#include <dxgi1_6.h>
#endif

namespace Vulkan {

DisplayHdrInfo QueryDisplayHdrInfo(void* hwnd) {
    DisplayHdrInfo info{};
#ifdef _WIN32
    const HMONITOR target =
        hwnd ? MonitorFromWindow(static_cast<HWND>(hwnd), MONITOR_DEFAULTTONEAREST)
             : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!target) {
        return info;
    }

    static const HMODULE dxgi = LoadLibraryA("dxgi.dll");
    if (!dxgi) {
        return info;
    }
    using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    static const auto create_factory = reinterpret_cast<CreateDXGIFactory1Fn>(
        GetProcAddress(dxgi, "CreateDXGIFactory1"));
    if (!create_factory) {
        return info;
    }

    IDXGIFactory1* factory = nullptr;
    if (FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
        !factory) {
        return info;
    }

    bool found = false;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT ai = 0; !found && SUCCEEDED(factory->EnumAdapters1(ai, &adapter)); ++ai) {
        IDXGIOutput* output = nullptr;
        for (UINT oi = 0; !found && SUCCEEDED(adapter->EnumOutputs(oi, &output)); ++oi) {
            IDXGIOutput6* output6 = nullptr;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                                 reinterpret_cast<void**>(&output6))) &&
                output6) {
                DXGI_OUTPUT_DESC1 desc{};
                if (SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == target) {
                    const int len = WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, nullptr, 0,
                                                        nullptr, nullptr);
                    if (len > 1) {
                        info.device_name.resize(static_cast<size_t>(len - 1));
                        WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1,
                                            info.device_name.data(), len, nullptr, nullptr);
                    }
                    if (std::isfinite(desc.MaxLuminance) && desc.MaxLuminance >= 100.0f) {
                        info.max_nits = desc.MaxLuminance;
                        if (std::isfinite(desc.MinLuminance) && desc.MinLuminance >= 0.0f &&
                            desc.MinLuminance < info.max_nits) {
                            info.min_nits = desc.MinLuminance;
                        }
                        if (std::isfinite(desc.MaxFullFrameLuminance) &&
                            desc.MaxFullFrameLuminance > 0.0f) {
                            info.max_full_frame_nits = desc.MaxFullFrameLuminance;
                        }
                        info.from_dxgi = true;
                    }
                    found = true;
                }
                output6->Release();
            }
            output->Release();
        }
        adapter->Release();
    }

    factory->Release();
#else
    (void)hwnd;
#endif
    return info;
}

} // namespace Vulkan
