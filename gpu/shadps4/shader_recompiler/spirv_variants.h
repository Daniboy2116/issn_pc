// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstdlib>

namespace Shader {

// Default-off switches that change the emitted SPIR-V. The on-disk pipeline cache is keyed by
// guest program hash only, so while any of them is on the cache is skipped for the whole run
// (PipelineCache::WarmUp), otherwise cached binaries from the other setting would be reused.

/// SHADPS4_SPIRV_COHERENT=1: port of upstream #4896 - written storage buffers whose V# MTYPE is 3
/// (shared between invocations), and shared memory lowered to buffers, are decorated Coherent.
inline bool SpirvCoherentEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADPS4_SPIRV_COHERENT");
        return value && value[0] == '1';
    }();
    return enabled;
}

/// SHADPS4_MSAA_SAMPLE_WRAP=1: port of upstream c1d5b311 (#4889) - GCN wraps out-of-range MSAA
/// sample indices on image loads; Vulkan returns undefined values, so emit ms %= sample count.
inline bool MsaaSampleWrapEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADPS4_MSAA_SAMPLE_WRAP");
        return value && value[0] == '1';
    }();
    return enabled;
}

/// SHADPS4_PATCH_SHADERS=1: apply user/shader/patch/*.spv like GPU.patch_shaders, without editing
/// the config. Patches only apply when a module is compiled, so the cache is skipped as well.
inline bool PatchShadersEnv() {
    static const bool enabled = [] {
        const char* value = std::getenv("SHADPS4_PATCH_SHADERS");
        return value && value[0] == '1';
    }();
    return enabled;
}

inline bool SpirvVariantActive() {
    return SpirvCoherentEnabled() || MsaaSampleWrapEnabled() || PatchShadersEnv();
}

// issn: LDS barrier and lane-divergence recompiler switches ported from _ref/D/
// (recompiler_toggles.h). All four default ON ("0" turns a switch off) and are encoded in
// Shader::Profile and GetShaderBinaryVersion(), so cached shaders stay warm at defaults and
// recompile whenever a switch changes.

/// ISSN_LDS_SMALL=0/1 (default ON): LDS barriers in compute workgroups under 64 threads.
inline bool LdsBarrierSmallEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("ISSN_LDS_SMALL");
        return !(value && value[0] == '0');
    }();
    return enabled;
}

/// ISSN_LDS_MULTI=0/1 (default ON): LDS barriers in compute workgroups over 64 threads
/// (multiples of 64 or not, e.g. 96, 192; workgroup scope on 32-lane GPUs).
inline bool LdsBarrierMultiEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("ISSN_LDS_MULTI");
        return !(value && value[0] == '0');
    }();
    return enabled;
}

/// ISSN_LDS_READLANE=0/1 (default ON): treat constant-lane ReadLane in uniform flow as uniform
/// when testing branch divergence in single-wave workgroups.
inline bool LdsBarrierReadLaneEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("ISSN_LDS_READLANE");
        return !(value && value[0] == '0');
    }();
    return enabled;
}

/// ISSN_LANE_DIVERGENCE=0/1 (default ON): count LocalInvocationIndex, LaneId and atomic results
/// as lane-varying sources when testing branch divergence.
inline bool LaneDivergenceEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("ISSN_LANE_DIVERGENCE");
        return !(value && value[0] == '0');
    }();
    return enabled;
}

/// issn: ISSN_DYNAMIC_STRIDE=0/1 (default OFF, _ref/E/ recompiler_toggles.h): compute shaders
/// read each guest buffer's stride from the bound V# (dword 1, bits 16-29) at runtime instead of
/// specializing on it. Default off because the shipped shader seed is stride-specialized.
inline bool DynamicBufferStrideEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("ISSN_DYNAMIC_STRIDE");
        return value && value[0] == '1';
    }();
    return enabled;
}

/// issn: 5-bit salt folded into the shader cache binary version (_ref/D/, _ref/E/
/// recompiler_toggles.h).
inline std::uint32_t ShaderBinarySalt() {
    return (LdsBarrierSmallEnabled() ? 1u : 0u) | (LdsBarrierMultiEnabled() ? 2u : 0u) |
           (LdsBarrierReadLaneEnabled() ? 4u : 0u) | (LaneDivergenceEnabled() ? 8u : 0u) |
           (DynamicBufferStrideEnabled() ? 16u : 0u);
}

} // namespace Shader
