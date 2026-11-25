// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// issn: partial-wave (<64) and multi-wave (>64) LDS barriers, uniform constant-lane ReadLane,
// divergent loop deferral and extended lane-divergence detection ported from _ref/D/
// (shared_memory_barrier_pass.cpp and lower_wave64_pass.cpp).

#include <algorithm>
#include <queue>
#include <unordered_set>
#include <vector>
#include "common/assert.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/spirv_variants.h"

namespace Shader::Optimization {

static bool IsLoadShared(const IR::Inst& inst) {
    return inst.GetOpcode() == IR::Opcode::LoadSharedU16 ||
           inst.GetOpcode() == IR::Opcode::LoadSharedU32 ||
           inst.GetOpcode() == IR::Opcode::LoadSharedU64;
}

static bool IsWriteShared(const IR::Inst& inst) {
    const IR::Opcode opcode = inst.GetOpcode();
    // issn: count LDS atomics (not GDS) as shared-memory writes (_ref/D/ shared_memory_barrier_pass.cpp).
    if (opcode >= IR::Opcode::SharedAtomicIAdd32 && opcode <= IR::Opcode::SharedAtomicXor64) {
        return !inst.Flags<bool>();
    }
    return opcode == IR::Opcode::WriteSharedU16 || opcode == IR::Opcode::WriteSharedU32 ||
           opcode == IR::Opcode::WriteSharedU64;
}

// issn: workgroup barrier, or subgroup barrier when every guest wave fits in one host subgroup (_ref/D/).
static void EmitSync(IR::IREmitter& ir, bool subgroup) {
    if (subgroup) {
        ir.SubgroupBarrier();
    } else {
        ir.Barrier();
    }
}

// Inserts barriers when a shared memory write and read occur in the same basic block.
static void EmitBarrierInBlock(IR::Block* block, bool subgroup) {
    enum class BarrierAction : u32 {
        None,
        BarrierOnWrite,
        BarrierOnRead,
    };
    BarrierAction action{};
    for (IR::Inst& inst : block->Instructions()) {
        if (IsLoadShared(inst)) {
            if (action == BarrierAction::BarrierOnRead) {
                IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                EmitSync(ir, subgroup);
            }
            action = BarrierAction::BarrierOnWrite;
            continue;
        }
        if (IsWriteShared(inst)) {
            if (action == BarrierAction::BarrierOnWrite) {
                IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                EmitSync(ir, subgroup);
            }
            action = BarrierAction::BarrierOnRead;
        }
    }
    if (action != BarrierAction::None) {
        IR::IREmitter ir{*block, --block->end()};
        EmitSync(ir, subgroup);
    }
}

using NodeSet = std::unordered_set<const IR::Block*>;

static void EmitBarrierAtBlockStart(IR::Block* block, bool subgroup) {
    auto insert_point = std::ranges::find_if_not(block->Instructions(), IR::IsPhi);
    IR::IREmitter ir{*block, insert_point};
    EmitSync(ir, subgroup);
}

// issn: lane-varying sources ported from _ref/D/ lower_wave64_pass.cpp (ISSN_LANE_DIVERGENCE).
// This recompiler has no IR::Attribute::SubgroupLtMask (v_mbcnt with -1 emits IR::Opcode::LaneId).
static bool IsAtomicWithResult(IR::Opcode op) {
    return (op >= IR::Opcode::SharedAtomicIAdd32 && op <= IR::Opcode::SharedAtomicXor64) ||
           (op >= IR::Opcode::BufferAtomicIAdd32 && op <= IR::Opcode::BufferAtomicFCmpSwap32) ||
           (op >= IR::Opcode::ImageAtomicIAdd32 && op <= IR::Opcode::ImageAtomicCmpSwap32) ||
           op == IR::Opcode::DataAppend || op == IR::Opcode::DataConsume;
}

static bool IsLaneVaryingSource(const IR::Inst& inst, bool lane_divergence) {
    const IR::Opcode op = inst.GetOpcode();
    if (op == IR::Opcode::GetAttributeU32 &&
        inst.Arg(0).Attribute() == IR::Attribute::LocalInvocationId) {
        return true;
    }
    if (!lane_divergence) {
        return false;
    }
    if (op == IR::Opcode::GetAttributeU32) {
        return inst.Arg(0).Attribute() == IR::Attribute::LocalInvocationIndex;
    }
    // Every lane of an atomic gets its own old value even at one address (e.g. append counter).
    return op == IR::Opcode::LaneId || IsAtomicWithResult(op);
}

struct DivergenceContext {
    // issn: blocks where constant-lane ReadLane is uniform in a single-wave workgroup
    // (ISSN_LDS_READLANE, _ref/D/ shared_memory_barrier_pass.cpp).
    NodeSet uniform_readlane_blocks;
    // Synchronize host subgroups only (every guest wave inside one host subgroup).
    bool subgroup{};
    // issn: ISSN_LANE_DIVERGENCE switch from Shader::Profile.
    bool lane_divergence{};
};

// issn: divergence search with optional uniform-ReadLane cutoff (_ref/D/ shared_memory_barrier_pass.cpp).
static bool SearchDivergence(const IR::U1& cond, const NodeSet* uniform_readlane_blocks,
                             bool lane_divergence, bool include_lane_id = false) {
    if (cond.IsImmediate()) {
        return false;
    }
    const IR::Inst* const start = cond.InstRecursive();
    std::unordered_set<const IR::Inst*> visited{start};
    std::queue<const IR::Inst*> queue;
    queue.push(start);
    while (!queue.empty()) {
        const IR::Inst* inst = queue.front();
        queue.pop();
        if ((include_lane_id && inst->GetOpcode() == IR::Opcode::LaneId) ||
            IsLaneVaryingSource(*inst, lane_divergence)) {
            return true;
        }
        if (uniform_readlane_blocks && inst->GetOpcode() == IR::Opcode::ReadLane &&
            inst->Arg(1).IsImmediate() && uniform_readlane_blocks->contains(inst->GetParent())) {
            continue;
        }
        for (size_t arg = inst->NumArgs(); arg--;) {
            const IR::Value value = inst->Arg(arg);
            if (value.IsImmediate()) {
                continue;
            }
            const IR::Inst* arg_inst = value.InstRecursive();
            if (visited.insert(arg_inst).second) {
                queue.push(arg_inst);
            }
        }
    }
    return false;
}

static bool IsDivergent(const IR::U1& cond, const DivergenceContext& ctx) {
    return SearchDivergence(
        cond, ctx.uniform_readlane_blocks.empty() ? nullptr : &ctx.uniform_readlane_blocks,
        ctx.lane_divergence);
}

// issn: blocks outside divergent control flow, adapted from FindWave64UniformBlocks
// (_ref/D/ lower_wave64_pass.cpp) for ISSN_LDS_READLANE.
static NodeSet FindUniformBlocks(const IR::Program& program, bool lane_divergence) {
    using Type = IR::AbstractSyntaxNode::Type;
    const auto is_divergent_cond = [lane_divergence](const IR::U1& cond) {
        return SearchDivergence(cond, nullptr, lane_divergence, /*include_lane_id=*/true);
    };

    NodeSet divergent_loops;
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        if (node.type == Type::Break && is_divergent_cond(node.data.break_node.cond)) {
            divergent_loops.emplace(node.data.break_node.merge);
        } else if (node.type == Type::Repeat && is_divergent_cond(node.data.repeat.cond)) {
            divergent_loops.emplace(node.data.repeat.merge);
        }
    }

    struct ConditionalScope {
        const IR::Block* merge;
        bool divergent;
    };

    NodeSet blocks;
    std::vector<ConditionalScope> conditionals;
    std::vector<const IR::Block*> loops;
    u32 divergence_depth{};
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        switch (node.type) {
        case Type::If: {
            const bool divergent = is_divergent_cond(node.data.if_node.cond);
            conditionals.push_back({node.data.if_node.merge, divergent});
            divergence_depth += static_cast<u32>(divergent);
            break;
        }
        case Type::EndIf:
            if (conditionals.empty() || conditionals.back().merge != node.data.end_if.merge) {
                return {};
            }
            divergence_depth -= static_cast<u32>(conditionals.back().divergent);
            conditionals.pop_back();
            break;
        case Type::Loop:
            loops.push_back(node.data.loop.merge);
            divergence_depth += static_cast<u32>(divergent_loops.contains(node.data.loop.merge));
            break;
        case Type::Repeat:
            if (loops.empty() || loops.back() != node.data.repeat.merge) {
                return {};
            }
            divergence_depth -= static_cast<u32>(divergent_loops.contains(loops.back()));
            loops.pop_back();
            break;
        case Type::Block:
            if (divergence_depth == 0) {
                blocks.emplace(node.data.block);
            }
            break;
        default:
            break;
        }
    }
    if (!conditionals.empty() || !loops.empty()) {
        return {};
    }
    return blocks;
}

// Inserts a barrier after divergent conditional blocks to avoid undefined
// behavior when some threads write and others read from shared memory.
static void EmitBarrierInMergeBlock(const IR::AbstractSyntaxNode::Data& data,
                                    NodeSet& divergence_end, u32& divergence_depth,
                                    const DivergenceContext& ctx) {
    const IR::U1 cond = data.if_node.cond;
    if (IsDivergent(cond, ctx)) {
        if (divergence_depth == 0) {
            EmitBarrierAtBlockStart(data.if_node.merge, ctx.subgroup);
        }
        ++divergence_depth;
        divergence_end.emplace(data.if_node.merge);
    }
}

// issn: defer barriers out of loops with divergent exits (_ref/D/ shared_memory_barrier_pass.cpp).
static NodeSet FindDivergentLoops(const IR::AbstractSyntaxList& syntax_list,
                                  const DivergenceContext& ctx) {
    NodeSet divergent_loops;
    for (const IR::AbstractSyntaxNode& node : syntax_list) {
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::Repeat:
            if (IsDivergent(node.data.repeat.cond, ctx)) {
                divergent_loops.emplace(node.data.repeat.merge);
            }
            break;
        case IR::AbstractSyntaxNode::Type::Break:
            if (IsDivergent(node.data.break_node.cond, ctx)) {
                divergent_loops.emplace(node.data.break_node.merge);
            }
            break;
        default:
            break;
        }
    }
    return divergent_loops;
}

static constexpr u32 GcnSubgroupSize = 64;

// issn: true only when every 64-lane guest wave fits inside one host subgroup; 32-lane GPUs
// always return false and get workgroup barriers (_ref/D/ shared_memory_barrier_pass.cpp).
static bool GuestWavesFitHostSubgroups(u32 threadgroup_size, u32 host_subgroup_size) {
    if (host_subgroup_size == 0 || host_subgroup_size % GcnSubgroupSize != 0) {
        return false;
    }
    for (u32 start = 0; start < threadgroup_size; start += GcnSubgroupSize) {
        const u32 last = std::min(start + GcnSubgroupSize, threadgroup_size) - 1;
        if (start / host_subgroup_size != last / host_subgroup_size) {
            return false;
        }
    }
    return true;
}

void SharedMemoryBarrierPass(IR::Program& program, const RuntimeInfo& runtime_info,
                             const Profile& profile) {
    if (program.info.stage != Stage::Compute) {
        return;
    }
    const auto& cs_info = runtime_info.cs_info;
    const u32 shared_memory_size = cs_info.shared_memory_size;
    const u32 threadgroup_size =
        cs_info.workgroup_size[0] * cs_info.workgroup_size[1] * cs_info.workgroup_size[2];
    // issn: cover partial-wave (<64, ISSN_LDS_SMALL) and multi-wave (>64 including non-multiples
    // of 64, ISSN_LDS_MULTI) workgroups (_ref/D/ shared_memory_barrier_pass.cpp).
    // The switches are read here, not from Shader::Profile: profile.bin is compared by size, so a
    // new field would make every existing cache folder be ignored. GetShaderBinaryVersion() folds
    // them into the cache key instead.
    const bool multi_wave = threadgroup_size > GcnSubgroupSize && LdsBarrierMultiEnabled();
    const bool partial_wave = threadgroup_size < GcnSubgroupSize && LdsBarrierSmallEnabled();
    if (shared_memory_size == 0 || threadgroup_size == 0 ||
        (threadgroup_size != GcnSubgroupSize && !multi_wave && !partial_wave) ||
        !profile.needs_lds_barriers) {
        return;
    }
    using Type = IR::AbstractSyntaxNode::Type;
    DivergenceContext ctx;
    ctx.subgroup = multi_wave && GuestWavesFitHostSubgroups(threadgroup_size, profile.subgroup_size);
    ctx.lane_divergence = LaneDivergenceEnabled();
    // issn: constant-lane ReadLane is uniform within one wave, not across waves of a larger group.
    if (!multi_wave && LdsBarrierReadLaneEnabled()) {
        ctx.uniform_readlane_blocks = FindUniformBlocks(program, ctx.lane_divergence);
    }
    u32 divergence_depth{};
    NodeSet divergence_end;
    const NodeSet divergent_loops = FindDivergentLoops(program.syntax_list, ctx);
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        if (node.type == Type::EndIf) {
            if (divergence_end.contains(node.data.end_if.merge)) {
                --divergence_depth;
            }
            continue;
        }
        // Check if branch depth is zero, we don't want to insert barrier in potentially divergent
        // code.
        if (node.type == Type::If) {
            EmitBarrierInMergeBlock(node.data, divergence_end, divergence_depth, ctx);
            continue;
        }
        if (node.type == Type::Loop && divergent_loops.contains(node.data.loop.merge)) {
            ++divergence_depth;
            continue;
        }
        if (node.type == Type::Repeat && divergent_loops.contains(node.data.repeat.merge)) {
            ASSERT(divergence_depth > 0);
            --divergence_depth;
            if (divergence_depth == 0) {
                EmitBarrierAtBlockStart(node.data.repeat.merge, ctx.subgroup);
            }
            continue;
        }
        if (node.type == Type::Block && divergence_depth == 0) {
            EmitBarrierInBlock(node.data.block, ctx.subgroup);
        }
    }
}

} // namespace Shader::Optimization
