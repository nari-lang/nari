#ifndef DISABLE_JIT
#include "asmjit_dump.h"
#include "asmjit_jit.h"
#include "asmjit_jit_async.h"
#include "core_types.h"
#include "ir.h"
#include "ir_build.h"
#include "ir_opt.h"
#include "jit_arch.h"
#include "jit_helpers.h"
#include "jit_layout.h"
#include "stl_layout.h"
#include "util.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

#include "ir_emit.h"

using namespace asmjit;
using namespace nari::bytecode;

namespace nari {
namespace jit {

static bool can_inline_leaf_method(const nari::bytecode::Chunk &chunk, uint32_t chunk_idx, const ClassLayout *layout);
static bool emit_leaf_method_body(
    arch::Compiler &lcc, const nari::bytecode::Chunk &chunk, uint32_t chunk_idx, const ClassLayout *layout,
    const std::unordered_map<uint32_t, int64_t> &global_const_ints, arch::Gp lvm, arch::Gp linst, Label deopt, arch::Gp out_ret
);
static bool can_inline_leaf_fn(
    const nari::bytecode::Chunk &chunk, uint32_t chunk_idx, uint32_t argc, const std::unordered_map<uint32_t, int64_t> &global_const_ints
);
static bool emit_leaf_fn_body(
    arch::Compiler &lcc, const nari::bytecode::Chunk &chunk, uint32_t chunk_idx,
    const std::unordered_map<uint32_t, int64_t> &global_const_ints, const arch::Gp *param_regs, uint32_t argc, Label deopt,
    arch::Gp out_ret, bool box_result
);

// Register-tier fast path: every op keeps its value in a vreg across the whole
// function. Moved verbatim from AsmJITMethodCompiler::ir_compile (asmjit_jit.cpp).
RegTierResult AsmJITMethodCompiler::compile_reg_tier(IrEmitContext &ctx) {
    auto &chunk = ctx.chunk;
    auto &chunk_idx = ctx.chunk_idx;
    auto &spec = ctx.spec;
    auto &spec_fallback = ctx.spec_fallback;
    auto &irFuncs = ctx.irFuncs;
    auto &slot_types = ctx.slot_types;
    auto &int_arr_slots = ctx.int_arr_slots;
    auto &code_holder = ctx.code_holder;
    auto &asm_logger = ctx.asm_logger;
    auto &cc = ctx.cc;
    auto &vm_reg = ctx.vm_reg;
    auto &vm_arg_scratch = ctx.vm_arg_scratch;
    auto &shutdown_requested = ctx.shutdown_requested;
    if ((irFuncs.num_params <= 4 || spec) && getenv("NARI_DISABLE_REG_JIT") == nullptr) {
        bool elig = true;
        static const bool dbg_elig = getenv("NARI_REG_TIER_DEBUG") != nullptr;
        // Register tier for array-bearing functions
        const char *reject = nullptr;
        auto ty_str = [](ir::Ty t) -> const char * {
            switch (t) {
                case ir::Ty::Bottom:
                    return "Bottom";
                case ir::Ty::Unknown:
                    return "Unknown";
                case ir::Ty::Int48:
                    return "Int48";
                case ir::Ty::Float:
                    return "Float";
                case ir::Ty::Number:
                    return "Number";
                case ir::Ty::Bool:
                    return "Bool";
                case ir::Ty::Heap:
                    return "Heap";
                case ir::Ty::None:
                    return "None";
            }
            return "?";
        };
        auto raw_rep = [](ir::Ty t) { return t == ir::Ty::Unknown || t == ir::Ty::Heap || t == ir::Ty::Number; };
        auto slot_ok = [&](ir::Ty t) {
            if (t == ir::Ty::Int48 || t == ir::Ty::Bool) {
                return true;
            }
            if (t == ir::Ty::Float) {
                return true;
            }
            if (raw_rep(t)) {
                return true;
            }
            return false;
        };
        bool needs_escape_infra = false;   // entry stack-reserve + raw machinery
        bool has_raw_slots = false;        // slot_base hoist for write-through
        bool has_load_this = false;        // prologue receiver / ClassInstance cache
        bool has_leaf_call_method = false; // prologue VMClassMethodICDataOff cache
        std::vector<ir::BlockId> value_block(irFuncs.insts.size(), ir::InvalidBlock);
        for (const ir::Block &b : irFuncs.blocks) {
            for (ir::ValueId v : b.phis) {
                value_block[v] = b.id;
            }
            for (ir::ValueId v : b.insts) {
                value_block[v] = b.id;
            }
        }
        uint32_t raw_slot_count = 0;
        for (size_t s = 0; s < slot_types.size(); s++) {
            ir::Ty t = slot_types[s];
            if (!slot_ok(t) || (!spec && s < irFuncs.num_params && !raw_rep(t))) {
                elig = false;
                if (!reject) {
                    static char buf[64];
                    snprintf(buf, sizeof(buf), "slot ty=%s", ty_str(t));
                    reject = buf;
                }
            } else if (raw_rep(t)) {
                if (t == ir::Ty::Unknown || t == ir::Ty::Heap) {
                    has_raw_slots = true;
                    raw_slot_count++;
                }
                needs_escape_infra = true;
            }
        }
        // For unspecialized parameterized functions, avoid ir-reg if there are
        // many heap-capable slots that would be flushed on every escape/call.
        if (!spec && irFuncs.num_params > 0 && raw_slot_count > 4) {
            elig = false;
            if (!reject) {
                reject = "param fn too many raw slots";
            }
        }
        for (const ir::Block &b : irFuncs.blocks) {
            if (!b.phis.empty()) {
                for (ir::ValueId pv : b.phis) {
                    const ir::Inst &pin = irFuncs.inst(pv);
                    if (pin.type != ir::Ty::Int48 && pin.type != ir::Ty::Bool && pin.type != ir::Ty::None) {
                        elig = false;
                        if (!reject) {
                            reject = "phi type non-int/bool/none";
                        }
                        break;
                    }
                }
                if (!elig) {
                    break;
                }
            }
            // Operand-type helper: with Unknown/Heap values now admitted register-arith ops
            // must PROVE their operands are raw-untagged (Int48/Bool)
            auto operands_raw_int = [&](const ir::Inst &in) {
                for (ir::ValueId ov : in.operands) {
                    ir::Ty t = irFuncs.inst(ov).type;
                    if (t != ir::Ty::Int48 && t != ir::Ty::Bool) {
                        return false;
                    }
                }
                return true;
            };
            for (ir::ValueId v : b.insts) {
                const ir::Inst &in = irFuncs.inst(v);
                for (ir::ValueId operand : in.operands) {
                    // value_block[operand] == InvalidBlock means the defining instruction is in
                    // no block: ir::optimize() detached it and left this consumer's operand list
                    // pointing at the dead ValueId. Lowering consumes operands positionally off
                    // the compile-time stack (MakeArray, for one, pops imm_u32 elements and never
                    // reads in.operands), so a stale reference cannot affect codegen. Only a def
                    // in a different *live* block is genuine unsupported cross-block dataflow.
                    if (operand < 0 || static_cast<size_t>(operand) >= value_block.size() ||
                        (value_block[operand] != b.id && value_block[operand] != ir::InvalidBlock)) {
                        elig = false;
                        if (!reject) {
                            reject = "cross-block operand without phi";
                        }
                        break;
                    }
                }
                // Result-type rule: register-arith results must be raw-representable (Int48/Bool/None)
                bool any_result_ty = false;
                switch (in.op) {
                    case ir::Op::IConst:
                    case ir::Op::BConst:
                    case ir::Op::NConst:
                    case ir::Op::StoreSlot:
                    case ir::Op::Pop:
                        break;
                    case ir::Op::LoadSlot:
                    case ir::Op::Dup:
                        any_result_ty = true; // rep follows slot/source type
                        break;
                    case ir::Op::DynAdd:
                    case ir::Op::DynSub:
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    case ir::Op::DynCmpLt:
                    case ir::Op::DynCmpLe:
                    case ir::Op::DynCmpGt:
                    case ir::Op::DynCmpGe:
                    case ir::Op::DynCmpEq:
                    case ir::Op::DynCmpNe:
                    case ir::Op::DynStrictCmpEq:
                    case ir::Op::DynStrictCmpNe:
                        // a Dyn op with a non-raw operand (e.g. the Unknown result of a Call)
                        // is lowered via ESCAPE to the general-path helper
                        if (!operands_raw_int(in)) {
                            any_result_ty = true;
                            needs_escape_infra = true;
                        }
                        break;
                    case ir::Op::IAdd:
                    case ir::Op::ISub:
                    case ir::Op::IMul:
                        if (!operands_raw_int(in) || (in.type != ir::Ty::Number && !(in.type == ir::Ty::Int48 && in.proven_int48))) {
                            elig = false;
                            if (!reject) {
                                reject = "checked integer operation has invalid type";
                            }
                        }
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    case ir::Op::ICmpLt:
                    case ir::Op::ICmpLe:
                    case ir::Op::ICmpGt:
                    case ir::Op::ICmpGe:
                    case ir::Op::ICmpEq:
                    case ir::Op::ICmpNe:
                        // Typed forms are only produced with proven-int
                        // operands; non-raw here means an inference bug.
                        if (!operands_raw_int(in)) {
                            elig = false;
                            if (!reject) {
                                reject = "typed arith/cmp operand non-raw";
                            }
                        }
                        break;
                    // fused slot-store forms
                    case ir::Op::StoreImmSlot:
                    case ir::Op::StoreBImmSlot:
                    case ir::Op::StoreNSlot:
                        break;
                    case ir::Op::CopySlot:
                        // Representation conversion raw->untagged would need
                        // a type-directed unbox; type joins make it
                        // impossible (dst ty >= src ty), but keep the guard.
                        if (in.imm_int >= 0 && static_cast<size_t>(in.imm_int) < slot_types.size() &&
                            raw_rep(slot_types[static_cast<uint32_t>(in.imm_int)]) && !raw_rep(slot_types[in.imm_u32])) {
                            elig = false;
                            if (!reject) {
                                reject = "copyslot raw->untagged";
                            }
                        }
                        // a Float xmm dst reads slot_vec[src], so src
                        // must also be an xmm Float slot.
                        if (in.imm_u32 < slot_types.size() && slot_types[in.imm_u32] == ir::Ty::Float &&
                            !(in.imm_int >= 0 && static_cast<size_t>(in.imm_int) < slot_types.size() &&
                              slot_types[static_cast<uint32_t>(in.imm_int)] == ir::Ty::Float)) {
                            elig = false;
                            if (!reject) {
                                reject = "copyslot float dst non-float src";
                            }
                        }
                        break;
                    case ir::Op::Not:
                        // Lowered as xor 1: valid ONLY for a Bool operand.
                        if (in.operands.empty() || irFuncs.inst(in.operands[0]).type != ir::Ty::Bool) {
                            elig = false;
                            if (!reject) {
                                reject = "Not on non-bool";
                            }
                        }
                        break;
                    case ir::Op::JsTruthy:
                        if (in.operands.empty() ||
                            (irFuncs.inst(in.operands[0]).type != ir::Ty::Bool && irFuncs.inst(in.operands[0]).type != ir::Ty::Int48 &&
                             irFuncs.inst(in.operands[0]).type != ir::Ty::None)) {
                            needs_escape_infra = true;
                        }
                        break;
                    case ir::Op::IsNone:
                        break;
                    // lowered inline when proven (array index ops / imod / load.global)
                    case ir::Op::IMod:
                        if (!operands_raw_int(in)) {
                            elig = false;
                            if (!reject) {
                                reject = "imod operand non-raw";
                            }
                        }
                        needs_escape_infra = true;
                        break;
                    case ir::Op::LoadIndex:
                        // A read can return None for a negative or past-end index.
                        // Until a path-sensitive bounds proof exists, the register
                        // tier must keep its result boxed and dynamically typed.
                        if (in.type == ir::Ty::Int48 &&
                            (!in.proven_inbounds || in.operands.size() < 2 || irFuncs.inst(in.operands[1]).type != ir::Ty::Int48)) {
                            elig = false;
                            if (!reject) {
                                reject = "array read inferred Int48 without bounds proof";
                            }
                        }
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    case ir::Op::StoreIndex:
                    case ir::Op::MakeArray:
                    case ir::Op::ArrayPush:
                    case ir::Op::ArraySpread:
                    case ir::Op::StrAppendSlot:
                    case ir::Op::Call:
                    case ir::Op::CallSpread:
                    case ir::Op::CallMethod:
                        if (in.imm_int == 0 && in.operands.size() == 1 && raw_rep(irFuncs.inst(in.operands[0]).type)) {
                            has_leaf_call_method = true;
                        }
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    case ir::Op::LoadGlobal:
                    case ir::Op::LoadConst:
                    case ir::Op::LoadProperty:
                    case ir::Op::StoreProperty:
                    case ir::Op::MakeObject:
                    case ir::Op::StrConcat:
                    case ir::Op::StrConcatN:
                    case ir::Op::NewInstance:
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    case ir::Op::MakeClosure: {
                        const auto &code = chunk.functions[chunk_idx].code;
                        if (in.bytecode_pc + 5 > code.size() ||
                            ((static_cast<uint16_t>(code[in.bytecode_pc + 3]) << 8) | code[in.bytecode_pc + 4]) != 0) {
                            elig = false;
                            if (!reject) {
                                reject = "MakeClosure with captures";
                            }
                        }
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    }
                    case ir::Op::LoadThis:
                        any_result_ty = true;
                        needs_escape_infra = true;
                        has_load_this = true;
                        break;
                    case ir::Op::FConst:
                        any_result_ty = true; // result rep is Float (raw bits)
                        break;
                    case ir::Op::FAdd:
                    case ir::Op::FSub:
                    case ir::Op::FMul:
                    case ir::Op::FDiv:
                        if (in.operands.size() != 2 || irFuncs.inst(in.operands[0]).type != ir::Ty::Float ||
                            irFuncs.inst(in.operands[1]).type != ir::Ty::Float) {
                            elig = false;
                            if (!reject) {
                                reject = "typed float arith operand non-float";
                            }
                        }
                        any_result_ty = true; // result rep is Float (raw bits)
                        break;
                    // typed float compare
                    case ir::Op::FCmpEq:
                    case ir::Op::FCmpNe:
                    case ir::Op::FCmpLt:
                    case ir::Op::FCmpLe:
                    case ir::Op::FCmpGt:
                    case ir::Op::FCmpGe:
                        if (in.operands.size() != 2 || irFuncs.inst(in.operands[0]).type != ir::Ty::Float ||
                            irFuncs.inst(in.operands[1]).type != ir::Ty::Float) {
                            elig = false;
                            if (!reject) {
                                reject = "typed float cmp operand non-float";
                            }
                        }
                        break;
                    case ir::Op::DynMul:
                    case ir::Op::DynDiv:
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    case ir::Op::DynMod:
                        any_result_ty = true;
                        needs_escape_infra = true;
                        break;
                    default:
                        elig = false;
                        if (!reject) {
                            static char buf[64];
                            snprintf(buf, sizeof(buf), "op %d", static_cast<int>(in.op));
                            reject = buf;
                        }
                        break;
                }
                if (!any_result_ty && in.result != ir::InvalidValue && in.type != ir::Ty::Int48 && in.type != ir::Ty::Bool &&
                    in.type != ir::Ty::None) {
                    elig = false;
                    if (!reject) {
                        reject = "result type non-int/bool/none";
                    }
                }
            }
            if (b.terminator != ir::InvalidValue) {
                const ir::Inst &tin = irFuncs.inst(b.terminator);
                for (ir::ValueId operand : tin.operands) {
                    if (operand < 0 || static_cast<size_t>(operand) >= value_block.size() ||
                        (value_block[operand] != b.id && value_block[operand] != ir::InvalidBlock)) {
                        elig = false;
                        if (!reject) {
                            reject = "cross-block terminator operand without phi";
                        }
                        break;
                    }
                }
                ir::Op to = tin.op;
                if (to != ir::Op::Jump && to != ir::Op::Branch && to != ir::Op::Return) {
                    elig = false;
                    if (!reject) {
                        reject = "non-J/B/R terminator";
                    }
                }
                if (to == ir::Op::Branch && !tin.operands.empty()) {
                    ir::Ty ct = irFuncs.inst(tin.operands[0]).type;
                    if (ct != ir::Ty::Bool && ct != ir::Ty::Int48) {
                        needs_escape_infra = true;
                    }
                }
                if (to == ir::Op::Return) {
                    needs_escape_infra = true;
                }
            }
        }
        if (dbg_elig && !elig) {
            fprintf(
                stderr, "[REG-TIER] %-30s reject: %s\n",
                chunk.functions[chunk_idx].name.empty() ? "<anon>" : chunk.functions[chunk_idx].name.c_str(), reject ? reject : "?"
            );
        }

        if (elig) {
            std::vector<arch::Gp> slot_reg(irFuncs.num_slots);
            // parallel XMM home for Float slots.
            // slot_reg[s] stays default-constructed for xmm slots
            std::vector<arch::Vec> slot_vec(irFuncs.num_slots);
            auto is_xmm_slot = [&](uint32_t s) { return s < slot_types.size() && slot_types[s] == ir::Ty::Float; };
            for (uint32_t s = 0; s < irFuncs.num_slots; s++) {
                if (is_xmm_slot(s)) {
                    slot_vec[s] = arch::new_vec_f64(cc, "slot_vec");
                    // Param xmm slots are defined by the entry load below;
                    // others get a zero write so the allocator sees a def.
                    if (!(spec && s < irFuncs.num_params)) {
                        arch::vec_zero(cc, slot_vec[s]);
                    }
                    continue;
                }
                slot_reg[s] = cc.new_gp64();
                // param slots are defined by the entry loads below (which dominate every use),
                // so no placeholder init needed
                if (s < irFuncs.num_params) {
                    continue;
                }
                if (s < slot_types.size() && raw_rep(slot_types[s])) {
                    cc.mov(slot_reg[s], Imm(static_cast<int64_t>(nb.none_tag)));
                } else {
                    cc.mov(slot_reg[s], Imm(0)); // defined for allocator
                }
            }
            if (needs_escape_infra) {
                const uint32_t stack_bound = static_cast<uint32_t>(irFuncs.insts.size()) + 8;
                Label rz_ok = cc.new_label();
                arch::Gp rz_need = cc.new_gp64("rrz_need");
                arch::Gp rz_cap = cc.new_gp64("rrz_cap");
                arch::load(cc, rz_need, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)));
                arch::load(cc, rz_cap, arch::ptr(vm_reg, static_cast<int>(VMStackCapacityOff)));
                arch::add_imm(cc, rz_need, static_cast<int64_t>(stack_bound) * static_cast<int64_t>(ValSize));
                cc.cmp(rz_need, rz_cap);
                arch::jcc(cc, arch::CC::kULT, rz_ok);
                call_u32(ctx, reinterpret_cast<const void *>(jit_reserve), stack_bound);
                cc.bind(rz_ok);
            }
            // (b) slot_base*8 hoist for raw-slot write-through (same
            // invariance argument as the general path's slot-CSE: slot_base
            // is set once at frame init; IR functions can't have upvalues).
            // The byte OFFSET survives stack reallocs; _M_start is reloaded
            // fresh at each write-through.
            arch::Gp r_sbb = cc.new_gp64("r_slot_base_bytes");
            if (has_raw_slots || spec || irFuncs.num_params > 0) {
                arch::Gp fr = cc.new_gp64("r_frame");
                arch::load(cc, fr, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)));
                arch::sub_imm(cc, fr, static_cast<int>(FrameSize));
                arch::load(cc, r_sbb, arch::ptr(fr, static_cast<int>(SlotBaseOff)));
                arch::shl(cc, r_sbb, r_sbb, 3);
            }
            // Cache frame receiver (`this`) and, when it is a ClassInstance,
            // its invariant layout pointer and field_values base pointer once in the prologue.
            arch::Gp this_val_reg, this_lay_reg, this_fb_reg, this_cic_reg;
            if (has_load_this) {
                this_val_reg = cc.new_gp64("r_this_val");
                this_lay_reg = cc.new_gp64("r_this_lay");
                this_fb_reg = cc.new_gp64("r_this_fb");
                this_cic_reg = cc.new_gp64("r_this_cic");
                cc.mov(this_lay_reg, Imm(0));
                cc.mov(this_fb_reg, Imm(0));
                arch::load(cc, this_cic_reg, arch::ptr(vm_reg, static_cast<int>(VMClassPropICDataOff)));
                arch::Gp ff = cc.new_gp64("r_this_ff");
                arch::load(cc, ff, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)));
                arch::load(cc, this_val_reg, arch::ptr(ff, static_cast<int>(-static_cast<int64_t>(FrameSize) + FrameReceiverOff)));
                Label not_ci = cc.new_label();
                arch::test_zero(cc, this_cic_reg);
                arch::jcc(cc, arch::CC::kEQ, not_ci);
                arch::Gp ttag = cc.new_gp64("r_this_tag");
                arch::mov_reg(cc, ttag, this_val_reg);
                arch::shr(cc, ttag, 48);
                arch::cmp_imm(cc, ttag.r32(), Imm(static_cast<int>(tag._heap)));
                arch::jcc(cc, arch::CC::kNE, not_ci);
                arch::Gp tptr = cc.new_gp64("r_this_ptr");
                arch::mov_reg(cc, tptr, this_val_reg);
                arch::zero_extend_48(cc, tptr);
                arch::cmp_mem8_imm(
                    cc, arch::ptr8(tptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                    Imm(static_cast<int>(ValueTag::ClassInstance))
                );
                arch::jcc(cc, arch::CC::kNE, not_ci);
                arch::load(cc, this_lay_reg, arch::ptr(tptr, static_cast<int>(ClassInstanceLayoutOff)));
                arch::load(cc, this_fb_reg, arch::ptr(tptr, static_cast<int>(ClassInstanceFieldsStartOff)));
                cc.bind(not_ci);
            }
            arch::Gp cm_ic_reg;
            if (has_leaf_call_method) {
                cm_ic_reg = cc.new_gp64("r_cm_ic_h");
                arch::load(cc, cm_ic_reg, arch::ptr(vm_reg, static_cast<int>(VMClassMethodICDataOff)));
            }
            // load params from frame slot memory into their slot registers.
            //
            // Int48-typed param slots (the speculation) get a NaN-box tag guard,
            // non-int argument gets general path.
            Label spec_fail = cc.new_label();
            bool spec_fail_used = false;
            if (irFuncs.num_params > 0) {
                arch::Gp pbase = cc.new_gp64("r_param_base");
                arch::load(cc, pbase, arch::ptr(vm_reg, static_cast<int>(VMStackStartOff)));
                arch::add2(cc, pbase, r_sbb);
                for (uint32_t s = 0; s < irFuncs.num_params && s < irFuncs.num_slots; s++) {
                    const ir::Ty pt = s < slot_types.size() ? slot_types[s] : ir::Ty::Unknown;
                    arch::load(cc, slot_reg[s], arch::ptr(pbase, static_cast<int>((static_cast<int64_t>(s) * ValSize))));
                    if (spec && pt == ir::Ty::Int48) {
                        arch::Gp ptag = cc.new_gp64("r_param_tag");
                        arch::load16_zx(cc, ptag, arch::ptr16(pbase, static_cast<int>((static_cast<int64_t>(s) * ValSize + tag.word_off))));
                        arch::cmp_imm(cc, ptag.r32(), Imm(static_cast<int>(tag._int)));
                        arch::jcc(cc, arch::CC::kNE, spec_fail);
                        spec_fail_used = true;
                        arch::sign_extend_48(cc, slot_reg[s]);
                    }
                    // raw_rep (Unknown/Heap): keep boxed bits as loaded.
                }
            }
            // Fast C-stack self-recursion kernel for capture-free 1-2 param functions
            // Eliminates per-call CallFrame  setup, VM stack spilling, and global callee lookups on recursive calls.
            {
                using SelfRecFn = uint64_t (*)(void *, uint64_t, uint64_t, uint32_t);
                constexpr uint64_t kSelfRecBail = 0xFFFFFFFFFFFFFFFFULL;
                const auto &fn_meta = chunk.functions[chunk_idx];
                bool sr_elig = (irFuncs.num_params == 1 || irFuncs.num_params == 2) && fn_meta.capture_count == 0 && !has_load_this &&
                               irFuncs.num_slots <= 8 && irFuncs.blocks.size() > 0 && irFuncs.blocks.size() <= 16 && compile_vm_ != nullptr;
                uint32_t sr_global_idx = UINT32_MAX;
                uint64_t sr_expected_closure = 0;
                uint32_t sr_call_count = 0;
                bool sr_has_load_prop = false;
                bool sr_has_make_obj = false;
                std::unordered_map<ir::ValueId, const ObjectShape *> sr_shapes;

                if (sr_elig) {
                    for (uint32_t s = 0; s < irFuncs.num_slots && s < slot_types.size(); s++) {
                        if (slot_types[s] == ir::Ty::Float) {
                            sr_elig = false;
                            break;
                        }
                    }
                }
                for (size_t bid = 0; sr_elig && bid < irFuncs.blocks.size(); bid++) {
                    const ir::Block &b = irFuncs.blocks[bid];
                    if (!b.phis.empty() || b.terminator == ir::InvalidValue) {
                        sr_elig = false;
                        break;
                    }
                    for (ir::BlockId sc : b.succs) {
                        if (sc >= 0 && static_cast<size_t>(sc) <= bid) {
                            sr_elig = false;
                            break;
                        }
                    }
                    if (!sr_elig) {
                        break;
                    }
                    const ir::Inst &bt = irFuncs.inst(b.terminator);
                    if (bt.op != ir::Op::Jump && bt.op != ir::Op::Branch && bt.op != ir::Op::Return) {
                        sr_elig = false;
                        break;
                    }
                    for (ir::ValueId vid : b.insts) {
                        const ir::Inst &in = irFuncs.inst(vid);
                        switch (in.op) {
                            case ir::Op::IConst:
                            case ir::Op::NConst:
                            case ir::Op::BConst:
                            case ir::Op::LoadSlot:
                            case ir::Op::StoreSlot:
                            case ir::Op::StoreImmSlot:
                            case ir::Op::Pop:
                            case ir::Op::Dup:
                            case ir::Op::DynAdd:
                            case ir::Op::IAdd:
                            case ir::Op::DynSub:
                            case ir::Op::ISub:
                            case ir::Op::DynMul:
                            case ir::Op::IMul:
                            case ir::Op::DynMod:
                            case ir::Op::IMod:
                            case ir::Op::DynCmpEq:
                            case ir::Op::ICmpEq:
                            case ir::Op::DynCmpNe:
                            case ir::Op::ICmpNe:
                            case ir::Op::DynCmpLt:
                            case ir::Op::ICmpLt:
                            case ir::Op::DynCmpLe:
                            case ir::Op::ICmpLe:
                            case ir::Op::DynCmpGt:
                            case ir::Op::ICmpGt:
                            case ir::Op::DynCmpGe:
                            case ir::Op::ICmpGe:
                                break;
                            case ir::Op::LoadConst:
                                if (in.imm_u32 >= fn_meta.constants.size() ||
                                    fn_meta.constants[in.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                                    sr_elig = false;
                                }
                                break;
                            case ir::Op::LoadProperty:
                                sr_has_load_prop = true;
                                break;
                            case ir::Op::LoadGlobal:
                                if (this->global_const_ints.find(in.imm_u32) == this->global_const_ints.end()) {
                                    // Must be the self-callee global (validated on Call below).
                                    if (sr_global_idx == UINT32_MAX) {
                                        sr_global_idx = in.imm_u32;
                                    } else if (sr_global_idx != in.imm_u32) {
                                        sr_elig = false;
                                    }
                                }
                                break;
                            case ir::Op::Call: {
                                const uint32_t argc = in.imm_u32;
                                if (argc != irFuncs.num_params || in.operands.size() != argc + 1) {
                                    sr_elig = false;
                                    break;
                                }
                                const ir::Inst &cin = irFuncs.inst(in.operands[0]);
                                if (cin.op != ir::Op::LoadGlobal) {
                                    sr_elig = false;
                                    break;
                                }
                                DirectCallee dc = resolve_direct_callee(ctx, in, argc);
                                if (!dc.ok || dc.fidx != chunk_idx) {
                                    sr_elig = false;
                                    break;
                                }
                                if (sr_global_idx == UINT32_MAX) {
                                    sr_global_idx = cin.imm_u32;
                                } else if (sr_global_idx != cin.imm_u32) {
                                    sr_elig = false;
                                    break;
                                }
                                if (sr_global_idx >= compile_vm_->global_cache_valid.size() ||
                                    !compile_vm_->global_cache_valid[sr_global_idx] || sr_global_idx >= compile_vm_->global_cache.size()) {
                                    sr_elig = false;
                                    break;
                                }
                                sr_expected_closure = compile_vm_->global_cache[sr_global_idx].raw_bits();
                                sr_call_count++;
                                break;
                            }
                            case ir::Op::MakeObject: {
                                const uint32_t sz = in.imm_u32;
                                if (sz < 1 || sz > 4 || in.operands.size() != sz * 2) {
                                    sr_elig = false;
                                    break;
                                }
                                uint32_t fids[4] = {};
                                for (uint32_t k = 0; k < sz; k++) {
                                    const ir::Inst &kin = irFuncs.inst(in.operands[k * 2]);
                                    if (kin.op != ir::Op::LoadConst || kin.imm_u32 >= fn_meta.constants.size() ||
                                        fn_meta.constants[kin.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                                        sr_elig = false;
                                        break;
                                    }
                                    const uint32_t sidx = fn_meta.constants[kin.imm_u32].string_idx;
                                    if (sidx >= chunk.strings.size()) {
                                        sr_elig = false;
                                        break;
                                    }
                                    uint32_t fid = intern_field(chunk.strings[sidx]);
                                    for (uint32_t p = 0; p < k; p++) {
                                        if (fids[p] == fid) {
                                            sr_elig = false;
                                            break;
                                        }
                                    }
                                    if (!sr_elig) {
                                        break;
                                    }
                                    fids[k] = fid;
                                }
                                if (sr_elig) {
                                    const ObjectShape *sh = object_shape_registry().empty_shape();
                                    for (uint32_t k = 0; k < sz; k++) {
                                        sh = object_shape_registry().extend(sh, fids[k]);
                                    }
                                    sr_shapes[vid] = sh;
                                    sr_has_make_obj = true;
                                }
                                break;
                            }
                            default:
                                sr_elig = false;
                                break;
                        }
                        if (!sr_elig) {
                            break;
                        }
                    }
                }
                if (sr_elig && sr_call_count > 0 && sr_global_idx != UINT32_MAX && sr_expected_closure != 0) {
                    CodeHolder sr_code;
                    sr_code.init(this->rt.environment(), this->rt.cpu_features());
                    arch::Compiler scc(&sr_code);
                    FuncNode *sfn = scc.add_func(FuncSignature::build<uint64_t, void *, uint64_t, uint64_t, uint32_t>());
                    arch::Gp svm = scc.new_gp64("sr_vm");
                    arch::Gp sa0 = scc.new_gp64("sr_a0");
                    arch::Gp sa1 = scc.new_gp64("sr_a1");
                    arch::Gp sdepth = scc.new_gp32("sr_depth");
                    sfn->set_arg(0, svm);
                    sfn->set_arg(1, sa0);
                    sfn->set_arg(2, sa1);
                    sfn->set_arg(3, sdepth);

                    Label sr_bail = scc.new_label();
                    std::vector<Label> sr_lbls(irFuncs.blocks.size());
                    for (auto &L : sr_lbls) {
                        L = scc.new_label();
                    }
                    std::vector<arch::Gp> sr_slots(irFuncs.num_slots);
                    std::vector<bool> sr_slot_i48(irFuncs.num_slots, false);
                    for (uint32_t s = 0; s < irFuncs.num_slots; s++) {
                        sr_slots[s] = scc.new_gp64("sr_sl");
                        sr_slot_i48[s] = (s < slot_types.size() && slot_types[s] == ir::Ty::Int48);
                        if (s == 0) {
                            arch::mov_reg(scc, sr_slots[0], sa0);
                        } else if (s == 1 && irFuncs.num_params == 2) {
                            arch::mov_reg(scc, sr_slots[1], sa1);
                        } else if (sr_slot_i48[s]) {
                            scc.mov(sr_slots[s], Imm(0));
                        } else {
                            scc.mov(sr_slots[s], Imm(static_cast<int64_t>(nb.none_tag)));
                        }
                    }
                    arch::Gp sr_oic_base;
                    // For read-only self-recursive functions whose param 0 is never overwritten
                    // (e.g. `eval_tree(node)`), cache param 0's validated ObjectObj header and
                    // entry-block property loads across all blocks dominated by entry.
                    bool sr_p0_readonly = sr_has_load_prop && !sr_has_make_obj && !sr_slot_i48[0];
                    if (sr_p0_readonly) {
                        for (const ir::Block &cb : irFuncs.blocks) {
                            for (ir::ValueId cvid : cb.insts) {
                                const ir::Inst &cin = irFuncs.inst(cvid);
                                if ((cin.op == ir::Op::StoreSlot || cin.op == ir::Op::StoreImmSlot) && cin.imm_u32 == 0) {
                                    sr_p0_readonly = false;
                                    break;
                                }
                            }
                            if (!sr_p0_readonly) {
                                break;
                            }
                        }
                    }
                    bool sr_p0_hdr_ready = false;
                    arch::Gp sr_p0_shape;
                    arch::Gp sr_p0_fptr;
                    arch::Gp sr_p0_fend;
                    std::unordered_map<uint32_t, arch::Gp> sr_p0_b0_props;
                    if (sr_has_load_prop) {
                        sr_oic_base = scc.new_gp64("sr_oicb");
                        arch::load(scc, sr_oic_base, arch::ptr(svm, static_cast<int>(VMJsGetPropStaticICStartOff)));
                    }

                    struct SRE {
                        enum Kind {
                            SelfCallee,
                            IntConst,
                            IntReg,
                            BoolConst,
                            NoneVal,
                            StrConst,
                            BoxedReg
                        } kind = NoneVal;
                        arch::Gp reg;
                        int64_t cval = 0;
                        bool is_p0 = false;
                        uint32_t from_p0_prop = UINT32_MAX;
                    };
                    std::unordered_map<uint32_t, SRE> sr_p0_b0_vals;
                    auto sr_box = [&](const SRE &e) -> arch::Gp {
                        if (e.kind == SRE::BoxedReg) {
                            return e.reg;
                        }
                        arch::Gp g = scc.new_gp64("sr_bx");
                        if (e.kind == SRE::NoneVal) {
                            scc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
                        } else if (e.kind == SRE::StrConst) {
                            scc.mov(g, Imm(e.cval));
                        } else if (e.kind == SRE::BoolConst) {
                            scc.mov(g, Imm(static_cast<int64_t>(nb.bool_tag | (e.cval ? 1ULL : 0ULL))));
                        } else if (e.kind == SRE::IntConst) {
                            scc.mov(g, Imm(static_cast<int64_t>(nb.int_tag | (static_cast<uint64_t>(e.cval) & nb.ptr_mask))));
                        } else if (e.kind == SRE::IntReg) {
                            arch::Gp t = scc.new_gp64("sr_bxt");
                            arch::mov_reg(scc, g, e.reg);
                            arch::nanbox_encode_int(scc, g, t);
                        } else {
                            scc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
                        }
                        return g;
                    };
                    auto sr_unbox_i48 = [&](const SRE &e, bool record_p0 = false) -> arch::Gp {
                        if (e.kind == SRE::IntReg) {
                            return e.reg;
                        }
                        if (e.kind == SRE::IntConst) {
                            arch::Gp g = scc.new_gp64("sr_ic");
                            scc.mov(g, Imm(e.cval));
                            return g;
                        }
                        arch::Gp t = scc.new_gp64("sr_ut");
                        arch::mov_reg(scc, t, e.reg);
                        arch::shr(scc, t, 48);
                        arch::cmp_imm(scc, t.r32(), Imm(static_cast<int>(tag._int)));
                        arch::jcc(scc, arch::CC::kNE, sr_bail);
                        arch::Gp g = scc.new_gp64("sr_uv");
                        arch::mov_reg(scc, g, e.reg);
                        arch::sign_extend_48(scc, g);
                        if (record_p0 && e.from_p0_prop != UINT32_MAX) {
                            sr_p0_b0_vals[e.from_p0_prop] = SRE{ SRE::IntReg, g, 0, false, e.from_p0_prop };
                        }
                        return g;
                    };
                    auto sr_cmp_cond = [](ir::Op op) -> arch::CC::Cond {
                        switch (op) {
                            case ir::Op::ICmpLt:
                            case ir::Op::DynCmpLt:
                                return arch::CC::kLT;
                            case ir::Op::ICmpLe:
                            case ir::Op::DynCmpLe:
                                return arch::CC::kLE;
                            case ir::Op::ICmpGt:
                            case ir::Op::DynCmpGt:
                                return arch::CC::kGT;
                            case ir::Op::ICmpGe:
                            case ir::Op::DynCmpGe:
                                return arch::CC::kGE;
                            case ir::Op::ICmpEq:
                            case ir::Op::DynCmpEq:
                                return arch::CC::kEQ;
                            default:
                                return arch::CC::kNE;
                        }
                    };

                    bool sr_ok = true;
                    for (size_t bid = 0; sr_ok && bid < irFuncs.blocks.size(); bid++) {
                        const ir::Block &b = irFuncs.blocks[bid];
                        scc.bind(sr_lbls[bid]);
                        std::vector<SRE> sst;
                        const ir::Inst &term = irFuncs.inst(b.terminator);
                        bool fuse_cmp_br = false;
                        ir::Op fused_cmp_op = ir::Op::ICmpEq;
                        if (term.op == ir::Op::Branch && !b.insts.empty() && term.operands.size() == 1 &&
                            term.operands[0] == b.insts.back()) {
                            ir::Op lop = irFuncs.inst(b.insts.back()).op;
                            if (lop == ir::Op::ICmpEq || lop == ir::Op::DynCmpEq || lop == ir::Op::ICmpNe || lop == ir::Op::DynCmpNe ||
                                lop == ir::Op::ICmpLt || lop == ir::Op::DynCmpLt || lop == ir::Op::ICmpLe || lop == ir::Op::DynCmpLe ||
                                lop == ir::Op::ICmpGt || lop == ir::Op::DynCmpGt || lop == ir::Op::ICmpGe || lop == ir::Op::DynCmpGe) {
                                fuse_cmp_br = true;
                                fused_cmp_op = lop;
                            }
                        }
                        const size_t n_body = fuse_cmp_br ? b.insts.size() - 1 : b.insts.size();
                        for (size_t ii = 0; sr_ok && ii < n_body; ii++) {
                            const ir::ValueId vid = b.insts[ii];
                            const ir::Inst &in = irFuncs.inst(vid);
                            switch (in.op) {
                                case ir::Op::IConst:
                                    sst.push_back(SRE{ SRE::IntConst, {}, in.imm_int });
                                    break;
                                case ir::Op::BConst:
                                    sst.push_back(SRE{ SRE::BoolConst, {}, in.imm_int });
                                    break;
                                case ir::Op::NConst:
                                    sst.push_back(SRE{ SRE::NoneVal, {}, 0 });
                                    break;
                                case ir::Op::LoadConst: {
                                    const uint64_t raw = chunk.get_const_string(fn_meta.constants[in.imm_u32].string_idx).raw_bits();
                                    // Keep string constants lazy (0 registers) so MakeObject key literals
                                    // never occupy callee-saved registers across recursive calls.
                                    sst.push_back(SRE{ SRE::StrConst, {}, static_cast<int64_t>(raw), false, UINT32_MAX });
                                    break;
                                }
                                case ir::Op::LoadSlot: {
                                    const uint32_t s = in.imm_u32;
                                    arch::Gp g = scc.new_gp64("sr_ld");
                                    arch::mov_reg(scc, g, sr_slots[s]);
                                    SRE e{ sr_slot_i48[s] ? SRE::IntReg : SRE::BoxedReg, g, 0, (s == 0 && sr_p0_readonly) };
                                    sst.push_back(e);
                                    break;
                                }
                                case ir::Op::StoreSlot: {
                                    if (sst.empty()) {
                                        sr_ok = false;
                                        break;
                                    }
                                    const uint32_t s = in.imm_u32;
                                    const SRE &v = sst.back();
                                    if (sr_slot_i48[s]) {
                                        arch::Gp u = sr_unbox_i48(v);
                                        arch::mov_reg(scc, sr_slots[s], u);
                                    } else {
                                        arch::Gp bx = sr_box(v);
                                        arch::mov_reg(scc, sr_slots[s], bx);
                                    }
                                    break;
                                }
                                case ir::Op::StoreImmSlot: {
                                    const uint32_t s = in.imm_u32;
                                    if (sr_slot_i48[s]) {
                                        scc.mov(sr_slots[s], Imm(in.imm_int));
                                    } else {
                                        scc.mov(
                                            sr_slots[s],
                                            Imm(static_cast<int64_t>(nb.int_tag | (static_cast<uint64_t>(in.imm_int) & nb.ptr_mask)))
                                        );
                                    }
                                    break;
                                }
                                case ir::Op::Pop:
                                    if (sst.empty()) {
                                        sr_ok = false;
                                        break;
                                    }
                                    sst.pop_back();
                                    break;
                                case ir::Op::Dup:
                                    if (sst.empty()) {
                                        sr_ok = false;
                                        break;
                                    }
                                    sst.push_back(sst.back());
                                    break;
                                case ir::Op::LoadGlobal: {
                                    if (in.imm_u32 == sr_global_idx) {
                                        sst.push_back(SRE{ SRE::SelfCallee, {}, 0 });
                                    } else {
                                        auto git = this->global_const_ints.find(in.imm_u32);
                                        if (git == this->global_const_ints.end()) {
                                            sr_ok = false;
                                            break;
                                        }
                                        sst.push_back(SRE{ SRE::IntConst, {}, git->second });
                                    }
                                    break;
                                }
                                case ir::Op::LoadProperty: {
                                    if (sst.empty() || sst.back().kind != SRE::BoxedReg) {
                                        sr_ok = false;
                                        break;
                                    }
                                    SRE robj = sst.back();
                                    sst.pop_back();
                                    const uint32_t name_idx = in.imm_u32;
                                    if (robj.is_p0 && sr_p0_hdr_ready) {
                                        auto pit = sr_p0_b0_vals.find(name_idx);
                                        if (pit != sr_p0_b0_vals.end()) {
                                            sst.push_back(pit->second);
                                            break;
                                        }
                                        // Param 0 was already validated as a lazy-free ObjectObj in entry block b0.
                                        arch::Gp oic = scc.new_gp64("sr_oic");
                                        arch::lea(
                                            scc, oic, sr_oic_base,
                                            static_cast<int64_t>(name_idx) * static_cast<int64_t>(sizeof(JsGetPropStaticIC))
                                        );
                                        arch::cmp_mem(
                                            scc, sr_p0_shape,
                                            arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, shape)))
                                        );
                                        arch::jcc(scc, arch::CC::kNE, sr_bail);
                                        arch::Gp oslot = scc.new_gp64("sr_os");
                                        arch::load32_zx_mem(
                                            scc, oslot, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, slot)))
                                        );
                                        arch::Gp faddr = scc.new_gp64("sr_fa");
                                        arch::shl(scc, oslot, oslot, 3);
                                        arch::add3(scc, faddr, sr_p0_fptr, oslot);
                                        arch::cmp_jcc(scc, faddr, sr_p0_fend, arch::CC::kUGE, sr_bail);
                                        arch::Gp g = scc.new_gp64("sr_lpv");
                                        arch::load(scc, g, arch::ptr(faddr, 0));
                                        SRE res_e{ SRE::BoxedReg, g, 0, false, (bid == 0) ? name_idx : UINT32_MAX };
                                        if (bid == 0) {
                                            sr_p0_b0_vals[name_idx] = res_e;
                                        }
                                        sst.push_back(res_e);
                                        break;
                                    }
                                    arch::Gp ot = scc.new_gp64("sr_lpt");
                                    arch::mov_reg(scc, ot, robj.reg);
                                    arch::shr(scc, ot, 48);
                                    arch::cmp_imm(scc, ot.r32(), Imm(static_cast<int>(tag._heap)));
                                    arch::jcc(scc, arch::CC::kNE, sr_bail);
                                    arch::Gp optr = scc.new_gp64("sr_lpp");
                                    arch::mov_reg(scc, optr, robj.reg);
                                    arch::zero_extend_48(scc, optr);
                                    arch::cmp_mem8_imm(
                                        scc, arch::ptr8(optr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                        Imm(static_cast<int>(ValueTag::Object))
                                    );
                                    arch::jcc(scc, arch::CC::kNE, sr_bail);
                                    arch::Gp oic = scc.new_gp64("sr_oic");
                                    arch::lea(
                                        scc, oic, sr_oic_base,
                                        static_cast<int64_t>(name_idx) * static_cast<int64_t>(sizeof(JsGetPropStaticIC))
                                    );
                                    arch::Gp sh = scc.new_gp64("sr_sh");
                                    arch::load(scc, sh, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, shape))));
                                    arch::cmp_mem(scc, sh, arch::ptr(optr, static_cast<int>(ObjShapeOff)));
                                    arch::jcc(scc, arch::CC::kNE, sr_bail);
                                    arch::cmp_mem8_imm(
                                        scc, arch::ptr8(optr, static_cast<int>(NARI_JIT_OFF(HeapHeader, gc_fast_obj))), Imm(1)
                                    );
                                    arch::jcc(scc, arch::CC::kNE, sr_bail);
                                    arch::Gp oslot = scc.new_gp64("sr_os");
                                    arch::load32_zx_mem(
                                        scc, oslot, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, slot)))
                                    );
                                    arch::Gp fptr = scc.new_gp64("sr_fp");
                                    arch::load(scc, fptr, arch::ptr(optr, static_cast<int>(ObjFieldsStartOff)));
                                    arch::Gp fend = scc.new_gp64("sr_fe");
                                    arch::load(scc, fend, arch::ptr(optr, static_cast<int>(ObjFieldsFinishOff)));
                                    if (robj.is_p0 && bid == 0) {
                                        sr_p0_hdr_ready = true;
                                        sr_p0_shape = sh;
                                        sr_p0_fptr = fptr;
                                        sr_p0_fend = fend;
                                    }
                                    arch::Gp faddr = scc.new_gp64("sr_fa");
                                    arch::shl(scc, oslot, oslot, 3);
                                    arch::add3(scc, faddr, fptr, oslot);
                                    arch::cmp_jcc(scc, faddr, fend, arch::CC::kUGE, sr_bail);
                                    arch::Gp g = scc.new_gp64("sr_lpv");
                                    arch::load(scc, g, arch::ptr(faddr, 0));
                                    SRE res_e{ SRE::BoxedReg, g, 0, false, (robj.is_p0 && bid == 0) ? name_idx : UINT32_MAX };
                                    if (robj.is_p0 && bid == 0) {
                                        sr_p0_b0_vals[name_idx] = res_e;
                                    }
                                    sst.push_back(res_e);
                                    break;
                                }
                                case ir::Op::MakeObject: {
                                    const uint32_t sz = in.imm_u32;
                                    const uint32_t nv = sz * 2;
                                    if (sst.size() < nv) {
                                        sr_ok = false;
                                        break;
                                    }
                                    std::vector<SRE> kv(nv);
                                    for (uint32_t k = 0; k < nv; k++) {
                                        kv[nv - 1 - k] = sst.back();
                                        sst.pop_back();
                                    }
                                    const ObjectShape *sh = sr_shapes[vid];
                                    arch::Gp vregs[4];
                                    for (uint32_t k = 0; k < 4; k++) {
                                        if (k < sz) {
                                            vregs[k] = sr_box(kv[k * 2 + 1]);
                                        } else {
                                            vregs[k] = scc.new_gp64("sr_mp");
                                            scc.mov(vregs[k], Imm(0));
                                        }
                                    }
                                    arch::Gp shr = scc.new_gp64("sr_msh");
                                    scc.mov(shr, Imm(reinterpret_cast<int64_t>(sh)));
                                    arch::Gp szr = scc.new_gp64("sr_msz");
                                    scc.mov(szr, Imm(static_cast<int64_t>(sz)));
                                    arch::Gp g = scc.new_gp64("sr_mres");
                                    InvokeNode *inv = nullptr;
                                    scc.invoke(
                                        Out(inv), Imm(reinterpret_cast<uint64_t>(jit_make_object_shaped_raw)),
                                        FuncSignature::build<uint64_t, const void *, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t>()
                                    );
                                    inv->set_arg(0, shr);
                                    inv->set_arg(1, szr);
                                    inv->set_arg(2, vregs[0]);
                                    inv->set_arg(3, vregs[1]);
                                    inv->set_arg(4, vregs[2]);
                                    inv->set_arg(5, vregs[3]);
                                    inv->set_ret(0, g);
                                    sst.push_back(SRE{ SRE::BoxedReg, g, 0 });
                                    break;
                                }
                                case ir::Op::Call: {
                                    const uint32_t argc = in.imm_u32;
                                    if (sst.size() < argc + 1) {
                                        sr_ok = false;
                                        break;
                                    }
                                    SRE args[2];
                                    for (uint32_t k = 0; k < argc; k++) {
                                        args[argc - 1 - k] = sst.back();
                                        sst.pop_back();
                                    }
                                    if (sst.back().kind != SRE::SelfCallee) {
                                        sr_ok = false;
                                        break;
                                    }
                                    sst.pop_back();
                                    arch::test(scc, sdepth, sdepth);
                                    arch::jcc(scc, arch::CC::kEQ, sr_bail);
                                    arch::Gp ca0 = sr_slot_i48[0] ? sr_unbox_i48(args[0]) : sr_box(args[0]);
                                    arch::Gp ca1;
                                    if (argc == 2) {
                                        ca1 = sr_slot_i48[1] ? sr_unbox_i48(args[1]) : sr_box(args[1]);
                                    } else {
                                        ca1 = scc.new_gp64("sr_ca1");
                                        scc.mov(ca1, Imm(0));
                                    }
                                    arch::Gp ndepth = scc.new_gp32("sr_nd");
                                    scc.mov(ndepth, sdepth);
                                    arch::sub_imm(scc, ndepth, 1);
                                    arch::Gp g = scc.new_gp64("sr_cres");
                                    InvokeNode *inv = nullptr;
                                    scc.invoke(
                                        Out(inv), sfn->label(), FuncSignature::build<uint64_t, void *, uint64_t, uint64_t, uint32_t>()
                                    );
                                    inv->set_arg(0, svm);
                                    inv->set_arg(1, ca0);
                                    inv->set_arg(2, ca1);
                                    inv->set_arg(3, ndepth);
                                    inv->set_ret(0, g);
                                    arch::cmp_imm(scc, g, Imm(-1));
                                    arch::jcc(scc, arch::CC::kEQ, sr_bail);
                                    sst.push_back(SRE{ SRE::BoxedReg, g, 0 });
                                    break;
                                }
                                case ir::Op::DynAdd:
                                case ir::Op::IAdd:
                                case ir::Op::DynSub:
                                case ir::Op::ISub: {
                                    if (sst.size() < 2) {
                                        sr_ok = false;
                                        break;
                                    }
                                    SRE rb = sst.back();
                                    sst.pop_back();
                                    SRE ra = sst.back();
                                    sst.pop_back();
                                    const bool is_add = (in.op == ir::Op::DynAdd || in.op == ir::Op::IAdd);
                                    arch::Gp lhs = sr_unbox_i48(ra);
                                    arch::Gp res = scc.new_gp64("sr_as");
                                    if (rb.kind == SRE::IntConst && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                                        arch::lea(scc, res, lhs, is_add ? rb.cval : -rb.cval);
                                    } else {
                                        arch::Gp rhs = sr_unbox_i48(rb);
                                        if (is_add) {
                                            arch::add3(scc, res, lhs, rhs);
                                        } else {
                                            arch::sub3(scc, res, lhs, rhs);
                                        }
                                    }
                                    arch::Gp chk = scc.new_gp64("sr_asc");
                                    arch::mov_reg(scc, chk, res);
                                    arch::sign_extend_48(scc, chk);
                                    scc.cmp(chk, res);
                                    arch::jcc(scc, arch::CC::kNE, sr_bail);
                                    sst.push_back(SRE{ SRE::IntReg, res, 0 });
                                    break;
                                }
                                case ir::Op::DynMul:
                                case ir::Op::IMul: {
                                    if (sst.size() < 2) {
                                        sr_ok = false;
                                        break;
                                    }
                                    SRE rb = sst.back();
                                    sst.pop_back();
                                    SRE ra = sst.back();
                                    sst.pop_back();
                                    arch::Gp lhs = sr_unbox_i48(ra);
                                    arch::Gp res = scc.new_gp64("sr_mul");
                                    if (rb.kind == SRE::IntConst && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                                        arch::imul_imm_checked(scc, res, lhs, rb.cval, sr_bail);
                                    } else {
                                        arch::Gp rhs = sr_unbox_i48(rb);
                                        arch::imul_checked(scc, res, lhs, rhs, sr_bail);
                                    }
                                    arch::Gp chk = scc.new_gp64("sr_mc");
                                    arch::mov_reg(scc, chk, res);
                                    arch::sign_extend_48(scc, chk);
                                    scc.cmp(chk, res);
                                    arch::jcc(scc, arch::CC::kNE, sr_bail);
                                    sst.push_back(SRE{ SRE::IntReg, res, 0 });
                                    break;
                                }
                                case ir::Op::DynMod:
                                case ir::Op::IMod: {
                                    if (sst.size() < 2) {
                                        sr_ok = false;
                                        break;
                                    }
                                    SRE rb = sst.back();
                                    sst.pop_back();
                                    SRE ra = sst.back();
                                    sst.pop_back();
                                    arch::Gp lhs = sr_unbox_i48(ra);
                                    arch::Gp res = scc.new_gp64("sr_mod");
                                    if (rb.kind == SRE::IntConst && rb.cval > 0) {
                                        arch::smod_const(scc, res, lhs, rb.cval);
                                    } else {
                                        arch::Gp rhs = sr_unbox_i48(rb);
                                        arch::test_zero(scc, rhs);
                                        arch::jcc(scc, arch::CC::kEQ, sr_bail);
                                        arch::cmp_imm(scc, rhs, Imm(-1));
                                        arch::jcc(scc, arch::CC::kEQ, sr_bail);
                                        arch::smod_only(scc, res, lhs, rhs);
                                    }
                                    sst.push_back(SRE{ SRE::IntReg, res, 0 });
                                    break;
                                }
                                default:
                                    sr_ok = false;
                                    break;
                            }
                        }
                        if (!sr_ok) {
                            break;
                        }
                        if (term.op == ir::Op::Jump) {
                            arch::jmp(scc, sr_lbls[term.target0]);
                        } else if (term.op == ir::Op::Return) {
                            arch::Gp rv;
                            if (!term.operands.empty() && !sst.empty()) {
                                rv = sr_box(sst.back());
                            } else {
                                rv = scc.new_gp64("sr_rn");
                                scc.mov(rv, Imm(static_cast<int64_t>(nb.none_tag)));
                            }
                            scc.ret(rv);
                        } else if (term.op == ir::Op::Branch && fuse_cmp_br && sst.size() >= 2) {
                            SRE rb = sst.back();
                            sst.pop_back();
                            SRE ra = sst.back();
                            sst.pop_back();
                            arch::Gp lhs = sr_unbox_i48(ra, bid == 0);
                            if (rb.kind == SRE::IntConst && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                                arch::cmp_imm(scc, lhs, Imm(rb.cval));
                            } else {
                                arch::Gp rhs = sr_unbox_i48(rb, bid == 0);
                                scc.cmp(lhs, rhs);
                            }
                            arch::jcc(scc, sr_cmp_cond(fused_cmp_op), sr_lbls[term.target0]);
                            arch::jmp(scc, sr_lbls[term.target1]);
                        } else {
                            sr_ok = false;
                        }
                    }
                    if (sr_ok) {
                        scc.bind(sr_bail);
                        arch::Gp br = scc.new_gp64("sr_br");
                        scc.mov(br, Imm(static_cast<int64_t>(kSelfRecBail)));
                        scc.ret(br);
                        scc.end_func();
                        if (scc.finalize() == kErrorOk) {
                            SelfRecFn sr_fn = nullptr;
                            if (this->rt.add(&sr_fn, &sr_code) == kErrorOk && sr_fn != nullptr) {
                                // Top-level wrapper: validate global callee & depth headroom, invoke sr_fn.
                                Label sr_fallback = cc.new_label();
                                const uint32_t kMaxSelfDepth = sr_has_make_obj ? 20u : 256u;
                                arch::Gp gvs = cc.new_gp64("sr_gvs");
                                arch::Gp gvf = cc.new_gp64("sr_gvf");
                                arch::load(cc, gvs, arch::ptr(vm_reg, static_cast<int>(VMGlobalCacheValidStartOff)));
                                arch::load(cc, gvf, arch::ptr(vm_reg, static_cast<int>(VMGlobalCacheValidFinishOff)));
                                arch::add_imm(cc, gvs, static_cast<int64_t>(sr_global_idx));
                                cc.cmp(gvs, gvf);
                                arch::jcc(cc, arch::CC::kUGE, sr_fallback);
                                arch::Gp gvok = cc.new_gp64("sr_gvok");
                                arch::load8_zx(cc, gvok, arch::ptr8(gvs, 0));
                                arch::test_zero(cc, gvok);
                                arch::jcc(cc, arch::CC::kEQ, sr_fallback);
                                arch::Gp gcs = cc.new_gp64("sr_gcs");
                                arch::load(cc, gcs, arch::ptr(vm_reg, static_cast<int>(VMGlobalCacheStartOff)));
                                arch::Gp gcv = cc.new_gp64("sr_gcv");
                                arch::load(cc, gcv, arch::ptr(gcs, static_cast<int>(sr_global_idx) * static_cast<int>(ValSize)));
                                arch::Gp exp_c = cc.new_gp64("sr_expc");
                                cc.mov(exp_c, Imm(static_cast<int64_t>(sr_expected_closure)));
                                cc.cmp(gcv, exp_c);
                                arch::jcc(cc, arch::CC::kNE, sr_fallback);
                                // Ensure at least kMaxSelfDepth frames of call-depth headroom.
                                arch::Gp ff = cc.new_gp64("sr_ff");
                                arch::Gp fs = cc.new_gp64("sr_fs");
                                arch::load(cc, ff, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)));
                                arch::load(cc, fs, arch::ptr(vm_reg, static_cast<int>(FramesStartOff)));
                                arch::add_imm(
                                    cc, fs, static_cast<int64_t>(MAX_CALL_DEPTH - kMaxSelfDepth) * static_cast<int64_t>(FrameSize)
                                );
                                cc.cmp(ff, fs);
                                arch::jcc(cc, arch::CC::kUGE, sr_fallback);

                                arch::Gp w_a1;
                                if (irFuncs.num_params == 2) {
                                    w_a1 = slot_reg[1];
                                } else {
                                    w_a1 = cc.new_gp64("sr_wa1");
                                    cc.mov(w_a1, Imm(0));
                                }
                                arch::Gp w_d = cc.new_gp32("sr_wd");
                                cc.mov(w_d, Imm(static_cast<int64_t>(kMaxSelfDepth)));
                                arch::Gp w_res = cc.new_gp64("sr_wres");
                                InvokeNode *winv = nullptr;
                                cc.invoke(
                                    Out(winv), Imm(reinterpret_cast<uint64_t>(sr_fn)),
                                    FuncSignature::build<uint64_t, void *, uint64_t, uint64_t, uint32_t>()
                                );
                                winv->set_arg(0, vm_reg);
                                winv->set_arg(1, slot_reg[0]);
                                winv->set_arg(2, w_a1);
                                winv->set_arg(3, w_d);
                                winv->set_ret(0, w_res);
                                arch::cmp_imm(cc, w_res, Imm(-1));
                                arch::jcc(cc, arch::CC::kEQ, sr_fallback);

                                // Fast return: write result to [sbase + 0], pop frame, optional safepoint.
                                arch::Gp rsb = cc.new_gp64("sr_rsb");
                                arch::load(cc, rsb, arch::ptr(vm_reg, static_cast<int>(VMStackStartOff)));
                                arch::add2(cc, rsb, r_sbb);
                                arch::store(cc, arch::ptr(rsb, 0), w_res);
                                arch::add_imm(cc, rsb, static_cast<int64_t>(ValSize));
                                arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)), rsb);
                                arch::Gp rff = cc.new_gp64("sr_rff");
                                arch::load(cc, rff, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)));
                                arch::sub_imm(cc, rff, static_cast<int64_t>(FrameSize));
                                arch::store(cc, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)), rff);
                                if (sr_has_make_obj) {
                                    Label sp_skip = cc.new_label();
                                    arch::Gp tp = cc.new_gp64("sr_tp");
                                    cc.mov(tp, Imm(reinterpret_cast<int64_t>(GarbageCollector::instance().trigger_collection_ptr())));
                                    arch::cmp_mem8_imm(cc, arch::ptr8(tp, 0), Imm(0));
                                    arch::jcc(cc, arch::CC::kEQ, sp_skip);
                                    InvokeNode *spinv = nullptr;
                                    cc.invoke(
                                        Out(spinv), Imm(reinterpret_cast<uint64_t>(jit_safepoint_keep)),
                                        FuncSignature::build<void, void *>()
                                    );
                                    spinv->set_arg(0, vm_reg);
                                    cc.bind(sp_skip);
                                }
                                cc.ret();
                                cc.bind(sr_fallback);
                            }
                        }
                    }
                }
            }
            // Write-through is deferred to escape_ex (the only place GC can run).
            // Fast-path stores stay purely in slot_reg[s] with zero memory traffic.
            // For functions with many heap-capable slots, single-write non-param
            // Unknown/Heap slots write through to frame slot memory at their
            // StoreSlot instead of being re-spilled in every cold escape_ex stub.
            // This prevents cold stubs from inflating their register-allocator
            // weight and evicting hot-loop variables to stack spills.
            std::vector<uint8_t> write_through_slot(irFuncs.num_slots, 0);
            bool has_escape_flush_slots = false;
            if (has_raw_slots) {
                uint32_t heap_slot_cnt = 0;
                std::vector<uint32_t> slot_writes(irFuncs.num_slots, 0);
                std::vector<uint8_t> slot_non_store(irFuncs.num_slots, 0);
                for (uint32_t s = 0; s < irFuncs.num_slots && s < slot_types.size(); s++) {
                    if (slot_types[s] == ir::Ty::Unknown || slot_types[s] == ir::Ty::Heap) {
                        heap_slot_cnt++;
                    }
                }
                if (heap_slot_cnt >= 4) {
                    for (const ir::Block &b : irFuncs.blocks) {
                        for (ir::ValueId vid : b.insts) {
                            const ir::Inst &in = irFuncs.inst(vid);
                            switch (in.op) {
                                case ir::Op::StoreSlot:
                                    if (in.imm_u32 < irFuncs.num_slots) {
                                        slot_writes[in.imm_u32]++;
                                    }
                                    break;
                                case ir::Op::StoreImmSlot:
                                case ir::Op::StoreBImmSlot:
                                case ir::Op::StoreNSlot:
                                case ir::Op::StoreCSlot:
                                case ir::Op::CopySlot:
                                case ir::Op::StrAppendSlot:
                                    if (in.imm_u32 < irFuncs.num_slots) {
                                        slot_non_store[in.imm_u32] = 1;
                                    }
                                    break;
                                default:
                                    break;
                            }
                        }
                    }
                    for (uint32_t s = irFuncs.num_params; s < irFuncs.num_slots && s < slot_types.size(); s++) {
                        if ((slot_types[s] == ir::Ty::Unknown || slot_types[s] == ir::Ty::Heap) && slot_writes[s] == 1 &&
                            !slot_non_store[s]) {
                            write_through_slot[s] = 1;
                        }
                    }
                }
                for (uint32_t s = 0; s < irFuncs.num_slots && s < slot_types.size(); s++) {
                    if ((slot_types[s] == ir::Ty::Unknown || slot_types[s] == ir::Ty::Heap) && !write_through_slot[s]) {
                        has_escape_flush_slots = true;
                        break;
                    }
                }
            }
            auto slot_write_through = [&](uint32_t s) {
                if (s < write_through_slot.size() && write_through_slot[s]) {
                    arch::Gp sbase = cc.new_gp64("r_wt_sb");
                    arch::load(cc, sbase, arch::ptr(vm_reg, static_cast<int>(VMStackStartOff)));
                    arch::add2(cc, sbase, r_sbb);
                    arch::store(cc, arch::ptr(sbase, static_cast<int>(s) * static_cast<int>(ValSize)), slot_reg[s]);
                }
            };
            // one stable Gp per phi value, written by each pred at the
            // pred's exit (before the jmp/jcc) and read at the successor block's
            // entry as if it were on the operand stack
            std::unordered_map<ir::ValueId, arch::Gp> phi_reg;
            for (const ir::Block &b : irFuncs.blocks) {
                for (ir::ValueId pv : b.phis) {
                    arch::Gp g = cc.new_gp64();
                    cc.mov(g, Imm(0)); // defined for allocator before first cross-edge write
                    phi_reg.emplace(pv, g);
                }
            }
            std::vector<asmjit::Label> rlabels(irFuncs.blocks.size());
            for (auto &L : rlabels) {
                L = cc.new_label();
            }
            // reachable set from entry
            std::vector<bool> reach(irFuncs.blocks.size(), false);
            if (irFuncs.entry >= 0 && static_cast<size_t>(irFuncs.entry) < irFuncs.blocks.size()) {
                std::vector<ir::BlockId> stk{ irFuncs.entry };
                reach[irFuncs.entry] = true;
                while (!stk.empty()) {
                    ir::BlockId bb = stk.back();
                    stk.pop_back();
                    for (ir::BlockId s : irFuncs.blocks[bb].succs) {
                        if (s >= 0 && static_cast<size_t>(s) < reach.size() && !reach[s]) {
                            reach[s] = true;
                            stk.push_back(s);
                        }
                    }
                }
            }
            // Array-header hoist plan (LICM of the invariant array base/size out
            // of a read loop; see plan_array_header_hoist in ir_opt.h). Allocate
            // one function-scoped GP per cached slot for the base pointer and one
            // for the element count, materialized once at the preheader and read
            // at every LoadIndex in the loop body.
            ir::IntArraySlots hoist_candidates = int_arr_slots;
            ir::IntArraySlots guarded_hoist_candidates;
            for (const ir::Block &b : irFuncs.blocks) {
                for (ir::ValueId v : b.insts) {
                    const ir::Inst &in = irFuncs.inst(v);
                    if ((in.op == ir::Op::LoadIndex || in.op == ir::Op::StoreIndex) && !in.operands.empty()) {
                        const ir::Inst &obj = irFuncs.inst(in.operands[0]);
                        if (obj.op == ir::Op::LoadSlot && obj.imm_u32 < slot_types.size() && raw_rep(slot_types[obj.imm_u32])) {
                            if (in.proven_array_receiver) {
                                hoist_candidates.insert(obj.imm_u32);
                            } else if (in.op == ir::Op::LoadIndex) {
                                guarded_hoist_candidates.insert(obj.imm_u32);
                            }
                        }
                    }
                }
            }
            for (uint32_t s : hoist_candidates) {
                guarded_hoist_candidates.erase(s);
            }
            ir::ArrayHeaderHoist hoist_plan = ir::plan_array_header_hoist(irFuncs, hoist_candidates, guarded_hoist_candidates);
            std::vector<arch::Gp> hdr_base(irFuncs.num_slots);
            std::vector<arch::Gp> hdr_size(irFuncs.num_slots);
            for (uint32_t s : hoist_plan.slots) {
                if (s >= irFuncs.num_slots) {
                    continue;
                }
                hdr_base[s] = cc.new_gp64("hdr_base");
                hdr_size[s] = cc.new_gp64("hdr_size");
                cc.mov(hdr_base[s], Imm(0)); // defined for allocator
                cc.mov(hdr_size[s], Imm(0));
            }
            // Fallthrough elision, reachable blocks are emitted in ascending bid order,
            // so an edge to the next reachable block needs no jump.
            static const bool fallthrough_opt = true;
            std::vector<ir::BlockId> fallthrough_bid(irFuncs.blocks.size(), -1);
            {
                ir::BlockId prev = -1;
                for (size_t j = 0; j < irFuncs.blocks.size(); j++) {
                    if (!reach[j]) {
                        continue;
                    }
                    if (prev >= 0) {
                        fallthrough_bid[prev] = (ir::BlockId)j;
                    }
                    prev = (ir::BlockId)j;
                }
            }
            struct RE {
                arch::Gp reg;
                ir::Ty ty;
                bool is_const = false; // value is a compile-time int constant in `cval`
                int64_t cval = 0;
                // cached XMM form of a Float RE
                arch::Vec vec;
                bool has_vec = false;
                // false when the value lives only in `vec` and the GP form hasn't been materialized yet
                bool has_reg = true;
                // true when this RE holds the current frame's `this` receiver
                bool is_this = false;
                // if != UINT32_MAX, `vec` directly aliases `slot_vec[alias_xmm_slot]`
                uint32_t alias_xmm_slot = UINT32_MAX;
            };
            struct DynCmpSlowStub {
                Label slow;
                const void *helper;
                RE ra;
                RE rb;
                ir::BlockId t0;
                ir::BlockId t1;
            };
            struct CallMethodSlowStub {
                Label slow;
                Label done;
                uint32_t method_idx;
                RE rrecv;
                arch::Gp res;
                ir::Ty rty;
            };
            std::vector<CallMethodSlowStub> call_method_stubs;
            std::vector<DynCmpSlowStub> dyn_cmp_stubs;
            struct DynAddSlowStub {
                Label slow;
                Label done;
                const void *helper;
                arch::Gp dst;
                RE ra;
                RE rb;
                ir::Ty rty;
            };
            std::vector<DynAddSlowStub> dyn_add_stubs;
            struct LoadIndexSlowStub {
                Label slow;
                Label oob;
                Label done;
                arch::Gp dst;
                RE ra;
                RE ri;
                ir::Ty rty;
            };
            std::vector<LoadIndexSlowStub> load_index_stubs;
            struct OobNoneStub {
                Label oob;
                Label done;
                arch::Gp dst;
            };
            std::vector<OobNoneStub> oob_none_stubs;
            struct StoreIndexSlowStub {
                Label slow;
                Label done;
                RE ra;
                RE ri;
                RE rv;
                ir::Ty in_ty;
                bool use_hoist;
                uint32_t si_slot;
            };
            std::vector<StoreIndexSlowStub> store_index_stubs;
            struct InlineCallSlowStub {
                Label slow;
                Label done;
                arch::Gp dst;
                uint32_t argc;
                uint32_t site_imm;
                std::vector<RE> args;
                ir::Ty in_ty;
                int hint;
                DirectCallee dc;
            };
            std::vector<InlineCallSlowStub> inline_call_stubs;
            struct LengthSlowStub {
                Label check_str;
                Label slow;
                Label done;
                arch::Gp dst;
                arch::Gp ptr;
                RE rrecv;
                ir::Ty rty;
                uint32_t fused_hoist_slot;
            };
            std::vector<LengthSlowStub> length_stubs;
            std::vector<std::pair<Label, ir::BlockId>> backedge_poll_stubs;
            // Materialize an operand into a register (lazily for constants and vec-only float results).
            // Caches into `e.reg`
            auto reg_of = [&](RE &e) -> arch::Gp {
                if (e.is_const) {
                    arch::Gp g = cc.new_gp64();
                    cc.mov(g, Imm(e.cval));
                    e.reg = g;
                    e.is_const = false;
                    e.has_reg = true;
                } else if (!e.has_reg) {
                    // vec-only float result: emit the deferred vec_to_gp now.
                    arch::Gp g = cc.new_gp64("r_lazygp");
                    arch::vec_to_gp(cc, g, e.vec);
                    e.reg = g;
                    e.has_reg = true;
                }
                return e.reg;
            };
            // get the XMM form of a Float RE, reusing a cached vec from a producing float op when present
            // Hoist frequently used FConst bit patterns into prologue XMM registers
            // so inner loops avoid repeated imm64 + gp_to_vec materializations.
            std::unordered_map<uint64_t, arch::Vec> fconst_vecs;
            {
                for (size_t bid = 0; bid < irFuncs.blocks.size() && fconst_vecs.size() < 6; bid++) {
                    if (!reach[bid]) {
                        continue;
                    }
                    for (ir::ValueId vid : irFuncs.blocks[bid].insts) {
                        const ir::Inst &in = irFuncs.inst(vid);
                        if (in.op == ir::Op::FConst) {
                            uint64_t bits = 0;
                            memcpy(&bits, &in.imm_float, sizeof(bits));
                            if (fconst_vecs.find(bits) == fconst_vecs.end()) {
                                arch::Gp tmp = cc.new_gp64("rfck");
                                cc.mov(tmp, Imm(bits));
                                arch::Vec v = arch::new_vec_f64(cc, "rfcv");
                                arch::gp_to_vec(cc, v, tmp);
                                fconst_vecs.emplace(bits, v);
                                if (fconst_vecs.size() >= 6) {
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            auto vec_of = [&](RE &e) -> arch::Vec {
                if (e.has_vec) {
                    return e.vec;
                }
                if (e.is_const && e.ty == ir::Ty::Float) {
                    auto it = fconst_vecs.find(static_cast<uint64_t>(e.cval));
                    if (it != fconst_vecs.end()) {
                        e.vec = it->second;
                        e.has_vec = true;
                        return it->second;
                    }
                }
                arch::Vec v = arch::new_vec_f64(cc, "rfv");
                arch::gp_to_vec(cc, v, reg_of(e));
                e.vec = v;
                e.has_vec = true;
                return v;
            };
            // Compile-time operand stack.
            std::vector<RE> st;
            // produce a vreg holding the full boxed Value bits of an RE
            // (consts are encoded as immediates, raw-rep REs are returned as-is)
            auto box_re = [&](RE &e) -> arch::Gp {
                if (raw_rep(e.ty)) {
                    return e.reg; // already boxed bits (never const)
                }
                arch::Gp g = cc.new_gp64("r_box");
                if (e.ty == ir::Ty::Float) {
                    // a Float RE holds raw f64 bits, which are the boxed Value (make_float has no tag)
                    if (e.is_const) {
                        cc.mov(g, Imm(e.cval));
                    } else if (!e.has_reg) {
                        // vec-only float result. box_re must not mutate (slow-path safe),
                        // so materialize into a fresh reg from the cached vec WITHOUT caching back into e.
                        arch::vec_to_gp(cc, g, e.vec);
                    } else {
                        return e.reg;
                    }
                } else if (e.ty == ir::Ty::None) {
                    cc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
                } else if (e.ty == ir::Ty::Bool) {
                    if (e.is_const) {
                        cc.mov(g, Imm(static_cast<int64_t>(nb.bool_tag | (e.cval ? 1u : 0u))));
                    } else {
                        arch::or_imm(cc, g, e.reg, static_cast<int64_t>(nb.bool_tag));
                    }
                } else { // Int48 raw payload
                    if (e.is_const) {
                        cc.mov(g, Imm(static_cast<int64_t>(nb.int_tag | (static_cast<uint64_t>(e.cval) & nb.ptr_mask))));
                    } else {
                        arch::Gp tmp = cc.new_gp64("r_boxt");
                        arch::mov_reg(cc, g, e.reg);
                        arch::nanbox_encode_int(cc, g, tmp);
                    }
                }
                return g;
            };
            // hand one op to a general-path (memory-stack ABI) helper.
            // Boxes + spills the entire operand stack to vm->stack.
            // The helper reads operands there, and a GC inside must see this frame's heap values
            auto escape_ex = [&](const void *helper, int kind, uint32_t immA, uint64_t immB, std::vector<RE *> extra, size_t consumed,
                                 bool produces, ir::Ty result_ty, int kind_hint = -1, const DirectCallee *dc = nullptr) -> RE {
                // Flush heap-capable local slot registers to frame memory so GC
                // sees all live roots before calling into the runtime/callee.
                if (has_escape_flush_slots) {
                    arch::Gp sbase = cc.new_gp64("r_esc_sb");
                    arch::load(cc, sbase, arch::ptr(vm_reg, static_cast<int>(VMStackStartOff)));
                    arch::add2(cc, sbase, r_sbb);
                    for (uint32_t s = 0; s < irFuncs.num_slots && s < slot_types.size(); s++) {
                        if ((slot_types[s] == ir::Ty::Unknown || slot_types[s] == ir::Ty::Heap) && !write_through_slot[s]) {
                            arch::store(cc, arch::ptr(sbase, static_cast<int>(s) * static_cast<int>(ValSize)), slot_reg[s]);
                        }
                    }
                }
                const size_t n = st.size() + extra.size();
                arch::Gp fin = cc.new_gp64("r_esc_fin");
                arch::load(cc, fin, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)));
                for (size_t i = 0; i < st.size(); i++) {
                    arch::Gp b = box_re(st[i]);
                    arch::store(cc, arch::ptr(fin, static_cast<int>((i * static_cast<size_t>(ValSize)))), b);
                }
                for (size_t i = 0; i < extra.size(); i++) {
                    arch::Gp b = box_re(*extra[i]);
                    arch::store(cc, arch::ptr(fin, static_cast<int>(((st.size() + i) * static_cast<size_t>(ValSize)))), b);
                }
                if (n) {
                    arch::add_imm(cc, fin, static_cast<int64_t>(n) * ValSize);
                    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)), fin);
                }
                if (kind == 0) {
                    call0(ctx, helper);
                } else if (kind == 1) {
                    call_u32(ctx, helper, immA);
                } else if (kind == 2) {
                    call_u32_u32(ctx, helper, immA, static_cast<uint32_t>(immB));
                } else if (kind == 3) {
                    // the inline call fast path
                    emit_ir_call_value(ctx, immA, static_cast<uint32_t>(immB), kind_hint, dc);
                } else if (kind == 5) {
                    call_u32_u64(ctx, helper, immA, immB);
                } else if (kind == 6) {
                    call_i64(ctx, helper, static_cast<int64_t>(immB));
                } else {
                    emit_call_typeof(ctx);
                }
                RE out;
                out.ty = result_ty;
                arch::Gp fin2 = cc.new_gp64("r_esc_fin2");
                arch::load(cc, fin2, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)));
                if (produces) {
                    arch::Gp res = cc.new_gp64("r_esc_res");
                    arch::load(cc, res, arch::ptr(fin2, static_cast<int>((-ValSize))));
                    if (result_ty == ir::Ty::Int48) {
                        arch::sign_extend_48(cc, res);
                    } else if (result_ty == ir::Ty::Bool) {
                        arch::and_imm(cc, res, res, 1);
                    }
                    out.reg = res;
                } else {
                    out.reg = cc.new_gp64("r_esc_void");
                    cc.mov(out.reg, Imm(0));
                }
                const int64_t drop = static_cast<int64_t>((n - consumed + (produces ? 1 : 0))) * ValSize;
                if (drop) {
                    arch::sub_imm(cc, fin2, drop);
                    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)), fin2);
                }
                if (has_load_this) {
                    arch::load(cc, this_cic_reg, arch::ptr(vm_reg, static_cast<int>(VMClassPropICDataOff)));
                }
                if (has_leaf_call_method) {
                    arch::load(cc, cm_ic_reg, arch::ptr(vm_reg, static_cast<int>(VMClassMethodICDataOff)));
                }
                return out;
            };
            // is this RE a raw untagged int/bool payload (inline register arith is valid) vs. boxed Value bits / none?
            auto re_raw = [](const RE &e) { return e.ty == ir::Ty::Int48 || e.ty == ir::Ty::Bool; };
            // Result-type clamp for escaped Dyn ops
            auto esc_result_ty = [&](ir::Ty t) {
                if (t == ir::Ty::Int48 || t == ir::Ty::Bool || raw_rep(t)) {
                    return t;
                }
                // a Float result's raw bits ARE the value (no tag),
                // so escape_ex keeps them unchanged and box_re round-trips them
                if (t == ir::Ty::Float) {
                    return t;
                }
                return ir::Ty::Unknown;
            };
            auto cmp_cond = [](ir::Op o) {
                switch (o) {
                    case ir::Op::DynCmpLt:
                    case ir::Op::ICmpLt:
                        return arch::CC::kLT;
                    case ir::Op::DynCmpLe:
                    case ir::Op::ICmpLe:
                        return arch::CC::kLE;
                    case ir::Op::DynCmpGt:
                    case ir::Op::ICmpGt:
                        return arch::CC::kGT;
                    case ir::Op::DynCmpGe:
                    case ir::Op::ICmpGe:
                        return arch::CC::kGE;
                    case ir::Op::DynCmpEq:
                    case ir::Op::DynStrictCmpEq:
                    case ir::Op::ICmpEq:
                        return arch::CC::kEQ;
                    default:
                        return arch::CC::kNE;
                }
            };
            struct FloatExprKey {
                ir::Op op;
                uint32_t s0;
                uint32_t s1;
            };
            // Pre-scan `slot >= 0 && slot < N` (N > 0) range-check block pairs so
            // the second block is skipped cleanly (not emitted as unreachable code)
            // and fallthrough targets are updated.
            struct RangeFuseInfo {
                bool active = false;
                ir::BlockId target0 = ir::InvalidBlock;
                int64_t upper = 0;
            };
            std::vector<RangeFuseInfo> range_fuse(irFuncs.blocks.size());
            for (size_t bid = 0; bid < irFuncs.blocks.size(); bid++) {
                if (!reach[bid]) {
                    continue;
                }
                const ir::Block &b = irFuncs.blocks[bid];
                if (b.insts.empty() || b.terminator == ir::InvalidValue) {
                    continue;
                }
                const ir::Inst &t = irFuncs.inst(b.terminator);
                if (t.op != ir::Op::Branch || t.operands.size() != 1 || t.operands[0] != b.insts.back()) {
                    continue;
                }
                const ir::Inst &cmp_in = irFuncs.inst(b.insts.back());
                if (cmp_in.op != ir::Op::ICmpGe || cmp_in.operands.size() != 2) {
                    continue;
                }
                const ir::Inst &lhs = irFuncs.inst(cmp_in.operands[0]);
                const ir::Inst &rhs = irFuncs.inst(cmp_in.operands[1]);
                if (lhs.op != ir::Op::LoadSlot || rhs.op != ir::Op::IConst || rhs.imm_int != 0) {
                    continue;
                }
                const ir::BlockId b2_id = t.target0;
                if (b2_id < 0 || static_cast<size_t>(b2_id) >= irFuncs.blocks.size() || !reach[b2_id]) {
                    continue;
                }
                const ir::Block &b2 = irFuncs.blocks[b2_id];
                if (b2.preds.size() != 1 || !b2.phis.empty() || b2.insts.size() != 3 || b2.terminator == ir::InvalidValue ||
                    b2.start_pc <= b.start_pc) {
                    continue;
                }
                const ir::Inst &i0 = irFuncs.inst(b2.insts[0]);
                const ir::Inst &i1 = irFuncs.inst(b2.insts[1]);
                const ir::Inst &i2 = irFuncs.inst(b2.insts[2]);
                const ir::Inst &bt2 = irFuncs.inst(b2.terminator);
                if (i0.op == ir::Op::LoadSlot && i0.imm_u32 == lhs.imm_u32 && i1.op == ir::Op::IConst && i1.imm_int > 0 &&
                    i1.imm_int <= INT32_MAX && i2.op == ir::Op::ICmpLt && i2.operands.size() == 2 && i2.operands[0] == b2.insts[0] &&
                    i2.operands[1] == b2.insts[1] && bt2.op == ir::Op::Branch && bt2.operands.size() == 1 &&
                    bt2.operands[0] == b2.insts[2] && bt2.target1 == t.target1 && bt2.target0 >= 0 &&
                    static_cast<size_t>(bt2.target0) < irFuncs.blocks.size() && irFuncs.blocks[bt2.target0].phis.empty() &&
                    irFuncs.blocks[bt2.target0].start_pc > b.start_pc && irFuncs.blocks[t.target1].phis.empty()) {
                    range_fuse[bid] = { true, bt2.target0, i1.imm_int };
                    reach[b2_id] = false;
                }
            }
            for (size_t bid = 0; bid < irFuncs.blocks.size(); bid++) {
                if (!reach[bid]) {
                    continue;
                }
                ir::BlockId next_ft = ir::InvalidBlock;
                for (size_t nb = bid + 1; nb < irFuncs.blocks.size(); nb++) {
                    if (reach[nb]) {
                        next_ft = static_cast<ir::BlockId>(nb);
                        break;
                    }
                }
                fallthrough_bid[bid] = next_ft;
            }
            // Scalar replacement for non-escaping single-block MakeObject literals stored in a local slot.
            struct ScalarObjInfo {
                ir::BlockId block = 0;
                ir::ValueId mk_vid = ir::InvalidValue;
                std::unordered_map<uint32_t, uint32_t> fid_to_field_idx;
            };
            std::unordered_map<uint32_t, ScalarObjInfo> scalar_obj_slots;
            std::unordered_map<ir::ValueId, uint32_t> scalar_mk_to_slot;
            {
                bool has_closure = false;
                std::vector<uint32_t> val_uses(irFuncs.insts.size(), 0);
                std::vector<ir::ValueId> val_first_user(irFuncs.insts.size(), ir::InvalidValue);
                std::vector<ir::ValueId> val_second_user(irFuncs.insts.size(), ir::InvalidValue);
                std::vector<int> vid_block(irFuncs.insts.size(), -1);
                std::vector<size_t> vid_pos(irFuncs.insts.size(), 0);
                for (size_t bid = 0; bid < irFuncs.blocks.size(); bid++) {
                    const ir::Block &b = irFuncs.blocks[bid];
                    for (size_t idx = 0; idx < b.insts.size(); idx++) {
                        ir::ValueId vid = b.insts[idx];
                        vid_block[vid] = static_cast<int>(bid);
                        vid_pos[vid] = idx;
                        const ir::Inst &in = irFuncs.inst(vid);
                        if (in.op == ir::Op::MakeClosure) {
                            has_closure = true;
                        }
                        for (ir::ValueId opv : in.operands) {
                            if (opv >= 0 && static_cast<size_t>(opv) < val_uses.size()) {
                                if (val_uses[opv] == 0) {
                                    val_first_user[opv] = vid;
                                } else if (val_uses[opv] == 1) {
                                    val_second_user[opv] = vid;
                                }
                                val_uses[opv]++;
                            }
                        }
                    }
                    if (b.terminator != ir::InvalidValue) {
                        const ir::Inst &tin = irFuncs.inst(b.terminator);
                        for (ir::ValueId opv : tin.operands) {
                            if (opv >= 0 && static_cast<size_t>(opv) < val_uses.size()) {
                                val_uses[opv] += 2;
                            }
                        }
                    }
                }
                if (!has_closure) {
                    const auto &fmeta = chunk.functions[chunk_idx];
                    for (uint32_t s = irFuncs.num_params; s < irFuncs.num_slots; s++) {
                        if (!raw_rep(slot_types[s])) {
                            continue;
                        }
                        bool ok = true;
                        int write_bid = -1;
                        size_t write_pos = 0;
                        ir::ValueId mk_vid = ir::InvalidValue;
                        std::vector<std::pair<int, size_t>> reads;
                        std::vector<ir::ValueId> read_vids;
                        for (size_t bid = 0; bid < irFuncs.blocks.size() && ok; bid++) {
                            const ir::Block &b = irFuncs.blocks[bid];
                            for (size_t idx = 0; idx < b.insts.size() && ok; idx++) {
                                ir::ValueId vid = b.insts[idx];
                                const ir::Inst &in = irFuncs.inst(vid);
                                switch (in.op) {
                                    case ir::Op::StoreSlot:
                                        if (in.imm_u32 == s) {
                                            if (write_bid != -1 || in.operands.size() != 1) {
                                                ok = false;
                                                break;
                                            }
                                            ir::ValueId src = in.operands[0];
                                            if (src < 0 || static_cast<size_t>(src) >= irFuncs.insts.size() ||
                                                irFuncs.inst(src).op != ir::Op::MakeObject || vid_block[src] != static_cast<int>(bid)) {
                                                ok = false;
                                                break;
                                            }
                                            write_bid = static_cast<int>(bid);
                                            write_pos = idx;
                                            mk_vid = src;
                                        }
                                        break;
                                    case ir::Op::StoreImmSlot:
                                    case ir::Op::StoreBImmSlot:
                                    case ir::Op::StoreNSlot:
                                    case ir::Op::StoreCSlot:
                                    case ir::Op::CopySlot:
                                        if (in.imm_u32 == s || (in.op == ir::Op::CopySlot && in.imm_int == static_cast<int64_t>(s))) {
                                            ok = false;
                                        }
                                        break;
                                    case ir::Op::LoadSlot:
                                        if (in.imm_u32 == s) {
                                            reads.push_back({ static_cast<int>(bid), idx });
                                            read_vids.push_back(vid);
                                        }
                                        break;
                                    default:
                                        break;
                                }
                            }
                        }
                        if (!ok || write_bid < 0 || reads.empty()) {
                            continue;
                        }
                        // Check mk_vid uses: only StoreSlot and optional Pop.
                        if (val_uses[mk_vid] > 2) {
                            continue;
                        }
                        if (val_uses[mk_vid] == 2) {
                            ir::ValueId u0 = val_first_user[mk_vid];
                            ir::ValueId u1 = val_second_user[mk_vid];
                            bool u0_store = (u0 != ir::InvalidValue && irFuncs.inst(u0).op == ir::Op::StoreSlot);
                            bool u1_pop = (u1 != ir::InvalidValue && irFuncs.inst(u1).op == ir::Op::Pop);
                            if (!(u0_store && u1_pop)) {
                                continue;
                            }
                        }
                        const ir::Inst &mkin = irFuncs.inst(mk_vid);
                        const uint32_t mksz = mkin.imm_u32;
                        if (mksz == 0 || mksz > 8 || mkin.operands.size() != mksz * 2) {
                            continue;
                        }
                        std::unordered_map<uint32_t, uint32_t> fid_map;
                        for (uint32_t k = 0; k < mksz; k++) {
                            const ir::Inst &kin = irFuncs.inst(mkin.operands[k * 2]);
                            if (kin.op != ir::Op::LoadConst || kin.imm_u32 >= fmeta.constants.size() ||
                                fmeta.constants[kin.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                                ok = false;
                                break;
                            }
                            uint32_t sidx = fmeta.constants[kin.imm_u32].string_idx;
                            if (sidx >= chunk.strings.size()) {
                                ok = false;
                                break;
                            }
                            uint32_t fid = intern_field(chunk.strings[sidx]);
                            if (!fid_map.emplace(fid, k).second) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            continue;
                        }
                        size_t last_use_pos = write_pos;
                        for (size_t ri = 0; ri < reads.size(); ri++) {
                            if (reads[ri].first != write_bid || reads[ri].second <= write_pos) {
                                ok = false;
                                break;
                            }
                            ir::ValueId lvid = read_vids[ri];
                            if (val_uses[lvid] != 1) {
                                ok = false;
                                break;
                            }
                            ir::ValueId u = val_first_user[lvid];
                            if (u == ir::InvalidValue || vid_block[u] != write_bid) {
                                ok = false;
                                break;
                            }
                            const ir::Inst &uin = irFuncs.inst(u);
                            if (uin.op != ir::Op::LoadProperty || uin.operands.size() != 1 || uin.operands[0] != lvid ||
                                uin.imm_u32 >= chunk.strings.size()) {
                                ok = false;
                                break;
                            }
                            uint32_t fid = intern_field(chunk.strings[uin.imm_u32]);
                            if (fid_map.find(fid) == fid_map.end()) {
                                ok = false;
                                break;
                            }
                            if (vid_pos[u] > last_use_pos) {
                                last_use_pos = vid_pos[u];
                            }
                        }
                        if (!ok) {
                            continue;
                        }
                        // Ensure no GC/call/side-effecting op occurs between StoreSlot and the last LoadProperty.
                        const ir::Block &wb = irFuncs.blocks[static_cast<size_t>(write_bid)];
                        for (size_t p = write_pos + 1; p <= last_use_pos; p++) {
                            switch (irFuncs.inst(wb.insts[p]).op) {
                                case ir::Op::Pop:
                                case ir::Op::Dup:
                                case ir::Op::LoadConst:
                                case ir::Op::IConst:
                                case ir::Op::FConst:
                                case ir::Op::BConst:
                                case ir::Op::NConst:
                                case ir::Op::LoadSlot:
                                case ir::Op::LoadProperty:
                                case ir::Op::IAdd:
                                case ir::Op::ISub:
                                case ir::Op::IMul:
                                case ir::Op::IMod:
                                case ir::Op::FAdd:
                                case ir::Op::FSub:
                                case ir::Op::FMul:
                                case ir::Op::FDiv:
                                    break;
                                default:
                                    ok = false;
                                    break;
                            }
                            if (!ok) {
                                break;
                            }
                        }
                        if (!ok) {
                            continue;
                        }
                        ScalarObjInfo info;
                        info.block = static_cast<ir::BlockId>(write_bid);
                        info.mk_vid = mk_vid;
                        info.fid_to_field_idx = std::move(fid_map);
                        scalar_obj_slots.emplace(s, std::move(info));
                        scalar_mk_to_slot[mk_vid] = s;
                    }
                }
            }
            std::unordered_map<uint32_t, std::vector<arch::Gp>> scalar_obj_fields;

            std::vector<std::vector<std::pair<FloatExprKey, arch::Vec>>> blk_fexpr_out(irFuncs.blocks.size());
            std::vector<uint8_t> blk_fexpr_emitted(irFuncs.blocks.size(), 0);
            for (size_t bid = 0; bid < irFuncs.blocks.size(); bid++) {
                if (!reach[bid]) {
                    continue;
                }
                scalar_obj_fields.clear();
                const ir::Block &b = irFuncs.blocks[bid];
                cc.bind(rlabels[bid]);
                st.clear();
                std::vector<std::pair<FloatExprKey, arch::Vec>> fexpr_cache;
                if (b.preds.size() == 1) {
                    ir::BlockId p = b.preds[0];
                    if (p >= 0 && static_cast<size_t>(p) < blk_fexpr_emitted.size() && blk_fexpr_emitted[p]) {
                        fexpr_cache = blk_fexpr_out[p];
                    }
                }
                auto invalidate_fexpr_slot = [&](uint32_t s) {
                    fexpr_cache.erase(
                        std::remove_if(
                            fexpr_cache.begin(), fexpr_cache.end(), [s](const auto &e) { return e.first.s0 == s || e.first.s1 == s; }
                        ),
                        fexpr_cache.end()
                    );
                };
                for (ir::ValueId pv : b.phis) {
                    const ir::Inst &pin = irFuncs.inst(pv);
                    RE e;
                    auto phi_it = phi_reg.find(pv);
                    if (phi_it == phi_reg.end()) {
                        report(chunk, chunk_idx, "BAIL missing phi reg");
                        return { RegTierOutcome::Failed, nullptr };
                    }
                    e.reg = phi_it->second;
                    e.ty = pin.type;
                    st.push_back(e);
                }
                // if this block is a chosen preheader for proven slots, materialize them at block entry.
                {
                    auto mit = hoist_plan.materialize.find((ir::BlockId)bid);
                    if (mit != hoist_plan.materialize.end()) {
                        for (uint32_t s : mit->second) {
                            if (guarded_hoist_candidates.count(s) != 0) {
                                continue; // guarded slots materialize at block exit (right before Jump)
                            }
                            arch::Gp ptr = cc.new_gp64("hdr_ptr");
                            arch::mov_reg(cc, ptr, slot_reg[s]);
                            arch::zero_extend_48(cc, ptr);
                            arch::load(cc, hdr_base[s], arch::ptr(ptr, static_cast<int>(ArrayVecStartOff)));
                            arch::load(cc, hdr_size[s], arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                            arch::sub2(cc, hdr_size[s], hdr_base[s]);
                            arch::shr(cc, hdr_size[s], 3);
                        }
                    }
                }
                // Fuse a trailing comparison into a Branch: emit cmp+jcc directly,
                // leaving no materialized bool (avoids a per-iteration spill).
                bool fuse_cmp = false;
                // fused boxed-int DynCmp -> branch (reg tier)
                bool fuse_dyn_cmp = false;
                // fused float-cmp -> branch (reg tier)
                bool fuse_fcmp = false;
                ir::Op fused_op = ir::Op::DynCmpLt;
                if (b.terminator != ir::InvalidValue && !b.insts.empty()) {
                    const ir::Inst &term = irFuncs.inst(b.terminator);
                    const ir::Inst &last = irFuncs.inst(b.insts.back());
                    bool is_cmp = last.op == ir::Op::DynCmpLt || last.op == ir::Op::DynCmpLe || last.op == ir::Op::DynCmpGt ||
                                  last.op == ir::Op::DynCmpGe || last.op == ir::Op::DynCmpEq || last.op == ir::Op::DynCmpNe ||
                                  last.op == ir::Op::DynStrictCmpEq || last.op == ir::Op::DynStrictCmpNe || last.op == ir::Op::ICmpLt ||
                                  last.op == ir::Op::ICmpLe || last.op == ir::Op::ICmpGt || last.op == ir::Op::ICmpGe ||
                                  last.op == ir::Op::ICmpEq || last.op == ir::Op::ICmpNe;
                    // Ordered float relops only (Eq/Ne need the ZF+PF combine, not a single jcc).
                    // Both operands must be Float.
                    bool is_fcmp = (last.op == ir::Op::FCmpLt || last.op == ir::Op::FCmpLe || last.op == ir::Op::FCmpGt ||
                                    last.op == ir::Op::FCmpGe) &&
                                   last.operands.size() == 2 && irFuncs.inst(last.operands[0]).type == ir::Ty::Float &&
                                   irFuncs.inst(last.operands[1]).type == ir::Ty::Float;
                    // fusion emits a raw register cmp, so both
                    // operands must be raw-rep
                    bool cmp_operands_raw = true;
                    if (is_cmp) {
                        bool is_icmp = last.op == ir::Op::ICmpLt || last.op == ir::Op::ICmpLe || last.op == ir::Op::ICmpGt ||
                                       last.op == ir::Op::ICmpGe || last.op == ir::Op::ICmpEq || last.op == ir::Op::ICmpNe;
                        ir::Ty first_ty = ir::Ty::Unknown;
                        bool have_first = false;
                        for (ir::ValueId ov : last.operands) {
                            ir::Ty t = irFuncs.inst(ov).type;
                            if (t != ir::Ty::Int48 && t != ir::Ty::Bool) {
                                cmp_operands_raw = false;
                            }
                            if (!is_icmp) {
                                if (!have_first) {
                                    first_ty = t;
                                    have_first = true;
                                } else if (t != first_ty) {
                                    cmp_operands_raw = false;
                                }
                            }
                        }
                    }
                    bool cmp_operands_dyn_int = is_cmp && !cmp_operands_raw && last.operands.size() == 2;
                    if (cmp_operands_dyn_int) {
                        ir::Ty ta = irFuncs.inst(last.operands[0]).type;
                        ir::Ty tb = irFuncs.inst(last.operands[1]).type;
                        cmp_operands_dyn_int = (ta == ir::Ty::Int48 || raw_rep(ta)) && (tb == ir::Ty::Int48 || raw_rep(tb));
                    }
                    if (term.op == ir::Op::Branch && ((is_cmp && (cmp_operands_raw || cmp_operands_dyn_int)) || is_fcmp) &&
                        !term.operands.empty() && term.operands[0] == b.insts.back()) {
                        // don't fuse if either branch successor has phis
                        bool succ_has_phi = false;
                        if (term.target0 >= 0 && static_cast<size_t>(term.target0) < irFuncs.blocks.size() &&
                            !irFuncs.blocks[term.target0].phis.empty()) {
                            succ_has_phi = true;
                        }
                        if (term.target1 >= 0 && static_cast<size_t>(term.target1) < irFuncs.blocks.size() &&
                            !irFuncs.blocks[term.target1].phis.empty()) {
                            succ_has_phi = true;
                        }
                        if (!succ_has_phi) {
                            fused_op = last.op;
                            if (is_fcmp) {
                                fuse_fcmp = true;
                            } else if (cmp_operands_raw) {
                                fuse_cmp = true;
                            } else {
                                fuse_dyn_cmp = true;
                            }
                        }
                    }
                }
                // write phi sources at the predecessor side. after exec, `st` carries `succ.phis.size()` items.
                auto emit_phi_writes_to = [&](ir::BlockId succ, size_t st_top_offset) {
                    if (succ < 0 || static_cast<size_t>(succ) >= irFuncs.blocks.size()) {
                        return;
                    }
                    const ir::Block &succ_block = irFuncs.blocks[succ];
                    if (succ_block.phis.empty()) {
                        return;
                    }
                    // The predecessor side stack residual must have exactly succ_block.phis.size() items
                    size_t avail = (st.size() >= st_top_offset) ? (st.size() - st_top_offset) : 0;
                    size_t n = succ_block.phis.size();
                    if (avail < n) {
                        return; // mismatch; caller will fall back via finalize fail
                    }
                    size_t base = avail - n; // stack[base..base+n) -> phi[0..n)
                    for (size_t i = 0; i < n; i++) {
                        auto phi_it = phi_reg.find(succ_block.phis[i]);
                        if (phi_it == phi_reg.end()) {
                            return; // caller will fall back via finalize fail
                        }
                        arch::mov_reg(cc, phi_it->second, reg_of(st[base + i]));
                    }
                };
                bool this_checked_in_block = false;
                std::unordered_map<uint32_t, arch::Gp> this_slot_cache;
                std::unordered_set<uint32_t> hoisted_in_block;
                size_t n_body = (fuse_cmp || fuse_dyn_cmp || fuse_fcmp) ? b.insts.size() - 1 : b.insts.size();
                for (size_t ii = 0; ii < n_body; ii++) {
                    const ir::Inst &in = irFuncs.inst(b.insts[ii]);
                    switch (in.op) {
                        case ir::Op::IConst: {
                            RE e;
                            e.ty = ir::Ty::Int48;
                            e.is_const = true;
                            e.cval = in.imm_int;
                            st.push_back(e);
                            break;
                        }
                        case ir::Op::FConst: {
                            // push the raw f64 bit pattern as a const RE
                            RE e;
                            e.ty = ir::Ty::Float;
                            e.is_const = true;
                            int64_t bits;
                            memcpy(&bits, &in.imm_float, sizeof(bits));
                            e.cval = bits;
                            st.push_back(e);
                            break;
                        }
                        case ir::Op::BConst: {
                            RE e;
                            e.ty = ir::Ty::Bool;
                            e.is_const = true;
                            e.cval = in.imm_int;
                            st.push_back(e);
                            break;
                        }
                        case ir::Op::NConst: {
                            RE e;
                            e.ty = ir::Ty::None;
                            e.is_const = true;
                            e.cval = 0;
                            st.push_back(e);
                            break;
                        }
                        case ir::Op::LoadSlot: {
                            const uint32_t s = in.imm_u32;
                            if (is_xmm_slot(s)) {
                                // Alias slot_vec[s] directly to avoid redundant movapd copies;
                                // StoreSlot/CopySlot snapshot any aliasing stack entries before mutating.
                                RE e;
                                e.ty = ir::Ty::Float;
                                e.vec = slot_vec[s];
                                e.has_vec = true;
                                e.has_reg = false;
                                e.alias_xmm_slot = s;
                                st.push_back(e);
                                break;
                            }
                            arch::Gp g = cc.new_gp64();
                            arch::mov_reg(cc, g, slot_reg[s]); // snapshot
                            st.push_back({ g, slot_types[s] });
                            break;
                        }
                        case ir::Op::StoreSlot: {
                            const uint32_t s = in.imm_u32;
                            if (is_xmm_slot(s)) {
                                // Snapshot any stack entries aliasing slot_vec[s] before overwriting it.
                                arch::Vec src_v = vec_of(st.back());
                                for (RE &se : st) {
                                    if (se.alias_xmm_slot == s) {
                                        arch::Vec snap = arch::new_vec_f64(cc, "snap_slot");
                                        arch::vec_copy(cc, snap, slot_vec[s]);
                                        if (&se == &st.back()) {
                                            src_v = snap;
                                        }
                                        se.vec = snap;
                                        se.alias_xmm_slot = UINT32_MAX;
                                    }
                                }
                                arch::vec_copy(cc, slot_vec[s], src_v);
                                invalidate_fexpr_slot(s);
                            } else if (raw_rep(slot_types[s])) {
                                // raw-rep slot, store boxed bits and write through to frame slot memory
                                arch::mov_reg(cc, slot_reg[s], box_re(st.back()));
                                slot_write_through(s);
                            } else {
                                arch::mov_reg(cc, slot_reg[s], reg_of(st.back())); // peek
                            }
                            break;
                        }
                        case ir::Op::Pop:
                            st.pop_back();
                            break;
                        case ir::Op::Dup:
                            st.push_back(st.back());
                            break;
                        // fused slot-store ops
                        // No SSA result, no stack change
                        case ir::Op::StoreImmSlot:
                            if (raw_rep(slot_types[in.imm_u32])) {
                                cc.mov(
                                    slot_reg[in.imm_u32],
                                    Imm(static_cast<int64_t>(nb.int_tag | (static_cast<uint64_t>(in.imm_int) & nb.ptr_mask)))
                                );
                                slot_write_through(in.imm_u32);
                            } else {
                                cc.mov(slot_reg[in.imm_u32], Imm(in.imm_int));
                            }
                            break;
                        case ir::Op::StoreBImmSlot:
                            if (raw_rep(slot_types[in.imm_u32])) {
                                cc.mov(slot_reg[in.imm_u32], Imm(static_cast<int64_t>(nb.bool_tag | (in.imm_int ? 1ULL : 0ULL))));
                                slot_write_through(in.imm_u32);
                            } else {
                                cc.mov(slot_reg[in.imm_u32], Imm(in.imm_int ? 1 : 0));
                            }
                            break;
                        case ir::Op::StoreNSlot:
                            if (raw_rep(slot_types[in.imm_u32])) {
                                cc.mov(slot_reg[in.imm_u32], Imm(static_cast<int64_t>(nb.none_tag)));
                                slot_write_through(in.imm_u32);
                            } else {
                                cc.mov(slot_reg[in.imm_u32], Imm(0));
                            }
                            break;
                        case ir::Op::CopySlot: {
                            const uint32_t src = static_cast<uint32_t>(in.imm_int);
                            const uint32_t dst = in.imm_u32;
                            if (is_xmm_slot(dst)) {
                                // Float->Float slot copy stays in XMM.
                                for (RE &se : st) {
                                    if (se.alias_xmm_slot == dst) {
                                        arch::Vec snap = arch::new_vec_f64(cc, "snap_copy");
                                        arch::vec_copy(cc, snap, slot_vec[dst]);
                                        se.vec = snap;
                                        se.alias_xmm_slot = UINT32_MAX;
                                    }
                                }
                                arch::vec_copy(cc, slot_vec[dst], slot_vec[src]);
                                invalidate_fexpr_slot(dst);
                                break;
                            }
                            const bool src_raw = raw_rep(slot_types[src]);
                            const bool dst_raw = raw_rep(slot_types[dst]);
                            if (dst_raw && !src_raw) {
                                // box untagged payload into the raw slot
                                arch::Gp tmp = cc.new_gp64("r_cs_box");
                                if (slot_types[src] == ir::Ty::Bool) {
                                    arch::or_imm(cc, tmp, slot_reg[src], static_cast<int64_t>(nb.bool_tag));
                                } else {
                                    arch::Gp t2 = cc.new_gp64("r_cs_boxt");
                                    arch::mov_reg(cc, tmp, slot_reg[src]);
                                    arch::nanbox_encode_int(cc, tmp, t2);
                                }
                                arch::mov_reg(cc, slot_reg[dst], tmp);
                            } else {
                                // same representation (raw->untagged is
                                // rejected by eligibility)
                                arch::mov_reg(cc, slot_reg[dst], slot_reg[src]);
                            }
                            if (dst_raw) {
                                slot_write_through(dst);
                            }
                            break;
                        }
                        case ir::Op::IMod: {
                            RE rb = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            arch::Gp lhs = cc.new_gp64("r_imod_l");
                            arch::mov_reg(cc, lhs, reg_of(ra));
                            arch::Gp res = cc.new_gp64("r_imod_r");
                            int64_t const_d = 0;
                            if (rb.is_const && rb.cval >= 2 && rb.cval <= INT32_MAX) {
                                const_d = rb.cval;
                            } else if (in.operands.size() == 2) {
                                const ir::Inst &rhs_in = irFuncs.inst(in.operands[1]);
                                if (rhs_in.op == ir::Op::LoadGlobal) {
                                    auto it = this->global_const_ints.find(rhs_in.imm_u32);
                                    if (it != this->global_const_ints.end() && it->second >= 2 && it->second <= INT32_MAX) {
                                        const_d = it->second;
                                    }
                                }
                            }
                            if (const_d >= 2) {
                                arch::smod_const(cc, res, lhs, const_d);
                            } else if (rb.is_const && rb.cval != 0 && rb.cval != -1) {
                                arch::Gp rhs = cc.new_gp64("r_imod_c");
                                cc.mov(rhs, Imm(rb.cval));
                                arch::smod_only(cc, res, lhs, rhs);
                            } else {
                                arch::Gp rhs = cc.new_gp64("r_imod_d");
                                arch::mov_reg(cc, rhs, reg_of(rb));
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::test_zero(cc, rhs);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                arch::cmp_imm(cc, rhs, Imm(-1));
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                arch::Gp rem = cc.new_gp64("r_imod_m");
                                arch::smod_only(cc, rem, lhs, rhs);
                                arch::mov_reg(cc, res, rem);
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                // mod-by-zero must raise the proper runtime
                                // error; -1 kept off the idiv path to match
                                // the general tier.
                                RE r = escape_ex(reinterpret_cast<const void *>(jit_mod), 0, 0, 0, { &ra, &rb }, 2, true, ir::Ty::Int48);
                                arch::mov_reg(cc, res, r.reg);
                                cc.bind(done);
                            }
                            st.push_back({ res, ir::Ty::Int48 });
                            break;
                        }
                        case ir::Op::LoadIndex: {
                            RE ri = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            bool inline_ok = in.type == ir::Ty::Int48 && in.operands.size() >= 2;
                            if (inline_ok) {
                                const ir::Inst &obj = irFuncs.inst(in.operands[0]);
                                const ir::Inst &key = irFuncs.inst(in.operands[1]);
                                inline_ok = obj.op == ir::Op::LoadSlot && (int_arr_slots.count(obj.imm_u32) != 0 || in.proven_inbounds) &&
                                            key.type == ir::Ty::Int48;
                            }
                            if (!inline_ok) {
                                // guarded inline array fast path for UNPROVEN receivers
                                const ir::Ty rty = esc_result_ty(in.type);
                                const bool key_raw = ri.ty == ir::Ty::Int48;
                                if (!raw_rep(ra.ty) || !(key_raw || raw_rep(ri.ty)) || !raw_rep(rty)) {
                                    RE r = escape_ex(reinterpret_cast<const void *>(jit_get_index), 0, 0, 0, { &ra, &ri }, 2, true, rty);
                                    st.push_back(r);
                                    break;
                                }
                                const bool skip_recv_guard = in.proven_array_receiver;
                                const bool need_slow = !(skip_recv_guard && key_raw);
                                bool use_hoist = false;
                                bool use_guarded_hoist = false;
                                uint32_t li_slot = 0;
                                if (!in.operands.empty() && irFuncs.inst(in.operands[0]).op == ir::Op::LoadSlot) {
                                    li_slot = irFuncs.inst(in.operands[0]).imm_u32;
                                    auto vit = hoist_plan.valid.find((ir::BlockId)bid);
                                    if (vit != hoist_plan.valid.end() && vit->second.count(li_slot) != 0) {
                                        if (skip_recv_guard) {
                                            use_hoist = true;
                                        } else if (guarded_hoist_candidates.count(li_slot) != 0) {
                                            use_guarded_hoist = true;
                                        }
                                    }
                                }
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::Gp g = cc.new_gp64("r_ggi_val");
                                arch::Gp start = cc.new_gp64("r_ggi_start");
                                arch::Gp size = cc.new_gp64("r_ggi_size");
                                if (use_hoist) {
                                    start = hdr_base[li_slot];
                                    size = hdr_size[li_slot];
                                } else if (use_guarded_hoist) {
                                    start = hdr_base[li_slot];
                                    size = hdr_size[li_slot];
                                    arch::cmp_imm(cc, start, Imm(1));
                                    arch::jcc(cc, arch::CC::kEQ, slow);
                                } else {
                                    if (!skip_recv_guard) {
                                        arch::Gp t = cc.new_gp64("r_ggi_tag");
                                        arch::mov_reg(cc, t, ra.reg);
                                        arch::shr(cc, t, 48);
                                        arch::cmp_imm(cc, t.r32(), Imm(static_cast<int>(tag._heap)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                    }
                                    arch::Gp ptr = cc.new_gp64("r_ggi_ptr");
                                    arch::mov_reg(cc, ptr, ra.reg);
                                    arch::zero_extend_48(cc, ptr);
                                    Label check_obj = cc.new_label();
                                    const bool try_obj_fast = !skip_recv_guard && !key_raw;
                                    if (!skip_recv_guard) {
                                        arch::cmp_mem8_imm(
                                            cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                            Imm(static_cast<int>(tag._array))
                                        );
                                        arch::jcc(cc, arch::CC::kNE, try_obj_fast ? check_obj : slow);
                                    }
                                    arch::load(cc, start, arch::ptr(ptr, static_cast<int>(ArrayVecStartOff)));
                                    arch::load(cc, size, arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                                    arch::sub2(cc, size, start);
                                    arch::shr(cc, size, 3);
                                    if (try_obj_fast) {
                                        Label arr_idx_go = cc.new_label();
                                        arch::jmp(cc, arr_idx_go);
                                        cc.bind(check_obj);
                                        arch::cmp_mem8_imm(
                                            cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                            Imm(static_cast<int>(ValueTag::Object))
                                        );
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::cmp_mem8_imm(cc, arch::ptr8(ptr, static_cast<int>(ObjDictModeOff)), Imm(0));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp lmask = cc.new_gp64("r_ggi_lm");
                                        arch::load(cc, lmask, arch::ptr(ptr, static_cast<int>(ObjLazyMaskOff)));
                                        arch::test_zero(cc, lmask);
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp ktag = cc.new_gp64("r_ggi_okt");
                                        arch::mov_reg(cc, ktag, ri.reg);
                                        arch::shr(cc, ktag, 48);
                                        arch::cmp_imm(cc, ktag.r32(), Imm(static_cast<int>(tag._heap)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp kptr = cc.new_gp64("r_ggi_okp");
                                        arch::mov_reg(cc, kptr, ri.reg);
                                        arch::zero_extend_48(cc, kptr);
                                        arch::cmp_mem8_imm(
                                            cc, arch::ptr8(kptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                            Imm(static_cast<int>(tag._string))
                                        );
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp osh = cc.new_gp64("r_ggi_osh");
                                        arch::load(cc, osh, arch::ptr(ptr, static_cast<int>(ObjShapeOff)));
                                        arch::cmp_mem(cc, osh, arch::ptr(kptr, static_cast<int>(StringObjCachedShapeOff)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp oslot = cc.new_gp64("r_ggi_osl");
                                        arch::load32_zx(cc, oslot, kptr, static_cast<int>(StringObjCachedSlotOff));
                                        arch::Gp fbase = cc.new_gp64("r_ggi_fb");
                                        arch::load(cc, fbase, arch::ptr(ptr, static_cast<int>(ObjFieldsStartOff)));
                                        arch::load(cc, g, arch::ptr_indexed8(fbase, oslot));
                                        arch::jmp(cc, done);
                                        cc.bind(arr_idx_go);
                                    }
                                }
                                arch::Gp idx = cc.new_gp64("r_ggi_idx");
                                if (key_raw) {
                                    arch::mov_reg(cc, idx, reg_of(ri));
                                } else {
                                    arch::Gp kt = cc.new_gp64("r_ggi_ktag");
                                    arch::mov_reg(cc, kt, ri.reg);
                                    arch::shr(cc, kt, 32);
                                    arch::cmp_imm(cc, kt.r32(), Imm(static_cast<int32_t>(static_cast<uint32_t>(tag._int) << 16)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    cc.mov(idx.r32(), ri.reg.r32());
                                }
                                if (!need_slow) {
                                    if (st.empty()) {
                                        Label oob = cc.new_label();
                                        cc.cmp(idx, size);
                                        arch::jcc(cc, arch::CC::kUGE, oob);
                                        arch::load(cc, g, arch::ptr_indexed8(start, idx));
                                        oob_none_stubs.push_back({ oob, done, g });
                                        cc.bind(done);
                                    } else {
                                        // Avoid an unconditional `jmp done` on the hot path by
                                        // pre-loading none_tag and skipping the indexed load on OOB.
                                        cc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
                                        cc.cmp(idx, size);
                                        arch::jcc(cc, arch::CC::kUGE, done);
                                        arch::load(cc, g, arch::ptr_indexed8(start, idx));
                                        cc.bind(done);
                                    }
                                } else {
                                    Label oob = cc.new_label();
                                    // Unsigned comparison rejects both negative indices and
                                    // indices past the end, matching jit_get_index.
                                    cc.cmp(idx, size);
                                    arch::jcc(cc, arch::CC::kUGE, oob);
                                    arch::load(cc, g, arch::ptr_indexed8(start, idx));
                                    if (st.empty()) {
                                        RE stub_ra = use_hoist ? RE{ slot_reg[li_slot], slot_types[li_slot] } : ra;
                                        load_index_stubs.push_back({ slow, oob, done, g, stub_ra, ri, rty });
                                        cc.bind(done);
                                    } else {
                                        arch::jmp(cc, done);
                                        cc.bind(oob);
                                        cc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
                                        arch::jmp(cc, done);
                                        cc.bind(slow);
                                        RE r =
                                            escape_ex(reinterpret_cast<const void *>(jit_get_index), 0, 0, 0, { &ra, &ri }, 2, true, rty);
                                        arch::mov_reg(cc, g, r.reg);
                                        cc.bind(done);
                                    }
                                }
                                st.push_back({ g, rty });
                                break;
                            }
                            // Proven int-array + Int48 index.
                            const uint32_t li_slot = irFuncs.inst(in.operands[0]).imm_u32;
                            bool use_hoist = false;
                            {
                                auto vit = hoist_plan.valid.find((ir::BlockId)bid);
                                use_hoist = vit != hoist_plan.valid.end() && vit->second.count(li_slot) != 0;
                            }
                            arch::Gp start = cc.new_gp64("r_gi_start");
                            arch::Gp size = cc.new_gp64("r_gi_size");
                            if (use_hoist) {
                                start = hdr_base[li_slot];
                                size = hdr_size[li_slot];
                            } else {
                                arch::Gp ptr = cc.new_gp64("r_gi_ptr");
                                arch::mov_reg(cc, ptr, ra.reg);
                                arch::zero_extend_48(cc, ptr);
                                arch::load(cc, start, arch::ptr(ptr, static_cast<int>(ArrayVecStartOff)));
                                arch::load(cc, size, arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                                arch::sub2(cc, size, start);
                                arch::shr(cc, size, 3);
                            }
                            arch::Gp idx = cc.new_gp64("r_gi_idx");
                            arch::mov_reg(cc, idx, reg_of(ri));
                            arch::Gp g = cc.new_gp64("r_gi_val");
                            if (in.proven_inbounds) {
                                arch::load(cc, g, arch::ptr_indexed8(start, idx));
                                arch::sign_extend_48(cc, g);
                            } else {
                                Label oob = cc.new_label();
                                Label done = cc.new_label();
                                cc.cmp(idx, size);
                                arch::jcc(cc, arch::CC::kUGE, oob);
                                arch::load(cc, g, arch::ptr_indexed8(start, idx));
                                arch::sign_extend_48(cc, g);
                                arch::jmp(cc, done);
                                cc.bind(oob);
                                cc.mov(g, Imm(0));
                                cc.bind(done);
                            }
                            st.push_back({ g, ir::Ty::Int48 });
                            break;
                        }
                        case ir::Op::StoreIndex: {
                            RE rv = st.back();
                            st.pop_back();
                            RE ri = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            bool inline_ok = in.operands.size() >= 3;
                            if (inline_ok) {
                                const ir::Inst &obj = irFuncs.inst(in.operands[0]);
                                const ir::Inst &key = irFuncs.inst(in.operands[1]);
                                const ir::Inst &val = irFuncs.inst(in.operands[2]);
                                inline_ok = obj.op == ir::Op::LoadSlot && int_arr_slots.count(obj.imm_u32) != 0 &&
                                            key.type == ir::Ty::Int48 && val.type == ir::Ty::Int48;
                            }
                            if (!inline_ok) {
                                // guarded inline in-bounds store for UNPROVEN receivers
                                const bool key_raw = ri.ty == ir::Ty::Int48;
                                if (!raw_rep(ra.ty) || !(key_raw || raw_rep(ri.ty))) {
                                    RE r = escape_ex(
                                        reinterpret_cast<const void *>(jit_set_index), 0, 0, 0, { &ra, &ri, &rv }, 3, true, in.type
                                    );
                                    st.push_back(r);
                                    break;
                                }
                                const bool recv_is_int_arr = !in.operands.empty() && irFuncs.inst(in.operands[0]).op == ir::Op::LoadSlot &&
                                                             int_arr_slots.count(irFuncs.inst(in.operands[0]).imm_u32) != 0;
                                const bool skip_recv_guard = in.proven_array_receiver || recv_is_int_arr;
                                bool use_hoist = false;
                                uint32_t si_slot = 0;
                                if (skip_recv_guard && !in.operands.empty() && irFuncs.inst(in.operands[0]).op == ir::Op::LoadSlot) {
                                    si_slot = irFuncs.inst(in.operands[0]).imm_u32;
                                    auto vit = hoist_plan.valid.find((ir::BlockId)bid);
                                    use_hoist = vit != hoist_plan.valid.end() && vit->second.count(si_slot) != 0;
                                }
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::Gp start = cc.new_gp64("r_gsi_start");
                                arch::Gp size = cc.new_gp64("r_gsi_size");
                                if (use_hoist) {
                                    start = hdr_base[si_slot];
                                    size = hdr_size[si_slot];
                                } else {
                                    if (!skip_recv_guard) {
                                        arch::Gp t = cc.new_gp64("r_gsi_tag");
                                        arch::mov_reg(cc, t, ra.reg);
                                        arch::shr(cc, t, 48);
                                        arch::cmp_imm(cc, t.r32(), Imm(static_cast<int>(tag._heap)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                    }
                                    arch::Gp ptr = cc.new_gp64("r_gsi_ptr");
                                    arch::mov_reg(cc, ptr, ra.reg);
                                    arch::zero_extend_48(cc, ptr);
                                    Label check_obj = cc.new_label();
                                    const bool try_obj_fast = !skip_recv_guard && !key_raw;
                                    if (!skip_recv_guard) {
                                        arch::cmp_mem8_imm(
                                            cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                            Imm(static_cast<int>(tag._array))
                                        );
                                        arch::jcc(cc, arch::CC::kNE, try_obj_fast ? check_obj : slow);
                                    }
                                    arch::load(cc, start, arch::ptr(ptr, static_cast<int>(ArrayVecStartOff)));
                                    arch::load(cc, size, arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                                    arch::sub2(cc, size, start);
                                    arch::shr(cc, size, 3);
                                    if (try_obj_fast) {
                                        Label arr_idx_go = cc.new_label();
                                        arch::jmp(cc, arr_idx_go);
                                        cc.bind(check_obj);
                                        arch::cmp_mem8_imm(
                                            cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                            Imm(static_cast<int>(ValueTag::Object))
                                        );
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::cmp_mem8_imm(cc, arch::ptr8(ptr, static_cast<int>(ObjDictModeOff)), Imm(0));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::cmp_mem8_imm(cc, arch::ptr8(ptr, static_cast<int>(ObjFrozenOff)), Imm(0));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp lmask = cc.new_gp64("r_gsi_lm");
                                        arch::load(cc, lmask, arch::ptr(ptr, static_cast<int>(ObjLazyMaskOff)));
                                        arch::test_zero(cc, lmask);
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp ktag = cc.new_gp64("r_gsi_okt");
                                        arch::mov_reg(cc, ktag, ri.reg);
                                        arch::shr(cc, ktag, 48);
                                        arch::cmp_imm(cc, ktag.r32(), Imm(static_cast<int>(tag._heap)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp kptr = cc.new_gp64("r_gsi_okp");
                                        arch::mov_reg(cc, kptr, ri.reg);
                                        arch::zero_extend_48(cc, kptr);
                                        arch::cmp_mem8_imm(
                                            cc, arch::ptr8(kptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                            Imm(static_cast<int>(tag._string))
                                        );
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp osh = cc.new_gp64("r_gsi_osh");
                                        arch::load(cc, osh, arch::ptr(ptr, static_cast<int>(ObjShapeOff)));
                                        arch::cmp_mem(cc, osh, arch::ptr(kptr, static_cast<int>(StringObjCachedShapeOff)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::Gp oslot = cc.new_gp64("r_gsi_osl");
                                        arch::load32_zx(cc, oslot, kptr, static_cast<int>(StringObjCachedSlotOff));
                                        arch::Gp fbase = cc.new_gp64("r_gsi_fb");
                                        arch::load(cc, fbase, arch::ptr(ptr, static_cast<int>(ObjFieldsStartOff)));
                                        arch::Gp obox = box_re(rv);
                                        arch::store(cc, arch::ptr_indexed8(fbase, oslot), obox);
                                        arch::jmp(cc, done);
                                        cc.bind(arr_idx_go);
                                    }
                                }
                                arch::Gp idx = cc.new_gp64("r_gsi_idx");
                                if (key_raw) {
                                    arch::mov_reg(cc, idx, reg_of(ri));
                                    cc.cmp(idx, size);
                                    arch::jcc(cc, arch::CC::kUGE, slow);
                                } else {
                                    arch::Gp kt = cc.new_gp64("r_gsi_ktag");
                                    arch::mov_reg(cc, kt, ri.reg);
                                    arch::shr(cc, kt, 32);
                                    arch::cmp_imm(cc, kt.r32(), Imm(static_cast<int32_t>(static_cast<uint32_t>(tag._int) << 16)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    cc.mov(idx.r32(), ri.reg.r32());
                                    cc.cmp(idx, size);
                                    arch::jcc(cc, arch::CC::kUGE, slow);
                                }
                                {
                                    arch::Gp boxed = box_re(rv);
                                    arch::store(cc, arch::ptr_indexed8(start, idx), boxed);
                                }
                                if (st.empty()) {
                                    RE stub_ra = use_hoist ? RE{ slot_reg[si_slot], slot_types[si_slot] } : ra;
                                    store_index_stubs.push_back({ slow, done, stub_ra, ri, rv, in.type, use_hoist, si_slot });
                                    cc.bind(done);
                                } else {
                                    arch::jmp(cc, done);
                                    cc.bind(slow);
                                    escape_ex(reinterpret_cast<const void *>(jit_set_index), 0, 0, 0, { &ra, &ri, &rv }, 3, true, in.type);
                                    if (use_hoist) {
                                        arch::Gp rptr = cc.new_gp64("r_gsi_rptr");
                                        arch::mov_reg(cc, rptr, slot_reg[si_slot]);
                                        arch::zero_extend_48(cc, rptr);
                                        arch::load(cc, hdr_base[si_slot], arch::ptr(rptr, static_cast<int>(ArrayVecStartOff)));
                                        arch::load(cc, hdr_size[si_slot], arch::ptr(rptr, static_cast<int>(ArrayVecFinishOff)));
                                        arch::sub2(cc, hdr_size[si_slot], hdr_base[si_slot]);
                                        arch::shr(cc, hdr_size[si_slot], 3);
                                    }
                                    cc.bind(done);
                                }
                                st.push_back(rv);
                                break;
                            }
                            const uint32_t si_slot = irFuncs.inst(in.operands[0]).imm_u32;
                            bool use_hoist = false;
                            {
                                auto vit = hoist_plan.valid.find((ir::BlockId)bid);
                                use_hoist = vit != hoist_plan.valid.end() && vit->second.count(si_slot) != 0;
                            }
                            Label slow = cc.new_label();
                            Label done = cc.new_label();
                            arch::Gp start = cc.new_gp64("r_si_start");
                            arch::Gp size = cc.new_gp64("r_si_size");
                            if (use_hoist) {
                                start = hdr_base[si_slot];
                                size = hdr_size[si_slot];
                            } else {
                                arch::Gp ptr = cc.new_gp64("r_si_ptr");
                                arch::mov_reg(cc, ptr, ra.reg);
                                arch::zero_extend_48(cc, ptr);
                                arch::load(cc, start, arch::ptr(ptr, static_cast<int>(ArrayVecStartOff)));
                                arch::load(cc, size, arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                                arch::sub2(cc, size, start);
                                arch::shr(cc, size, 3);
                            }
                            arch::Gp idx = cc.new_gp64("r_si_idx");
                            arch::mov_reg(cc, idx, reg_of(ri));
                            // Single unsigned bounds check; negative indices and OOB growth go to slow.
                            cc.cmp(idx, size);
                            arch::jcc(cc, arch::CC::kUGE, slow);
                            {
                                arch::Gp boxed = box_re(rv);
                                arch::store(cc, arch::ptr_indexed8(start, idx), boxed);
                            }
                            if (st.empty()) {
                                RE stub_ra = use_hoist ? RE{ slot_reg[si_slot], slot_types[si_slot] } : ra;
                                store_index_stubs.push_back({ slow, done, stub_ra, ri, rv, in.type, use_hoist, si_slot });
                                cc.bind(done);
                            } else {
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                // OOB writes resize the array -- keep the general
                                // helper's exact semantics via escape. The
                                // helper's result equals val; the register RE
                                // already holds it, so discard the escape's copy.
                                escape_ex(reinterpret_cast<const void *>(jit_set_index), 0, 0, 0, { &ra, &ri, &rv }, 3, true, in.type);
                                if (use_hoist) {
                                    arch::Gp rptr = cc.new_gp64("r_si_rptr");
                                    arch::mov_reg(cc, rptr, slot_reg[si_slot]);
                                    arch::zero_extend_48(cc, rptr);
                                    arch::load(cc, hdr_base[si_slot], arch::ptr(rptr, static_cast<int>(ArrayVecStartOff)));
                                    arch::load(cc, hdr_size[si_slot], arch::ptr(rptr, static_cast<int>(ArrayVecFinishOff)));
                                    arch::sub2(cc, hdr_size[si_slot], hdr_base[si_slot]);
                                    arch::shr(cc, hdr_size[si_slot], 3);
                                }
                                cc.bind(done);
                            }
                            // StoreIndex's IR result is the stored value.
                            st.push_back(rv);
                            break;
                        }
                        case ir::Op::MakeArray: {
                            const uint32_t nelem = in.imm_u32;
                            if (nelem == 0 && push_method_name_idx_ != UINT32_MAX && ii + 1 < n_body) {
                                const ir::Inst &nxt = irFuncs.inst(b.insts[ii + 1]);
                                if (nxt.op == ir::Op::StoreSlot && nxt.operands.size() == 1 && nxt.operands[0] == b.insts[ii]) {
                                    const uint32_t arr_slot = nxt.imm_u32;
                                    uint32_t push_cnt = 0;
                                    for (size_t jj = ii + 2; jj < n_body; jj++) {
                                        const ir::Inst &fi = irFuncs.inst(b.insts[jj]);
                                        if (fi.op == ir::Op::CallMethod && fi.imm_u32 == push_method_name_idx_ && fi.imm_int == 1 &&
                                            fi.operands.size() == 2) {
                                            const ir::Inst &rv = irFuncs.inst(fi.operands[0]);
                                            if (rv.op == ir::Op::LoadSlot && rv.imm_u32 == arr_slot) {
                                                push_cnt++;
                                            }
                                        }
                                    }
                                    if (push_cnt > 0) {
                                        const uint32_t cap = push_cnt > 16 ? 16 : push_cnt;
                                        const ir::Ty rty = esc_result_ty(in.type);
                                        arch::Gp cap_r = cc.new_gp64("r_ma_cap");
                                        cc.mov(cap_r, Imm(static_cast<int64_t>(cap)));
                                        arch::Gp g = cc.new_gp64("r_ma_res");
                                        InvokeNode *inv = nullptr;
                                        cc.invoke(
                                            Out(inv), Imm(reinterpret_cast<uint64_t>(jit_make_array_reserved_raw)),
                                            FuncSignature::build<uint64_t, uint32_t>()
                                        );
                                        inv->set_arg(0, cap_r);
                                        inv->set_ret(0, g);
                                        Label sp_done = cc.new_label();
                                        arch::Gp trig_p = cc.new_gp64("r_ma_tp");
                                        cc.mov(
                                            trig_p, Imm(reinterpret_cast<int64_t>(GarbageCollector::instance().trigger_collection_ptr()))
                                        );
                                        arch::cmp_mem8_imm(cc, arch::ptr8(trig_p, 0), Imm(0));
                                        arch::jcc(cc, arch::CC::kEQ, sp_done);
                                        {
                                            RE gr{ g, rty };
                                            RE r = escape_ex(
                                                reinterpret_cast<const void *>(jit_safepoint_keep), 0, 0, 0, { &gr }, 1, true, rty
                                            );
                                            arch::mov_reg(cc, g, r.reg);
                                        }
                                        cc.bind(sp_done);
                                        st.push_back({ g, rty });
                                        break;
                                    }
                                }
                            }
                            std::vector<RE> elems(nelem);
                            std::vector<RE *> eptrs(nelem);
                            for (uint32_t k = 0; k < nelem; k++) {
                                elems[nelem - 1 - k] = st.back();
                                st.pop_back();
                            }
                            for (uint32_t k = 0; k < nelem; k++) {
                                eptrs[k] = &elems[k];
                            }
                            RE r = escape_ex(reinterpret_cast<const void *>(jit_make_array), 1, nelem, 0, eptrs, nelem, true, in.type);
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::ArraySpread: {
                            RE iterable = st.back();
                            st.pop_back();
                            RE target = st.back();
                            st.pop_back();
                            std::vector<RE *> operands = { &target, &iterable };
                            RE result = escape_ex(reinterpret_cast<const void *>(jit_array_spread), 0, 0, 0, operands, 2, true, in.type);
                            st.push_back(result);
                            break;
                        }
                        case ir::Op::ArrayPush: {
                            RE value = st.back();
                            st.pop_back();
                            RE target = st.back();
                            st.pop_back();
                            std::vector<RE *> operands = { &target, &value };
                            RE result = escape_ex(reinterpret_cast<const void *>(jit_array_push), 0, 0, 0, operands, 2, true, in.type);
                            st.push_back(result);
                            break;
                        }
                        case ir::Op::StrAppendSlot: {
                            RE rhs = st.back();
                            st.pop_back();
                            std::vector<RE *> operands = { &rhs };
                            RE result = escape_ex(
                                reinterpret_cast<const void *>(jit_str_append_slot), 1, in.imm_u32, 0, operands, 1, true, in.type
                            );
                            if (in.imm_u32 < slot_reg.size() && raw_rep(slot_types[in.imm_u32])) {
                                arch::Gp boxed = box_re(result);
                                cc.mov(slot_reg[in.imm_u32], boxed);
                            }
                            st.push_back(result);
                            break;
                        }
                        case ir::Op::Call: {
                            const uint32_t argc = in.imm_u32;
                            std::vector<RE> args(argc + 1);
                            std::vector<RE *> aptrs(argc + 1);
                            for (uint32_t k = 0; k < argc + 1; k++) {
                                args[argc - k] = st.back();
                                st.pop_back();
                            }
                            for (uint32_t k = 0; k < argc + 1; k++) {
                                aptrs[k] = &args[k];
                            }
                            const ir::Inst &callee = irFuncs.inst(in.operands[0]);
                            const bool direct_typeof = argc == 1 && callee.op == ir::Op::LoadGlobal && callee.imm_u32 == typeof_name_idx_;
                            const bool direct_to_number =
                                argc == 1 && callee.op == ir::Op::LoadGlobal && callee.imm_u32 == js_to_number_name_idx_;
                            const void *helper = direct_to_number ? reinterpret_cast<const void *>(jit_call_js_to_number) : nullptr;
                            const int kind = direct_typeof ? 4 : helper ? 0 : 3;
                            const DirectCallee dc = (kind == 3) ? resolve_direct_callee(ctx, in, argc) : DirectCallee{};
                            const ir::Ty rty = esc_result_ty(in.type);
                            if (dc.ok && !dc.captures_raw && argc >= 1 && argc <= 2 && raw_rep(args[0].ty) &&
                                (raw_rep(rty) || rty == ir::Ty::Int48) &&
                                can_inline_leaf_fn(chunk, dc.fidx, argc, this->global_const_ints)) {
                                bool arg_types_ok = true;
                                for (uint32_t k = 1; k <= argc; k++) {
                                    if (args[k].ty != ir::Ty::Int48 && !raw_rep(args[k].ty)) {
                                        arg_types_ok = false;
                                        break;
                                    }
                                }
                                if (arg_types_ok) {
                                    Label slow = cc.new_label();
                                    Label done = cc.new_label();
                                    arch::Gp res = cc.new_gp64("r_ic_res");
                                    arch::Gp exp = cc.new_gp64("r_ic_exp");
                                    cc.mov(exp, Imm(static_cast<int64_t>(dc.expected_raw)));
                                    cc.cmp(args[0].reg, exp);
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp pregs[2];
                                    for (uint32_t k = 0; k < argc; k++) {
                                        RE &ae = args[k + 1];
                                        if (ae.ty == ir::Ty::Int48) {
                                            pregs[k] = reg_of(ae);
                                        } else {
                                            arch::Gp atag = cc.new_gp64("r_ic_atag");
                                            arch::mov_reg(cc, atag, ae.reg);
                                            arch::shr(cc, atag, 48);
                                            arch::cmp_imm(cc, atag.r32(), Imm(static_cast<int>(tag._int)));
                                            arch::jcc(cc, arch::CC::kNE, slow);
                                            arch::Gp aval = cc.new_gp64("r_ic_aval");
                                            arch::mov_reg(cc, aval, ae.reg);
                                            arch::sign_extend_48(cc, aval);
                                            pregs[k] = aval;
                                        }
                                    }
                                    (void)emit_leaf_fn_body(
                                        cc, chunk, dc.fidx, this->global_const_ints, pregs, argc, slow, res, rty != ir::Ty::Int48
                                    );
                                    if (st.empty()) {
                                        inline_call_stubs.push_back({ slow, done, res, argc, static_cast<uint32_t>(in.imm_int),
                                                                      std::move(args), in.type, callee_kind_hint(ctx, in), dc });
                                        cc.bind(done);
                                    } else {
                                        arch::jmp(cc, done);
                                        cc.bind(slow);
                                        RE r = escape_ex(
                                            helper, kind, argc, static_cast<uint32_t>(in.imm_int), aptrs, argc + 1, true, in.type,
                                            callee_kind_hint(ctx, in), &dc
                                        );
                                        arch::mov_reg(cc, res, r.reg);
                                        cc.bind(done);
                                    }
                                    st.push_back({ res, rty });
                                    break;
                                }
                            }
                            RE r = escape_ex(
                                helper, kind, argc, static_cast<uint32_t>(in.imm_int), aptrs, argc + 1, true, in.type,
                                callee_kind_hint(ctx, in), dc.ok ? &dc : nullptr
                            );
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::CallSpread: {
                            RE args = st.back();
                            st.pop_back();
                            RE callee = st.back();
                            st.pop_back();
                            std::vector<RE *> operands = { &callee, &args };
                            RE result =
                                escape_ex(reinterpret_cast<const void *>(jit_call_spread), 1, in.imm_u32, 0, operands, 2, true, in.type);
                            st.push_back(result);
                            break;
                        }
                        case ir::Op::CallMethod: {
                            const uint32_t method_idx = in.imm_u32;
                            const uint32_t argc = static_cast<uint32_t>(in.imm_int);
                            // Inline arr.length() on boxed ArrayObj receivers.
                            if (method_idx < chunk.strings.size() && chunk.strings[method_idx] == "length" && argc == 0 &&
                                in.operands.size() == 1 && raw_rep(irFuncs.inst(in.operands[0]).type)) {
                                RE rrecv = st.back();
                                st.pop_back();
                                const ir::Ty rty = esc_result_ty(in.type);
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::Gp g = cc.new_gp64("r_len_res");
                                arch::Gp ltag = cc.new_gp64("r_len_tag");
                                arch::mov_reg(cc, ltag, rrecv.reg);
                                arch::shr(cc, ltag, 48);
                                arch::cmp_imm(cc, ltag.r32(), Imm(static_cast<int>(tag._heap)));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::Gp ptr = cc.new_gp64("r_len_ptr");
                                arch::mov_reg(cc, ptr, rrecv.reg);
                                arch::zero_extend_48(cc, ptr);
                                Label check_str = cc.new_label();
                                arch::cmp_mem8_imm(
                                    cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                    Imm(static_cast<int>(tag._array))
                                );
                                arch::jcc(cc, arch::CC::kNE, check_str);
                                arch::Gp astart = cc.new_gp64("r_len_st");
                                arch::load(cc, g, arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                                arch::load(cc, astart, arch::ptr(ptr, static_cast<int>(ArrayVecStartOff)));
                                arch::sub2(cc, g, astart);
                                arch::shr(cc, g, 3);
                                // If this receiver is a guarded-hoist slot materialized at block exit
                                // and not overwritten later in the block, populate its hoisted header now
                                // to avoid a redundant type check and header load at block exit.
                                uint32_t fused_hoist_slot = UINT32_MAX;
                                {
                                    auto mit = hoist_plan.materialize.find((ir::BlockId)bid);
                                    if (mit != hoist_plan.materialize.end()) {
                                        uint32_t cand_s = UINT32_MAX;
                                        const ir::Inst &recv_in = irFuncs.inst(in.operands[0]);
                                        if (recv_in.op == ir::Op::LoadSlot) {
                                            cand_s = recv_in.imm_u32;
                                        } else if (ii > 0) {
                                            const ir::Inst &prev_in = irFuncs.inst(b.insts[ii - 1]);
                                            if (prev_in.op == ir::Op::StoreSlot && prev_in.operands.size() == 1 &&
                                                prev_in.operands[0] == in.operands[0]) {
                                                cand_s = prev_in.imm_u32;
                                            }
                                        }
                                        if (cand_s != UINT32_MAX && guarded_hoist_candidates.count(cand_s) != 0 &&
                                            std::find(mit->second.begin(), mit->second.end(), cand_s) != mit->second.end()) {
                                            bool overwritten = false;
                                            for (size_t jj = ii + 1; jj < n_body; jj++) {
                                                const ir::Inst &fi = irFuncs.inst(b.insts[jj]);
                                                if ((fi.op == ir::Op::StoreSlot || fi.op == ir::Op::StoreImmSlot ||
                                                     fi.op == ir::Op::StoreBImmSlot || fi.op == ir::Op::StoreNSlot ||
                                                     fi.op == ir::Op::StoreCSlot || fi.op == ir::Op::CopySlot) &&
                                                    fi.imm_u32 == cand_s) {
                                                    overwritten = true;
                                                    break;
                                                }
                                            }
                                            if (!overwritten) {
                                                fused_hoist_slot = cand_s;
                                                arch::mov_reg(cc, hdr_base[cand_s], astart);
                                                arch::mov_reg(cc, hdr_size[cand_s], g);
                                                hoisted_in_block.insert(cand_s);
                                            }
                                        }
                                    }
                                }
                                if (rty != ir::Ty::Int48) {
                                    arch::Gp itag = cc.new_gp64("r_len_it");
                                    arch::nanbox_encode_int(cc, g, itag);
                                }
                                if (st.empty()) {
                                    length_stubs.push_back({ check_str, slow, done, g, ptr, rrecv, rty, fused_hoist_slot });
                                    cc.bind(done);
                                } else {
                                    arch::jmp(cc, done);
                                    cc.bind(check_str);
                                    arch::cmp_mem8_imm(
                                        cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                        Imm(static_cast<int>(tag._string))
                                    );
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    if (fused_hoist_slot != UINT32_MAX) {
                                        cc.mov(hdr_base[fused_hoist_slot], Imm(1));
                                    }
                                    arch::load(cc, g, arch::ptr(ptr, static_cast<int>(StringObjLenOff)));
                                    if (rty != ir::Ty::Int48) {
                                        arch::Gp itag = cc.new_gp64("r_slen_it");
                                        arch::nanbox_encode_int(cc, g, itag);
                                    }
                                    arch::jmp(cc, done);
                                    cc.bind(slow);
                                    if (fused_hoist_slot != UINT32_MAX) {
                                        cc.mov(hdr_base[fused_hoist_slot], Imm(1));
                                    }
                                    RE r = escape_ex(reinterpret_cast<const void *>(jit_method_length), 0, 0, 0, { &rrecv }, 1, true, rty);
                                    arch::mov_reg(cc, g, r.reg);
                                    cc.bind(done);
                                }
                                st.push_back({ g, rty });
                                break;
                            }
                            // Inline Result Ok.unwrap() fast path: returns lazy_payload directly
                            // without spilling or calling jit_call_method.
                            if (method_idx < chunk.strings.size() && chunk.strings[method_idx] == "unwrap" && argc == 0 &&
                                in.operands.size() == 1 && raw_rep(irFuncs.inst(in.operands[0]).type)) {
                                RE rrecv = st.back();
                                st.pop_back();
                                const ir::Ty rty = esc_result_ty(in.type);
                                if (raw_rep(rty)) {
                                    Label slow = cc.new_label();
                                    Label done = cc.new_label();
                                    arch::Gp g = cc.new_gp64("r_unw_res");
                                    arch::Gp utag = cc.new_gp64("r_unw_tag");
                                    arch::mov_reg(cc, utag, rrecv.reg);
                                    arch::shr(cc, utag, 48);
                                    arch::cmp_imm(cc, utag.r32(), Imm(static_cast<int>(tag._heap)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp ptr = cc.new_gp64("r_unw_ptr");
                                    arch::mov_reg(cc, ptr, rrecv.reg);
                                    arch::zero_extend_48(cc, ptr);
                                    arch::cmp_mem8_imm(
                                        cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                        Imm(static_cast<int>(ValueTag::Object))
                                    );
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::cmp_mem8_imm(cc, arch::ptr8(ptr, static_cast<int>(ObjDictModeOff)), Imm(0));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp ex = cc.new_gp64("r_unw_ex");
                                    arch::load(cc, ex, arch::ptr(ptr, static_cast<int>(ObjExtrasOff)));
                                    arch::test_zero(cc, ex);
                                    arch::jcc(cc, arch::CC::kEQ, slow);
                                    arch::Gp inv = cc.new_gp64("r_unw_inv");
                                    arch::load(cc, inv, arch::ptr(ex, static_cast<int>(ObjExtrasLazyInvOff)));
                                    arch::Gp exp_inv = cc.new_gp64("r_unw_einv");
                                    cc.mov(exp_inv, Imm(reinterpret_cast<int64_t>(ScriptRuntime::jit_result_method_invoker())));
                                    cc.cmp(inv, exp_inv);
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp ctx_p = cc.new_gp64("r_unw_ctx");
                                    arch::load(cc, ctx_p, arch::ptr(ex, static_cast<int>(ObjExtrasLazyCtxOff)));
                                    arch::Gp umask = cc.new_gp64("r_unw_um");
                                    arch::load(cc, umask, arch::ptr(ctx_p, 0));
                                    arch::Gp lmask = cc.new_gp64("r_unw_lm");
                                    arch::load(cc, lmask, arch::ptr(ptr, static_cast<int>(ObjLazyMaskOff)));
                                    arch::test(cc, lmask, umask);
                                    arch::jcc(cc, arch::CC::kEQ, slow);
                                    arch::load(cc, g, arch::ptr(ex, static_cast<int>(ObjExtrasLazyPayloadOff)));
                                    arch::jmp(cc, done);
                                    cc.bind(slow);
                                    RE r = escape_ex(
                                        reinterpret_cast<const void *>(jit_call_method), 2, method_idx, 0, { &rrecv }, 1, true, rty
                                    );
                                    arch::mov_reg(cc, g, r.reg);
                                    cc.bind(done);
                                    st.push_back({ g, rty });
                                    break;
                                }
                                st.push_back(rrecv);
                            }
                            // Direct dispatch for has_key(k) (handles both ObjectObj and Delegate).
                            if (method_idx < chunk.strings.size() && chunk.strings[method_idx] == "has_key" && argc == 1 &&
                                in.operands.size() == 2) {
                                RE rkey = st.back();
                                st.pop_back();
                                RE rrecv = st.back();
                                st.pop_back();
                                const ir::Ty rty = esc_result_ty(in.type);
                                if (raw_rep(rrecv.ty) && raw_rep(rkey.ty)) {
                                    Label slow = cc.new_label();
                                    Label done = cc.new_label();
                                    arch::Gp g = cc.new_gp64("r_hk_res");
                                    arch::Gp rtag = cc.new_gp64("r_hk_rt");
                                    arch::mov_reg(cc, rtag, rrecv.reg);
                                    arch::shr(cc, rtag, 48);
                                    arch::cmp_imm(cc, rtag.r32(), Imm(static_cast<int>(tag._heap)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp rptr = cc.new_gp64("r_hk_rp");
                                    arch::mov_reg(cc, rptr, rrecv.reg);
                                    arch::zero_extend_48(cc, rptr);
                                    arch::cmp_mem8_imm(
                                        cc, arch::ptr8(rptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                        Imm(static_cast<int>(ValueTag::Object))
                                    );
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::cmp_mem8_imm(cc, arch::ptr8(rptr, static_cast<int>(ObjDictModeOff)), Imm(0));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp ktag = cc.new_gp64("r_hk_kt");
                                    arch::mov_reg(cc, ktag, rkey.reg);
                                    arch::shr(cc, ktag, 48);
                                    arch::cmp_imm(cc, ktag.r32(), Imm(static_cast<int>(tag._heap)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp kptr = cc.new_gp64("r_hk_kp");
                                    arch::mov_reg(cc, kptr, rkey.reg);
                                    arch::zero_extend_48(cc, kptr);
                                    arch::cmp_mem8_imm(
                                        cc, arch::ptr8(kptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                        Imm(static_cast<int>(tag._string))
                                    );
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp osh = cc.new_gp64("r_hk_osh");
                                    arch::load(cc, osh, arch::ptr(rptr, static_cast<int>(ObjShapeOff)));
                                    arch::cmp_mem(cc, osh, arch::ptr(kptr, static_cast<int>(StringObjCachedShapeOff)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    cc.mov(g, Imm(rty == ir::Ty::Bool ? 1 : static_cast<int64_t>(nb.bool_tag | 1ULL)));
                                    arch::jmp(cc, done);
                                    cc.bind(slow);
                                    RE r = escape_ex(
                                        reinterpret_cast<const void *>(jit_method_has_key), 0, 0, 0, { &rrecv, &rkey }, 2, true, rty
                                    );
                                    arch::mov_reg(cc, g, r.reg);
                                    cc.bind(done);
                                    st.push_back({ g, rty });
                                    break;
                                }
                                RE r =
                                    escape_ex(reinterpret_cast<const void *>(jit_method_has_key), 0, 0, 0, { &rrecv, &rkey }, 2, true, rty);
                                st.push_back(r);
                                break;
                            }
                            // Inline arr.push(<raw int/bool>)
                            bool inline_push = method_idx < chunk.strings.size() && chunk.strings[method_idx] == "push" && argc == 1 &&
                                               in.operands.size() >= 2;
                            if (inline_push) {
                                const ir::Inst &recv = irFuncs.inst(in.operands[0]);
                                const ir::Inst &arg = irFuncs.inst(in.operands[1]);
                                inline_push = raw_rep(recv.type) && raw_rep(in.type) && // result RE holds raw none bits
                                              (arg.type == ir::Ty::Int48 || arg.type == ir::Ty::Bool || arg.type == ir::Ty::Float ||
                                               arg.type == ir::Ty::None || raw_rep(arg.type));
                            }
                            if (inline_push) {
                                RE rarg = st.back();
                                st.pop_back();
                                RE rrecv = st.back();
                                st.pop_back();
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::Gp g = cc.new_gp64("r_push_res");
                                arch::Gp ptr = cc.new_gp64("r_push_ptr");
                                arch::Gp push_tag = cc.new_gp64("r_push_tag");
                                arch::mov_reg(cc, push_tag, rrecv.reg);
                                arch::shr(cc, push_tag, 48);
                                arch::cmp_imm(cc, push_tag.r32(), Imm(static_cast<int>(tag._heap)));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::mov_reg(cc, ptr, rrecv.reg);
                                arch::zero_extend_48(cc, ptr);
                                arch::cmp_mem8_imm(
                                    cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                    Imm(static_cast<int>(tag._array))
                                );
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::Gp afin = cc.new_gp64("r_push_fin");
                                arch::Gp acap = cc.new_gp64("r_push_cap");
                                arch::load(cc, afin, arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                                arch::load(cc, acap, arch::ptr(ptr, static_cast<int>(ArrayVecCapacityOff)));
                                cc.cmp(afin, acap);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                {
                                    arch::Gp boxed = box_re(rarg);
                                    arch::store(cc, arch::ptr(afin, 0), boxed);
                                    arch::add_imm(cc, afin, static_cast<int>(ValSize));
                                    arch::store(cc, arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)), afin);
                                }
                                cc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                {
                                    RE r = escape_ex(
                                        reinterpret_cast<const void *>(jit_array_push_val), 1, method_idx, 0, { &rrecv, &rarg }, argc + 1,
                                        true, in.type
                                    );
                                    arch::mov_reg(cc, g, r.reg);
                                }
                                cc.bind(done);
                                st.push_back({ g, in.type });
                                break;
                            }
                            if (method_idx < chunk.strings.size() && chunk.strings[method_idx] == "char_code_at" && argc == 1 &&
                                in.operands.size() == 2) {
                                RE rarg = st.back();
                                st.pop_back();
                                RE rrecv = st.back();
                                st.pop_back();
                                const ir::Ty rty = esc_result_ty(in.type);
                                if (raw_rep(irFuncs.inst(in.operands[0]).type)) {
                                    Label slow = cc.new_label();
                                    Label done = cc.new_label();
                                    arch::Gp g = cc.new_gp64("r_cca_res");
                                    arch::Gp rtag = cc.new_gp64("r_cca_tag");
                                    arch::mov_reg(cc, rtag, rrecv.reg);
                                    arch::shr(cc, rtag, 48);
                                    arch::cmp_imm(cc, rtag.r32(), Imm(static_cast<int>(tag._heap)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp ptr = cc.new_gp64("r_cca_ptr");
                                    arch::mov_reg(cc, ptr, rrecv.reg);
                                    arch::zero_extend_48(cc, ptr);
                                    arch::cmp_mem8_imm(
                                        cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                        Imm(static_cast<int>(tag._string))
                                    );
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp idx = cc.new_gp64("r_cca_idx");
                                    if (rarg.ty == ir::Ty::Int48) {
                                        if (rarg.is_const) {
                                            cc.mov(idx, Imm(rarg.cval));
                                        } else {
                                            arch::mov_reg(cc, idx, rarg.reg);
                                        }
                                    } else {
                                        arch::Gp atag = cc.new_gp64("r_cca_atag");
                                        arch::mov_reg(cc, atag, rarg.reg);
                                        arch::shr(cc, atag, 48);
                                        arch::cmp_imm(cc, atag.r32(), Imm(static_cast<int>(tag._int)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::mov_reg(cc, idx, rarg.reg);
                                        arch::sign_extend_48(cc, idx);
                                    }
                                    arch::Gp slen = cc.new_gp64("r_cca_len");
                                    arch::load(cc, slen, arch::ptr(ptr, static_cast<int>(StringObjLenOff)));
                                    cc.cmp(idx, slen);
                                    arch::jcc(cc, arch::CC::kUGE, slow);
                                    arch::Gp sdata = cc.new_gp64("r_cca_data");
                                    arch::load(cc, sdata, arch::ptr(ptr, static_cast<int>(StringObjDataOff)));
                                    arch::add2(cc, sdata, idx);
                                    arch::load8_zx(cc, g, arch::ptr8(sdata, 0));
                                    if (rty != ir::Ty::Int48) {
                                        arch::Gp itag = cc.new_gp64("r_cca_it");
                                        arch::nanbox_encode_int(cc, g, itag);
                                    }
                                    arch::jmp(cc, done);
                                    cc.bind(slow);
                                    RE r = escape_ex(
                                        reinterpret_cast<const void *>(jit_method_char_code_at), 0, 0, 0, { &rrecv, &rarg }, 2, true, rty
                                    );
                                    arch::mov_reg(cc, g, r.reg);
                                    cc.bind(done);
                                    st.push_back({ g, rty });
                                    break;
                                }
                                RE r = escape_ex(
                                    reinterpret_cast<const void *>(jit_method_char_code_at), 0, 0, 0, { &rrecv, &rarg }, 2, true, rty
                                );
                                st.push_back(r);
                                break;
                            }
                            if (argc == 0 && in.operands.size() == 1 && raw_rep(irFuncs.inst(in.operands[0]).type)) {
                                const int64_t cm_off = static_cast<int64_t>(method_idx) * static_cast<int64_t>(sizeof(VM::ClassMethodIC));
                                if (cm_off >= 0 && cm_off + static_cast<int64_t>(sizeof(VM::ClassMethodIC)) <= INT32_MAX) {
                                    RE rrecv = st.back();
                                    st.pop_back();
                                    const ir::Ty rty = esc_result_ty(in.type);
                                    Label slow = cc.new_label();
                                    Label done = cc.new_label();
                                    Label hit0 = cc.new_label();
                                    Label do_call = cc.new_label();
                                    arch::Gp res = cc.new_gp64("r_cm_res");
                                    arch::Gp ctag = cc.new_gp64("r_cm_tag");
                                    arch::mov_reg(cc, ctag, rrecv.reg);
                                    arch::shr(cc, ctag, 48);
                                    arch::cmp_imm(cc, ctag.r32(), Imm(static_cast<int>(tag._heap)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp inst = cc.new_gp64("r_cm_inst");
                                    arch::mov_reg(cc, inst, rrecv.reg);
                                    arch::zero_extend_48(cc, inst);
                                    arch::cmp_mem8_imm(
                                        cc, arch::ptr8(inst, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                        Imm(static_cast<int>(ValueTag::ClassInstance))
                                    );
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp lay = cc.new_gp64("r_cm_lay");
                                    arch::load(cc, lay, arch::ptr(inst, static_cast<int>(ClassInstanceLayoutOff)));
                                    // Polymorphic leaf-method inlining: when the VM's ClassMethodIC already
                                    // observed 1 or 2 public leaf methods, inline their bodies directly to
                                    // eliminate the indirect call and all caller-saved register spills.
                                    const ClassLayout *inl_lay0 = nullptr;
                                    uint32_t inl_fn0 = UINT32_MAX;
                                    const ClassLayout *inl_lay1 = nullptr;
                                    uint32_t inl_fn1 = UINT32_MAX;
                                    if (compile_vm_ && method_idx < compile_vm_->class_method_ic.size() && raw_rep(rty)) {
                                        const auto &ic = compile_vm_->class_method_ic[method_idx];
                                        if (ic.layout0 && !ic.priv0 && can_inline_leaf_method(chunk, ic.func_idx0, ic.layout0)) {
                                            if (!ic.layout1) {
                                                inl_lay0 = ic.layout0;
                                                inl_fn0 = ic.func_idx0;
                                            } else if (!ic.priv1 && can_inline_leaf_method(chunk, ic.func_idx1, ic.layout1)) {
                                                inl_lay0 = ic.layout0;
                                                inl_fn0 = ic.func_idx0;
                                                inl_lay1 = ic.layout1;
                                                inl_fn1 = ic.func_idx1;
                                            }
                                        }
                                    }
                                    if (inl_lay0) {
                                        arch::Gp klay0 = cc.new_gp64("r_cm_kl0");
                                        cc.mov(klay0, Imm(reinterpret_cast<int64_t>(inl_lay0)));
                                        cc.cmp(lay, klay0);
                                        if (inl_lay1) {
                                            arch::jcc(cc, arch::CC::kEQ, hit0);
                                            arch::Gp klay1 = cc.new_gp64("r_cm_kl1");
                                            cc.mov(klay1, Imm(reinterpret_cast<int64_t>(inl_lay1)));
                                            cc.cmp(lay, klay1);
                                            arch::jcc(cc, arch::CC::kNE, slow);
                                            (void)emit_leaf_method_body(
                                                cc, chunk, inl_fn1, inl_lay1, this->global_const_ints, vm_reg, inst, slow, res
                                            );
                                            arch::jmp(cc, done);
                                            cc.bind(hit0);
                                            (void)emit_leaf_method_body(
                                                cc, chunk, inl_fn0, inl_lay0, this->global_const_ints, vm_reg, inst, slow, res
                                            );
                                        } else {
                                            arch::jcc(cc, arch::CC::kNE, slow);
                                            (void)emit_leaf_method_body(
                                                cc, chunk, inl_fn0, inl_lay0, this->global_const_ints, vm_reg, inst, slow, res
                                            );
                                        }
                                    } else {
                                        arch::Gp leaf = cc.new_gp64("r_cm_leaf");
                                        arch::cmp_mem(
                                            cc, lay,
                                            arch::ptr(cm_ic_reg, static_cast<int>(cm_off + NARI_JIT_OFF(VM::ClassMethodIC, layout0)))
                                        );
                                        arch::jcc(cc, arch::CC::kEQ, hit0);
                                        arch::cmp_mem(
                                            cc, lay,
                                            arch::ptr(cm_ic_reg, static_cast<int>(cm_off + NARI_JIT_OFF(VM::ClassMethodIC, layout1)))
                                        );
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::load(
                                            cc, leaf,
                                            arch::ptr(cm_ic_reg, static_cast<int>(cm_off + NARI_JIT_OFF(VM::ClassMethodIC, leaf1)))
                                        );
                                        arch::jmp(cc, do_call);
                                        cc.bind(hit0);
                                        arch::load(
                                            cc, leaf,
                                            arch::ptr(cm_ic_reg, static_cast<int>(cm_off + NARI_JIT_OFF(VM::ClassMethodIC, leaf0)))
                                        );
                                        cc.bind(do_call);
                                        {
                                            InvokeNode *inv;
                                            (void)vm_arg0(ctx);
                                            cc.invoke(Out(inv), leaf, FuncSignature::build<uint64_t, void *, void *>());
                                            inv->set_arg(0, vm_arg_scratch);
                                            inv->set_arg(1, inst);
                                            inv->set_ret(0, res);
                                        }
                                        arch::cmp_imm(cc, res, Imm(-1));
                                        arch::jcc(cc, arch::CC::kEQ, slow);
                                    }
                                    if (st.empty()) {
                                        // Emit slow path out-of-line so the hot call loop has no jmp-over-slow.
                                        call_method_stubs.push_back({ slow, done, method_idx, rrecv, res, rty });
                                        cc.bind(done);
                                    } else {
                                        arch::jmp(cc, done);
                                        cc.bind(slow);
                                        {
                                            RE r = escape_ex(
                                                reinterpret_cast<const void *>(jit_call_method), 2, method_idx, argc, { &rrecv }, 1, true,
                                                rty
                                            );
                                            arch::mov_reg(cc, res, r.reg);
                                        }
                                        cc.bind(done);
                                    }
                                    st.push_back({ res, rty });
                                    break;
                                }
                            }
                            std::vector<RE> args(argc + 1);
                            std::vector<RE *> aptrs(argc + 1);
                            for (uint32_t k = 0; k < argc + 1; k++) {
                                args[argc - k] = st.back();
                                st.pop_back();
                            }
                            for (uint32_t k = 0; k < argc + 1; k++) {
                                aptrs[k] = &args[k];
                            }
                            RE r = escape_ex(
                                reinterpret_cast<const void *>(jit_call_method), 2, method_idx, argc, aptrs, argc + 1, true, in.type
                            );
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::LoadGlobal: {
                            // Inline indexed global-cache read (mirrors the
                            // general path's emit_ir_load_global); cache miss
                            // escapes to jit_load_global.
                            const uint32_t name_idx = in.imm_u32;
                            if (in.type == ir::Ty::Int48) {
                                auto cit = this->global_const_ints.find(name_idx);
                                if (cit != this->global_const_ints.end()) {
                                    RE e;
                                    e.ty = ir::Ty::Int48;
                                    e.is_const = true;
                                    e.cval = cit->second;
                                    st.push_back(e);
                                    break;
                                }
                            }
                            Label slow = cc.new_label();
                            Label done = cc.new_label();
                            arch::Gp g = cc.new_gp64("r_lg_val");
                            arch::Gp vaddr = cc.new_gp64("r_lg_vaddr");
                            arch::Gp vfin = cc.new_gp64("r_lg_vfin");
                            arch::load(cc, vaddr, arch::ptr(vm_reg, static_cast<int>(VMGlobalCacheValidStartOff)));
                            arch::load(cc, vfin, arch::ptr(vm_reg, static_cast<int>(VMGlobalCacheValidFinishOff)));
                            arch::add_imm(cc, vaddr, static_cast<int64_t>(name_idx));
                            cc.cmp(vaddr, vfin);
                            arch::jcc(cc, arch::CC::kUGE, slow);
                            arch::Gp valid = cc.new_gp64("r_lg_valid");
                            arch::load8_zx(cc, valid, arch::ptr8(vaddr, 0));
                            arch::test_zero(cc, valid);
                            arch::jcc(cc, arch::CC::kEQ, slow);
                            {
                                arch::Gp cstart = cc.new_gp64("r_lg_cstart");
                                arch::load(cc, cstart, arch::ptr(vm_reg, static_cast<int>(VMGlobalCacheStartOff)));
                                const int64_t cache_off = static_cast<int64_t>(name_idx) * static_cast<int64_t>(ValSize);
                                if (cache_off >= INT32_MIN && cache_off <= INT32_MAX) {
                                    arch::load(cc, g, arch::ptr(cstart, static_cast<int>(cache_off)));
                                } else {
                                    arch::add_imm(cc, cstart, cache_off);
                                    arch::load(cc, g, arch::ptr(cstart, 0));
                                }
                                if (in.type == ir::Ty::Int48) {
                                    arch::sign_extend_48(cc, g);
                                } else if (in.type == ir::Ty::Bool) {
                                    arch::and_imm(cc, g, g, 1);
                                }
                            }
                            arch::jmp(cc, done);
                            cc.bind(slow);
                            {
                                RE r = escape_ex(reinterpret_cast<const void *>(jit_load_global), 1, name_idx, 0, {}, 0, true, in.type);
                                arch::mov_reg(cc, g, r.reg);
                            }
                            cc.bind(done);
                            st.push_back({ g, in.type });
                            break;
                        }
                        case ir::Op::LoadThis: {
                            const ir::Ty rty = esc_result_ty(in.type);
                            if (!this_checked_in_block) {
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::test_zero(cc, this_lay_reg);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                {
                                    arch::Gp none_val = cc.new_gp64("r_lt_none");
                                    cc.mov(none_val, Imm(static_cast<uint64_t>(Value::none().raw_bits())));
                                    cc.cmp(this_val_reg, none_val);
                                    arch::jcc(cc, arch::CC::kNE, done);
                                    escape_ex(reinterpret_cast<const void *>(jit_load_this), 0, 0, 0, {}, 0, true, rty);
                                }
                                cc.bind(done);
                                this_checked_in_block = true;
                            }
                            RE out;
                            out.reg = this_val_reg;
                            out.ty = rty;
                            out.is_this = true;
                            st.push_back(out);
                            break;
                        }
                        case ir::Op::LoadProperty: {
                            const uint32_t name_idx = in.imm_u32;
                            RE robj = st.back();
                            st.pop_back();
                            const ir::Ty rty = esc_result_ty(in.type);
                            if (in.operands.size() == 1 && irFuncs.inst(in.operands[0]).op == ir::Op::LoadSlot) {
                                const uint32_t src_slot = irFuncs.inst(in.operands[0]).imm_u32;
                                auto sit = scalar_obj_slots.find(src_slot);
                                if (sit != scalar_obj_slots.end()) {
                                    auto fit = sit->second.fid_to_field_idx.find(intern_field(chunk.strings[name_idx]));
                                    auto rit = scalar_obj_fields.find(src_slot);
                                    if (fit != sit->second.fid_to_field_idx.end() && rit != scalar_obj_fields.end()) {
                                        st.push_back({ rit->second[fit->second], rty });
                                        break;
                                    }
                                }
                            }
                            Label slow = cc.new_label();
                            Label done = cc.new_label();
                            arch::Gp g = cc.new_gp64("r_lp_res");
                            const int64_t ic_off = static_cast<int64_t>(name_idx) * static_cast<int64_t>(sizeof(VM::ClassPropIC));
                            if (robj.is_this && ic_off >= 0 && ic_off + static_cast<int64_t>(sizeof(VM::ClassPropIC)) <= INT32_MAX) {
                                auto it = this_slot_cache.find(name_idx);
                                if (it != this_slot_cache.end()) {
                                    arch::Gp cslot = it->second;
                                    arch::cmp_imm(cc, cslot, Imm(0));
                                    arch::jcc(cc, arch::CC::kLT, slow);
                                    arch::load(cc, g, arch::ptr_indexed8(this_fb_reg, cslot));
                                    arch::jmp(cc, done);
                                    cc.bind(slow);
                                    {
                                        RE r = escape_ex(
                                            reinterpret_cast<const void *>(jit_get_property), 1, name_idx, 0, { &robj }, 1, true, rty
                                        );
                                        arch::mov_reg(cc, g, r.reg);
                                    }
                                    cc.bind(done);
                                    st.push_back({ g, rty });
                                    break;
                                }
                                arch::Gp cslot = cc.new_gp64("r_lp_slot");
                                arch::test_zero(cc, this_lay_reg);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                Label hit0 = cc.new_label();
                                Label do_load = cc.new_label();
                                arch::cmp_mem(
                                    cc, this_lay_reg,
                                    arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout0)))
                                );
                                arch::jcc(cc, arch::CC::kEQ, hit0);
                                arch::cmp_mem(
                                    cc, this_lay_reg,
                                    arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout1)))
                                );
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot1)))
                                );
                                arch::jmp(cc, do_load);
                                cc.bind(hit0);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot0)))
                                );
                                cc.bind(do_load);
                                arch::load(cc, g, arch::ptr_indexed8(this_fb_reg, cslot));
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                {
                                    cc.mov(cslot, Imm(-1));
                                    RE r = escape_ex(
                                        reinterpret_cast<const void *>(jit_get_property), 1, name_idx, 0, { &robj }, 1, true, rty
                                    );
                                    arch::mov_reg(cc, g, r.reg);
                                }
                                cc.bind(done);
                                this_slot_cache.emplace(name_idx, cslot);
                                st.push_back({ g, rty });
                                break;
                            }
                            if (raw_rep(robj.ty) && ic_off >= 0 && ic_off + static_cast<int64_t>(sizeof(VM::ClassPropIC)) <= INT32_MAX) {
                                arch::Gp otag = cc.new_gp64("r_lp_tag");
                                arch::mov_reg(cc, otag, robj.reg);
                                arch::shr(cc, otag, 48);
                                arch::cmp_imm(cc, otag.r32(), Imm(static_cast<int>(tag._heap)));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::Gp optr = cc.new_gp64("r_lp_ptr");
                                arch::mov_reg(cc, optr, robj.reg);
                                arch::zero_extend_48(cc, optr);
                                Label class_check = cc.new_label();
                                arch::cmp_mem8_imm(
                                    cc, arch::ptr8(optr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                    Imm(static_cast<int>(ValueTag::Object))
                                );
                                arch::jcc(cc, arch::CC::kNE, class_check);
                                // Object 2-way shape PropIC fast path.
                                {
                                    arch::Gp oic = cc.new_gp64("r_lp_oic");
                                    arch::load(cc, oic, arch::ptr(vm_reg, static_cast<int>(VMJsGetPropStaticICStartOff)));
                                    arch::add_imm(
                                        cc, oic, static_cast<int64_t>(name_idx) * static_cast<int64_t>(sizeof(JsGetPropStaticIC))
                                    );
                                    arch::Gp shape = cc.new_gp64("r_lp_shape");
                                    arch::load(
                                        cc, shape, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, shape)))
                                    );
                                    Label o_primary = cc.new_label();
                                    Label o_selected = cc.new_label();
                                    arch::cmp_mem(cc, shape, arch::ptr(optr, static_cast<int>(ObjShapeOff)));
                                    arch::jcc(cc, arch::CC::kEQ, o_primary);
                                    arch::load(
                                        cc, shape, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, shape2)))
                                    );
                                    arch::cmp_mem(cc, shape, arch::ptr(optr, static_cast<int>(ObjShapeOff)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp lmask = cc.new_gp64("r_lp_lmask");
                                    arch::load(
                                        cc, lmask, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, lazy_mask2)))
                                    );
                                    arch::Gp oslot = cc.new_gp64("r_lp_oslot");
                                    arch::load32_zx_mem(
                                        cc, oslot, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, slot2)))
                                    );
                                    arch::jmp(cc, o_selected);
                                    cc.bind(o_primary);
                                    arch::load(
                                        cc, lmask, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, lazy_mask)))
                                    );
                                    arch::load32_zx_mem(
                                        cc, oslot, arch::ptr(oic, static_cast<int>(NARI_JIT_OFF(bytecode::JsGetPropStaticIC, slot)))
                                    );
                                    cc.bind(o_selected);
                                    arch::Gp olmask = cc.new_gp64("r_lp_olmask");
                                    arch::load(cc, olmask, arch::ptr(optr, static_cast<int>(ObjLazyFieldMaskOff)));
                                    arch::and_reg(cc, olmask, lmask);
                                    arch::test_zero(cc, olmask);
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::Gp fptr = cc.new_gp64("r_lp_fptr");
                                    arch::load(cc, fptr, arch::ptr(optr, static_cast<int>(ObjFieldsStartOff)));
                                    arch::Gp fend = cc.new_gp64("r_lp_fend");
                                    arch::load(cc, fend, arch::ptr(optr, static_cast<int>(ObjFieldsFinishOff)));
                                    arch::shl(cc, oslot, oslot, 3);
                                    arch::add_reg(cc, fptr, oslot);
                                    arch::cmp_jcc(cc, fptr, fend, arch::CC::kUGE, slow);
                                    arch::load(cc, g, arch::ptr(fptr, 0));
                                    arch::jmp(cc, done);
                                }
                                cc.bind(class_check);
                                arch::cmp_mem8_imm(
                                    cc, arch::ptr8(optr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                    Imm(static_cast<int>(ValueTag::ClassInstance))
                                );
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::Gp lay = cc.new_gp64("r_lp_lay");
                                arch::load(cc, lay, arch::ptr(optr, static_cast<int>(ClassInstanceLayoutOff)));
                                arch::test_zero(cc, lay);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                arch::Gp fbase = cc.new_gp64("r_lp_fb");
                                arch::load(cc, fbase, arch::ptr(optr, static_cast<int>(ClassInstanceFieldsStartOff)));
                                arch::Gp cic = cc.new_gp64("r_lp_ic");
                                arch::load(cc, cic, arch::ptr(vm_reg, static_cast<int>(VMClassPropICDataOff)));
                                arch::test_zero(cc, cic);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                Label hit0 = cc.new_label();
                                Label do_load = cc.new_label();
                                arch::Gp cslot = cc.new_gp64("r_lp_slot");
                                arch::cmp_mem(cc, lay, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout0))));
                                arch::jcc(cc, arch::CC::kEQ, hit0);
                                arch::cmp_mem(cc, lay, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout1))));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::cmp_mem8_imm(
                                    cc, arch::ptr8(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, priv1))), Imm(0)
                                );
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot1)))
                                );
                                arch::jmp(cc, do_load);
                                cc.bind(hit0);
                                arch::cmp_mem8_imm(
                                    cc, arch::ptr8(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, priv0))), Imm(0)
                                );
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot0)))
                                );
                                cc.bind(do_load);
                                arch::load(cc, g, arch::ptr_indexed8(fbase, cslot));
                                arch::jmp(cc, done);
                            }
                            cc.bind(slow);
                            {
                                RE r = escape_ex(reinterpret_cast<const void *>(jit_get_property), 1, name_idx, 0, { &robj }, 1, true, rty);
                                arch::mov_reg(cc, g, r.reg);
                            }
                            cc.bind(done);
                            st.push_back({ g, rty });
                            break;
                        }
                        case ir::Op::StoreProperty: {
                            const uint32_t name_idx = in.imm_u32;
                            RE rval = st.back();
                            st.pop_back();
                            RE robj = st.back();
                            st.pop_back();
                            const ir::Ty rty = esc_result_ty(in.type);
                            Label slow = cc.new_label();
                            Label done = cc.new_label();
                            arch::Gp g = cc.new_gp64("r_sp_res");
                            const int64_t ic_off = static_cast<int64_t>(name_idx) * static_cast<int64_t>(sizeof(VM::ClassPropIC));
                            if (robj.is_this && ic_off >= 0 && ic_off + static_cast<int64_t>(sizeof(VM::ClassPropIC)) <= INT32_MAX) {
                                auto it = this_slot_cache.find(name_idx);
                                if (it != this_slot_cache.end()) {
                                    arch::Gp cslot = it->second;
                                    arch::cmp_imm(cc, cslot, Imm(0));
                                    arch::jcc(cc, arch::CC::kLT, slow);
                                    arch::Gp bval = box_re(rval);
                                    arch::store(cc, arch::ptr_indexed8(this_fb_reg, cslot), bval);
                                    arch::mov_reg(cc, g, bval);
                                    arch::jmp(cc, done);
                                    cc.bind(slow);
                                    {
                                        RE r = escape_ex(
                                            reinterpret_cast<const void *>(jit_set_property), 1, name_idx, 0, { &robj, &rval }, 2, true, rty
                                        );
                                        arch::mov_reg(cc, g, r.reg);
                                    }
                                    cc.bind(done);
                                    st.push_back({ g, rty });
                                    break;
                                }
                                arch::Gp cslot = cc.new_gp64("r_sp_slot");
                                arch::test_zero(cc, this_lay_reg);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                Label hit0 = cc.new_label();
                                Label do_store = cc.new_label();
                                arch::cmp_mem(
                                    cc, this_lay_reg,
                                    arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout0)))
                                );
                                arch::jcc(cc, arch::CC::kEQ, hit0);
                                arch::cmp_mem(
                                    cc, this_lay_reg,
                                    arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout1)))
                                );
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot1)))
                                );
                                arch::jmp(cc, do_store);
                                cc.bind(hit0);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(this_cic_reg, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot0)))
                                );
                                cc.bind(do_store);
                                arch::Gp bval = box_re(rval);
                                arch::store(cc, arch::ptr_indexed8(this_fb_reg, cslot), bval);
                                arch::mov_reg(cc, g, bval);
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                {
                                    cc.mov(cslot, Imm(-1));
                                    RE r = escape_ex(
                                        reinterpret_cast<const void *>(jit_set_property), 1, name_idx, 0, { &robj, &rval }, 2, true, rty
                                    );
                                    arch::mov_reg(cc, g, r.reg);
                                }
                                cc.bind(done);
                                this_slot_cache.emplace(name_idx, cslot);
                                st.push_back({ g, rty });
                                break;
                            }
                            if (raw_rep(robj.ty) && ic_off >= 0 && ic_off + static_cast<int64_t>(sizeof(VM::ClassPropIC)) <= INT32_MAX) {
                                arch::Gp otag = cc.new_gp64("r_sp_tag");
                                arch::mov_reg(cc, otag, robj.reg);
                                arch::shr(cc, otag, 48);
                                arch::cmp_imm(cc, otag.r32(), Imm(static_cast<int>(tag._heap)));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::Gp optr = cc.new_gp64("r_sp_ptr");
                                arch::mov_reg(cc, optr, robj.reg);
                                arch::zero_extend_48(cc, optr);
                                arch::cmp_mem8_imm(
                                    cc, arch::ptr8(optr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))),
                                    Imm(static_cast<int>(ValueTag::ClassInstance))
                                );
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::Gp lay = cc.new_gp64("r_sp_lay");
                                arch::load(cc, lay, arch::ptr(optr, static_cast<int>(ClassInstanceLayoutOff)));
                                arch::test_zero(cc, lay);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                arch::Gp fbase = cc.new_gp64("r_sp_fb");
                                arch::load(cc, fbase, arch::ptr(optr, static_cast<int>(ClassInstanceFieldsStartOff)));
                                arch::Gp cic = cc.new_gp64("r_sp_ic");
                                arch::load(cc, cic, arch::ptr(vm_reg, static_cast<int>(VMClassPropICDataOff)));
                                arch::test_zero(cc, cic);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                Label hit0 = cc.new_label();
                                Label do_store = cc.new_label();
                                arch::Gp cslot = cc.new_gp64("r_sp_slot");
                                arch::cmp_mem(cc, lay, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout0))));
                                arch::jcc(cc, arch::CC::kEQ, hit0);
                                arch::cmp_mem(cc, lay, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, layout1))));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot1)))
                                );
                                arch::jmp(cc, do_store);
                                cc.bind(hit0);
                                arch::load32_zx_mem(
                                    cc, cslot, arch::ptr(cic, static_cast<int>(ic_off + NARI_JIT_OFF(VM::ClassPropIC, slot0)))
                                );
                                cc.bind(do_store);
                                arch::Gp bval = box_re(rval);
                                arch::store(cc, arch::ptr_indexed8(fbase, cslot), bval);
                                arch::mov_reg(cc, g, bval);
                                arch::jmp(cc, done);
                            }
                            cc.bind(slow);
                            {
                                RE r = escape_ex(
                                    reinterpret_cast<const void *>(jit_set_property), 1, name_idx, 0, { &robj, &rval }, 2, true, rty
                                );
                                arch::mov_reg(cc, g, r.reg);
                            }
                            cc.bind(done);
                            st.push_back({ g, rty });
                            break;
                        }
                        case ir::Op::LoadConst: {
                            const uint32_t const_idx = in.imm_u32;
                            const auto &fmeta = chunk.functions[chunk_idx];
                            const ir::Ty rty = esc_result_ty(in.type);
                            if (const_idx < fmeta.constants.size() &&
                                fmeta.constants[const_idx].type == nari::bytecode::Constant::Type::STRING && raw_rep(rty)) {
                                const uint64_t raw = chunk.get_const_string(fmeta.constants[const_idx].string_idx).raw_bits();
                                arch::Gp g = cc.new_gp64("r_sconst");
                                cc.mov(g, Imm(static_cast<int64_t>(raw)));
                                st.push_back({ g, rty });
                            } else {
                                RE r = escape_ex(reinterpret_cast<const void *>(jit_load_const), 1, const_idx, 0, {}, 0, true, rty);
                                st.push_back(r);
                            }
                            break;
                        }
                        case ir::Op::MakeObject: {
                            const uint32_t size = in.imm_u32;
                            const uint32_t nvals = size * 2;
                            std::vector<RE> kv(nvals);
                            std::vector<RE *> kvptrs(nvals);
                            for (uint32_t k = 0; k < nvals; k++) {
                                kv[nvals - 1 - k] = st.back();
                                st.pop_back();
                            }
                            const ir::Ty rty = esc_result_ty(in.type);
                            auto smit = scalar_mk_to_slot.find(in.result);
                            if (smit != scalar_mk_to_slot.end()) {
                                std::vector<arch::Gp> fregs(size);
                                for (uint32_t k = 0; k < size; k++) {
                                    arch::Gp fv = cc.new_gp64("r_sobj_f");
                                    arch::mov_reg(cc, fv, box_re(kv[k * 2 + 1]));
                                    fregs[k] = fv;
                                }
                                scalar_obj_fields[smit->second] = std::move(fregs);
                                arch::Gp dummy = cc.new_gp64("r_sobj_none");
                                cc.mov(dummy, Imm(static_cast<int64_t>(nb.none_tag)));
                                st.push_back({ dummy, rty });
                                break;
                            }
                            // Fast path: 1..4 distinct compile-time-constant string keys.
                            // Pre-resolve the ObjectShape at compile time and pass the 1..4 values
                            // directly in registers, avoiding escape_ex spills and VM stack traffic.
                            const ObjectShape *fixed_shape = nullptr;
                            if (size >= 1 && size <= 4 && in.operands.size() == nvals && raw_rep(rty)) {
                                bool all_const_distinct = true;
                                uint32_t fids[4] = {};
                                const auto &fmeta = chunk.functions[chunk_idx];
                                for (uint32_t k = 0; k < size; k++) {
                                    const ir::Inst &kin = irFuncs.inst(in.operands[k * 2]);
                                    if (kin.op != ir::Op::LoadConst || kin.imm_u32 >= fmeta.constants.size() ||
                                        fmeta.constants[kin.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                                        all_const_distinct = false;
                                        break;
                                    }
                                    const uint32_t sidx = fmeta.constants[kin.imm_u32].string_idx;
                                    if (sidx >= chunk.strings.size()) {
                                        all_const_distinct = false;
                                        break;
                                    }
                                    uint32_t fid = intern_field(chunk.strings[sidx]);
                                    for (uint32_t p = 0; p < k; p++) {
                                        if (fids[p] == fid) {
                                            all_const_distinct = false;
                                            break;
                                        }
                                    }
                                    if (!all_const_distinct) {
                                        break;
                                    }
                                    fids[k] = fid;
                                }
                                if (all_const_distinct) {
                                    const ObjectShape *sh = object_shape_registry().empty_shape();
                                    for (uint32_t k = 0; k < size; k++) {
                                        sh = object_shape_registry().extend(sh, fids[k]);
                                    }
                                    fixed_shape = sh;
                                }
                            }
                            if (fixed_shape != nullptr) {
                                arch::Gp vregs[4];
                                for (uint32_t k = 0; k < 4; k++) {
                                    if (k < size) {
                                        vregs[k] = box_re(kv[k * 2 + 1]);
                                    } else {
                                        vregs[k] = cc.new_gp64("r_mo_pad");
                                        cc.mov(vregs[k], Imm(0));
                                    }
                                }
                                arch::Gp sh_r = cc.new_gp64("r_mo_sh");
                                cc.mov(sh_r, Imm(reinterpret_cast<int64_t>(fixed_shape)));
                                arch::Gp sz_r = cc.new_gp64("r_mo_sz");
                                cc.mov(sz_r, Imm(static_cast<int64_t>(size)));
                                arch::Gp g = cc.new_gp64("r_mo_res");
                                InvokeNode *inv = nullptr;
                                cc.invoke(
                                    Out(inv), Imm(reinterpret_cast<uint64_t>(jit_make_object_shaped_raw)),
                                    FuncSignature::build<uint64_t, const void *, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t>()
                                );
                                inv->set_arg(0, sh_r);
                                inv->set_arg(1, sz_r);
                                inv->set_arg(2, vregs[0]);
                                inv->set_arg(3, vregs[1]);
                                inv->set_arg(4, vregs[2]);
                                inv->set_arg(5, vregs[3]);
                                inv->set_ret(0, g);

                                // Only spill & run jit_safepoint when GC actually requested a collection.
                                Label sp_done = cc.new_label();
                                arch::Gp trig_p = cc.new_gp64("r_mo_tp");
                                cc.mov(trig_p, Imm(reinterpret_cast<int64_t>(GarbageCollector::instance().trigger_collection_ptr())));
                                arch::cmp_mem8_imm(cc, arch::ptr8(trig_p, 0), Imm(0));
                                arch::jcc(cc, arch::CC::kEQ, sp_done);
                                {
                                    RE gr{ g, rty };
                                    RE r = escape_ex(reinterpret_cast<const void *>(jit_safepoint_keep), 0, 0, 0, { &gr }, 1, true, rty);
                                    arch::mov_reg(cc, g, r.reg);
                                }
                                cc.bind(sp_done);
                                st.push_back({ g, rty });
                                break;
                            }
                            for (uint32_t k = 0; k < nvals; k++) {
                                kvptrs[k] = &kv[k];
                            }
                            const uint8_t *site = chunk.functions[chunk_idx].code.data() + in.bytecode_pc + 1;
                            RE r = escape_ex(
                                reinterpret_cast<const void *>(jit_make_object_site), 5, size,
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(site)), kvptrs, nvals, true, rty
                            );
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::MakeClosure: {
                            const uint8_t *site = chunk.functions[chunk_idx].code.data() + in.bytecode_pc;
                            RE r = escape_ex(
                                reinterpret_cast<const void *>(jit_make_closure), 6, 0,
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(site)), {}, 0, true, in.type
                            );
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::StrConcat: {
                            RE rb = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            RE r = escape_ex(reinterpret_cast<const void *>(jit_str_concat), 0, 0, 0, { &ra, &rb }, 2, true, in.type);
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::StrConcatN: {
                            const uint32_t count = in.imm_u32;
                            std::vector<RE> parts(count);
                            std::vector<RE *> pptrs(count);
                            for (uint32_t k = 0; k < count; k++) {
                                parts[count - 1 - k] = st.back();
                                st.pop_back();
                            }
                            for (uint32_t k = 0; k < count; k++) {
                                pptrs[k] = &parts[k];
                            }
                            RE r = escape_ex(
                                reinterpret_cast<const void *>(jit_str_concat_n), 1, count, 0, pptrs, count, true, esc_result_ty(in.type)
                            );
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::NewInstance: {
                            const uint32_t name_idx = in.imm_u32;
                            const uint32_t argc = static_cast<uint32_t>(in.imm_int);
                            std::vector<RE> args(argc);
                            std::vector<RE *> aptrs(argc);
                            for (uint32_t k = 0; k < argc; k++) {
                                args[argc - 1 - k] = st.back();
                                st.pop_back();
                            }
                            for (uint32_t k = 0; k < argc; k++) {
                                aptrs[k] = &args[k];
                            }
                            RE r = escape_ex(
                                reinterpret_cast<const void *>(jit_new_instance), 2, name_idx, argc, aptrs, argc, true,
                                esc_result_ty(in.type)
                            );
                            st.push_back(r);
                            break;
                        }
                        // Not on Bool (0 <-> 1)
                        case ir::Op::Not: {
                            RE ra = st.back();
                            st.pop_back();
                            arch::Gp g = cc.new_gp64();
                            arch::mov_reg(cc, g, reg_of(ra));
                            arch::xor_imm(cc, g, 1);
                            st.push_back({ g, ir::Ty::Bool });
                            break;
                        }
                        case ir::Op::JsTruthy: {
                            RE ra = st.back();
                            st.pop_back();
                            if (ra.ty == ir::Ty::Bool) {
                                st.push_back({ reg_of(ra), ir::Ty::Bool });
                                break;
                            }
                            if (ra.ty == ir::Ty::None) {
                                arch::Gp result = cc.new_gp64("r_truthy_none");
                                cc.mov(result, Imm(0));
                                st.push_back({ result, ir::Ty::Bool });
                                break;
                            }
                            if (ra.ty == ir::Ty::Int48) {
                                arch::Gp result = cc.new_gp64("r_truthy_int");
                                cc.cmp(reg_of(ra), Imm(0));
                                arch::cset(cc, result, arch::CC::kNE);
                                st.push_back({ result, ir::Ty::Bool });
                                break;
                            }
                            RE r = escape_ex(reinterpret_cast<const void *>(jit_js_truthy), 0, 0, 0, { &ra }, 1, true, ir::Ty::Bool);
                            st.push_back(r);
                            break;
                        }
                        case ir::Op::IsNone: {
                            RE ra = st.back();
                            st.pop_back();
                            arch::Gp raw = box_re(ra);
                            arch::Gp none = cc.new_gp64("r_none");
                            arch::Gp result = cc.new_gp64("r_is_none");
                            cc.mov(none, Imm(static_cast<int64_t>(nb.none_tag)));
                            cc.cmp(raw, none);
                            arch::cset(cc, result, arch::CC::kEQ);
                            st.push_back({ result, ir::Ty::Bool });
                            break;
                        }
                        case ir::Op::DynAdd:
                        case ir::Op::IAdd:
                        case ir::Op::DynSub:
                        case ir::Op::ISub: {
                            RE rb = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            // Mixed Float / Int48 add/sub: convert Int48 to double and execute in XMM.
                            if (in.type == ir::Ty::Float && ((ra.ty == ir::Ty::Float && rb.ty == ir::Ty::Int48) ||
                                                             (ra.ty == ir::Ty::Int48 && rb.ty == ir::Ty::Float))) {
                                arch::Vec fa = (ra.ty == ir::Ty::Float) ? vec_of(ra) : arch::new_vec_f64(cc, "r_i2f_a");
                                if (ra.ty == ir::Ty::Int48) {
                                    arch::int_to_f64(cc, fa, reg_of(ra));
                                }
                                arch::Vec fb = (rb.ty == ir::Ty::Float) ? vec_of(rb) : arch::new_vec_f64(cc, "r_i2f_b");
                                if (rb.ty == ir::Ty::Int48) {
                                    arch::int_to_f64(cc, fb, reg_of(rb));
                                }
                                arch::Vec fr = arch::new_vec_f64(cc, "r_mf_r");
                                if (in.op == ir::Op::DynAdd || in.op == ir::Op::IAdd) {
                                    arch::fadd(cc, fr, fa, fb);
                                } else {
                                    arch::fsub(cc, fr, fa, fb);
                                }
                                RE re;
                                re.ty = ir::Ty::Float;
                                re.vec = fr;
                                re.has_vec = true;
                                re.has_reg = false;
                                st.push_back(re);
                                break;
                            }
                            // non-raw operand (boxed bits, e.g. a Call result).
                            // Speculative both-int inline path
                            if (!re_raw(ra) || !re_raw(rb)) {
                                const bool is_add = in.op == ir::Op::DynAdd || in.op == ir::Op::IAdd;
                                const void *helper =
                                    is_add ? reinterpret_cast<const void *>(jit_add) : reinterpret_cast<const void *>(jit_sub);
                                const ir::Ty rty = esc_result_ty(in.type);
                                // Bool operands have add semantics only the
                                // helper knows; don't speculate.
                                const bool can_inline =
                                    ((ra.ty == ir::Ty::Int48 || (!ra.is_const && !re_raw(ra))) &&
                                     (rb.ty == ir::Ty::Int48 || (!rb.is_const && !re_raw(rb))));
                                if (!can_inline) {
                                    RE r = escape_ex(helper, 0, 0, 0, { &ra, &rb }, 2, true, rty);
                                    st.push_back(r);
                                    break;
                                }
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::Gp g = cc.new_gp64("r_dynbx_res");
                                // Fast path for non-negative 32-bit boxed Int48 + small positive const
                                // (e.g. `head + 1`, `tail + 1`, `seen + 1`): checking `(er >> 32) == (tag._int << 16)`
                                // proves `0 <= er <= UINT32_MAX`, so `er + rb.cval <= UINT32_MAX + INT32_MAX << INT48_MAX`
                                // cannot overflow Int48 or touch the tag bits, eliminating the post-add check.
                                if (is_add && !re_raw(ra) && !ra.is_const && rb.is_const && rb.cval > 0 && rb.cval <= INT32_MAX &&
                                    rty != ir::Ty::Int48) {
                                    arch::Gp er = reg_of(ra);
                                    arch::Gp t = cc.new_gp64("r_dynbx_tag");
                                    arch::mov_reg(cc, t, er);
                                    arch::shr(cc, t, 32);
                                    arch::cmp_imm(cc, t.r32(), Imm(static_cast<int32_t>(static_cast<uint32_t>(tag._int) << 16)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::lea(cc, g, er, rb.cval);
                                    if (st.empty()) {
                                        dyn_add_stubs.push_back({ slow, done, helper, g, ra, rb, rty });
                                        cc.bind(done);
                                    } else {
                                        arch::jmp(cc, done);
                                        cc.bind(slow);
                                        RE r = escape_ex(helper, 0, 0, 0, { &ra, &rb }, 2, true, rty);
                                        arch::mov_reg(cc, g, r.reg);
                                        cc.bind(done);
                                    }
                                    st.push_back({ g, rty });
                                    break;
                                }
                                // Unbox each side into a temp; boxed sides
                                // get an int-tag guard first. Temps keep the
                                // original REs unmutated (the slow path
                                // respills them via escape_ex).
                                auto unbox_side = [&](RE &e, const char *nm) {
                                    arch::Gp v = cc.new_gp64(nm);
                                    if (e.is_const) {
                                        cc.mov(v, Imm(e.cval));
                                        return v;
                                    }
                                    // reg_of materializes a vec-only float's GP
                                    arch::Gp er = reg_of(e);
                                    arch::mov_reg(cc, v, er);
                                    if (!re_raw(e)) {
                                        arch::Gp t = cc.new_gp64("r_dynbx_tag");
                                        arch::mov_reg(cc, t, er);
                                        arch::shr(cc, t, 48);
                                        arch::cmp_imm(cc, t.r32(), Imm(static_cast<int>(tag._int)));
                                        arch::jcc(cc, arch::CC::kNE, slow);
                                        arch::sign_extend_48(cc, v);
                                    }
                                    return v;
                                };
                                arch::Gp va = unbox_side(ra, "r_dynbx_a");
                                if (rb.is_const && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                                    if (is_add) {
                                        arch::add_imm(cc, va, rb.cval);
                                    } else {
                                        arch::sub_imm(cc, va, rb.cval);
                                    }
                                } else {
                                    arch::Gp vb = unbox_side(rb, "r_dynbx_b");
                                    if (is_add) {
                                        arch::add2(cc, va, vb);
                                    } else {
                                        arch::sub2(cc, va, vb);
                                    }
                                }
                                // int48 overflow -> float promotion: helper.
                                arch::Gp chk = cc.new_gp64("r_dynbx_chk");
                                arch::mov_reg(cc, chk, va);
                                arch::sign_extend_48(cc, chk);
                                cc.cmp(chk, va);
                                arch::jcc(cc, arch::CC::kNE, slow);
                                if (rty == ir::Ty::Int48) {
                                    arch::mov_reg(cc, g, va);
                                } else {
                                    // result rep is boxed bits: rebox.
                                    arch::Gp tmp = cc.new_gp64("r_dynbx_tmp");
                                    arch::mov_reg(cc, g, va);
                                    arch::nanbox_encode_int(cc, g, tmp);
                                }
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                RE r = escape_ex(helper, 0, 0, 0, { &ra, &rb }, 2, true, rty);
                                arch::mov_reg(cc, g, r.reg);
                                cc.bind(done);
                                st.push_back({ g, rty });
                                break;
                            }
                            const bool is_add_op = in.op == ir::Op::DynAdd || in.op == ir::Op::IAdd;
                            const void *helper =
                                is_add_op ? reinterpret_cast<const void *>(jit_add) : reinterpret_cast<const void *>(jit_sub);
                            const ir::Ty rty = esc_result_ty(in.type);
                            if (ra.ty != ir::Ty::Int48 || rb.ty != ir::Ty::Int48) {
                                st.push_back(escape_ex(helper, 0, 0, 0, { &ra, &rb }, 2, true, rty));
                                break;
                            }
                            if (in.proven_int48) {
                                arch::Gp g = cc.new_gp64("r_bounded_int");
                                if (rb.is_const) {
                                    const int64_t d = is_add_op ? rb.cval : -rb.cval;
                                    arch::lea(cc, g, reg_of(ra), d);
                                } else if (is_add_op) {
                                    arch::add3(cc, g, reg_of(ra), rb.reg);
                                } else {
                                    arch::mov_reg(cc, g, reg_of(ra));
                                    arch::sub2(cc, g, rb.reg);
                                }
                                st.push_back({ g, ir::Ty::Int48 });
                                break;
                            }
                            arch::Gp g = cc.new_gp64("r_checked_int");
                            Label slow = cc.new_label();
                            Label done = cc.new_label();
                            // Prefer the 3-operand forms: `g = a + b` as one LEA
                            // rather than `mov g,a; add g,b`. The operands fit
                            // Int48, so their sum/difference fits i64; check the
                            // Int48 range before boxing the result.
                            if (rb.is_const) {
                                const int64_t d = is_add_op ? rb.cval : -rb.cval;
                                if (d >= INT32_MIN && d <= INT32_MAX) {
                                    arch::lea(cc, g, reg_of(ra), d);
                                } else {
                                    arch::mov_reg(cc, g, reg_of(ra));
                                    if (is_add_op) {
                                        arch::add_imm(cc, g, rb.cval);
                                    } else {
                                        arch::sub_imm(cc, g, rb.cval);
                                    }
                                }
                            } else if (is_add_op) {
                                arch::add3(cc, g, reg_of(ra), rb.reg);
                            } else {
                                arch::mov_reg(cc, g, reg_of(ra));
                                arch::sub2(cc, g, rb.reg);
                            }
                            arch::Gp check = cc.new_gp64("r_checked_range");
                            arch::mov_reg(cc, check, g);
                            arch::sign_extend_48(cc, check);
                            cc.cmp(check, g);
                            arch::jcc(cc, arch::CC::kNE, slow);
                            arch::Gp tag_reg = cc.new_gp64("r_checked_tag");
                            arch::nanbox_encode_int(cc, g, tag_reg);
                            arch::jmp(cc, done);
                            cc.bind(slow);
                            RE fallback = escape_ex(helper, 0, 0, 0, { &ra, &rb }, 2, true, rty);
                            arch::mov_reg(cc, g, fallback.reg);
                            cc.bind(done);
                            st.push_back({ g, rty });
                            break;
                        }
                        // inline xmm float arithmetic. Operands are proven Float
                        case ir::Op::FAdd:
                        case ir::Op::FSub:
                        case ir::Op::FMul:
                        case ir::Op::FDiv: {
                            RE rb = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            // Reuse pure float binary ops on unmodified xmm slots within a
                            // block or across a single-predecessor edge (e.g. x*x, y*y across &&).
                            bool has_key = false;
                            FloatExprKey fkey{ in.op, 0, 0 };
                            if (in.operands.size() == 2) {
                                auto unwrap_dup = [&](ir::ValueId v) -> const ir::Inst & {
                                    for (int d = 0; d < 4; ++d) {
                                        const ir::Inst &cur = irFuncs.inst(v);
                                        if (cur.op == ir::Op::Dup && cur.operands.size() == 1) {
                                            v = cur.operands[0];
                                            continue;
                                        }
                                        return cur;
                                    }
                                    return irFuncs.inst(v);
                                };
                                const ir::Inst &ia = unwrap_dup(in.operands[0]);
                                const ir::Inst &ib = unwrap_dup(in.operands[1]);
                                if (ia.op == ir::Op::LoadSlot && ib.op == ir::Op::LoadSlot && is_xmm_slot(ia.imm_u32) &&
                                    is_xmm_slot(ib.imm_u32)) {
                                    uint32_t s0 = ia.imm_u32, s1 = ib.imm_u32;
                                    if ((in.op == ir::Op::FAdd || in.op == ir::Op::FMul) && s0 > s1) {
                                        std::swap(s0, s1);
                                    }
                                    fkey = { in.op, s0, s1 };
                                    has_key = true;
                                }
                            }
                            if (has_key) {
                                bool hit = false;
                                for (const auto &entry : fexpr_cache) {
                                    if (entry.first.op == fkey.op && entry.first.s0 == fkey.s0 && entry.first.s1 == fkey.s1) {
                                        RE re;
                                        re.ty = ir::Ty::Float;
                                        re.vec = entry.second;
                                        re.has_vec = true;
                                        re.has_reg = false;
                                        st.push_back(re);
                                        hit = true;
                                        break;
                                    }
                                }
                                if (hit) {
                                    break;
                                }
                            }
                            // reuse cached XMM forms (vec_of) so chained float ops don't reload operands from GP
                            arch::Vec fa = vec_of(ra);
                            arch::Vec fb = vec_of(rb);
                            arch::Vec fr = arch::new_vec_f64(cc, "rfb_r");
                            switch (in.op) {
                                case ir::Op::FAdd:
                                    arch::fadd(cc, fr, fa, fb);
                                    break;
                                case ir::Op::FSub:
                                    arch::fsub(cc, fr, fa, fb);
                                    break;
                                case ir::Op::FMul: {
                                    constexpr int64_t kTwoBits = 0x4000000000000000LL;
                                    if (ra.is_const && ra.cval == kTwoBits) {
                                        arch::fadd(cc, fr, fb, fb);
                                    } else if (rb.is_const && rb.cval == kTwoBits) {
                                        arch::fadd(cc, fr, fa, fa);
                                    } else {
                                        arch::fmul(cc, fr, fa, fb);
                                    }
                                    break;
                                }
                                default:
                                    arch::fdiv(cc, fr, fa, fb);
                                    break;
                            }
                            if (has_key) {
                                fexpr_cache.push_back({ fkey, fr });
                            }
                            RE re;
                            re.ty = ir::Ty::Float;
                            // Cache the result's XMM form: a downstream float op
                            // reuses `fr` instead of gp_to_vec-ing `g` back.
                            re.vec = fr;
                            re.has_vec = true;
                            // defer the vec_to_gp. The GP form is only emitted if a non-float consumer
                            // reads it via reg_of/box_re
                            re.has_reg = false;
                            st.push_back(re);
                            break;
                        }
                        // inline xmm float compare. Result is a raw 0/1 Bool, saves one ucomisd over the general path
                        case ir::Op::FCmpEq:
                        case ir::Op::FCmpNe:
                        case ir::Op::FCmpLt:
                        case ir::Op::FCmpLe:
                        case ir::Op::FCmpGt:
                        case ir::Op::FCmpGe: {
                            RE rb = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            // float_cmp is ucomisd (read-only), so cached operand vecs are safe and unclobbered.
                            arch::Vec fa = vec_of(ra);
                            arch::Vec fb = vec_of(rb);
                            arch::Gp g = cc.new_gp64("rfc_out");
                            if (in.op == ir::Op::FCmpEq) {
                                arch::float_cmp(cc, fa, fb);
                                arch::float_to_bool_eq(cc, g, true);
                            } else if (in.op == ir::Op::FCmpNe) {
                                arch::float_cmp(cc, fa, fb);
                                arch::float_to_bool_eq(cc, g, false);
                            } else {
                                const bool swap = (in.op == ir::Op::FCmpLt || in.op == ir::Op::FCmpLe);
                                const arch::CC::Cond fcc =
                                    (in.op == ir::Op::FCmpLt || in.op == ir::Op::FCmpGt) ? arch::CC::kFGT : arch::CC::kFGE;
                                if (swap) {
                                    arch::float_cmp(cc, fb, fa);
                                } else {
                                    arch::float_cmp(cc, fa, fb);
                                }
                                arch::cset(cc, g, fcc);
                            }
                            st.push_back({ g, ir::Ty::Bool });
                            break;
                        }
                        // Guarded integer fast paths for boxed numeric values.
                        case ir::Op::DynMul:
                        case ir::Op::IMul:
                        case ir::Op::DynDiv:
                        case ir::Op::DynMod: {
                            RE rb = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            const bool multiply = in.op == ir::Op::DynMul || in.op == ir::Op::IMul;
                            const void *helper = multiply                  ? reinterpret_cast<const void *>(jit_mul)
                                                 : in.op == ir::Op::DynDiv ? reinterpret_cast<const void *>(jit_div)
                                                                           : reinterpret_cast<const void *>(jit_mod);
                            const ir::Ty rty = esc_result_ty(in.type);
                            // Mixed Float / Int48 mul or non-zero-const div: convert Int48 to double in XMM.
                            if (in.type == ir::Ty::Float && ((ra.ty == ir::Ty::Float && rb.ty == ir::Ty::Int48) ||
                                                             (ra.ty == ir::Ty::Int48 && rb.ty == ir::Ty::Float))) {
                                const bool div_safe =
                                    in.op == ir::Op::DynDiv && rb.is_const &&
                                    ((rb.ty == ir::Ty::Int48 && rb.cval != 0) ||
                                     (rb.ty == ir::Ty::Float && (static_cast<uint64_t>(rb.cval) & 0x7FFFFFFFFFFFFFFFULL) != 0));
                                if (multiply || div_safe) {
                                    arch::Vec fa = (ra.ty == ir::Ty::Float) ? vec_of(ra) : arch::new_vec_f64(cc, "r_i2f_a");
                                    if (ra.ty == ir::Ty::Int48) {
                                        arch::int_to_f64(cc, fa, reg_of(ra));
                                    }
                                    arch::Vec fb = (rb.ty == ir::Ty::Float) ? vec_of(rb) : arch::new_vec_f64(cc, "r_i2f_b");
                                    if (rb.ty == ir::Ty::Int48) {
                                        arch::int_to_f64(cc, fb, reg_of(rb));
                                    }
                                    arch::Vec fr = arch::new_vec_f64(cc, "r_mf_r");
                                    if (multiply) {
                                        constexpr int64_t kOneBits = 0x3FF0000000000000LL;
                                        if (rb.ty == ir::Ty::Float && rb.is_const && rb.cval == kOneBits) {
                                            arch::vec_copy(cc, fr, fa);
                                        } else if (ra.ty == ir::Ty::Float && ra.is_const && ra.cval == kOneBits) {
                                            arch::vec_copy(cc, fr, fb);
                                        } else {
                                            arch::fmul(cc, fr, fa, fb);
                                        }
                                    } else {
                                        arch::fdiv(cc, fr, fa, fb);
                                    }
                                    RE re;
                                    re.ty = ir::Ty::Float;
                                    re.vec = fr;
                                    re.has_vec = true;
                                    re.has_reg = false;
                                    st.push_back(re);
                                    break;
                                }
                            }
                            if (in.proven_int48 && multiply && ra.ty == ir::Ty::Int48 && rb.ty == ir::Ty::Int48) {
                                arch::Gp result = cc.new_gp64("r_bounded_mul");
                                if (rb.is_const && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                                    arch::imul_imm(cc, result, reg_of(ra), rb.cval);
                                } else if (ra.is_const && ra.cval >= INT32_MIN && ra.cval <= INT32_MAX) {
                                    arch::imul_imm(cc, result, reg_of(rb), ra.cval);
                                } else {
                                    arch::imul(cc, result, reg_of(ra), reg_of(rb));
                                }
                                st.push_back({ result, ir::Ty::Int48 });
                                break;
                            }
                            const bool can_guard = in.op != ir::Op::DynDiv && (ra.ty == ir::Ty::Int48 || raw_rep(ra.ty)) &&
                                                   (rb.ty == ir::Ty::Int48 || raw_rep(rb.ty));
                            if (!can_guard) {
                                st.push_back(escape_ex(helper, 0, 0, 0, { &ra, &rb }, 2, true, rty));
                                break;
                            }
                            Label slow = cc.new_label();
                            Label done = cc.new_label();
                            auto int_side = [&](RE &e) {
                                if (e.ty == ir::Ty::Int48) {
                                    return reg_of(e);
                                }
                                arch::Gp tag_bits = cc.new_gp64("r_mulmod_tag");
                                arch::mov_reg(cc, tag_bits, e.reg);
                                arch::shr(cc, tag_bits, 48);
                                arch::cmp_imm(cc, tag_bits.r32(), Imm(static_cast<int>(tag._int)));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::Gp payload = cc.new_gp64("r_mulmod_payload");
                                arch::mov_reg(cc, payload, e.reg);
                                arch::sign_extend_48(cc, payload);
                                return payload;
                            };
                            arch::Gp lhs = int_side(ra);
                            arch::Gp result = cc.new_gp64("r_mulmod_result");
                            if (multiply) {
#if NARI_JIT_ARM64
                                arch::Gp rhs = int_side(rb);
                                arch::Gp high = cc.new_gp64("r_mul_high");
                                cc.smulh(high, lhs, rhs);
                                arch::imul(cc, result, lhs, rhs);
                                arch::Gp sign = cc.new_gp64("r_mul_sign");
                                cc.asr(sign, result, Imm(63));
                                cc.cmp(high, sign);
                                arch::jcc(cc, arch::CC::kNE, slow);
#else
                                if (rb.is_const && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                                    arch::imul_imm(cc, result, lhs, rb.cval);
                                } else {
                                    arch::Gp rhs = int_side(rb);
                                    arch::imul(cc, result, lhs, rhs);
                                }
                                cc.jo(slow);
#endif
                                arch::Gp range = cc.new_gp64("r_mul_range");
                                arch::mov_reg(cc, range, result);
                                arch::sign_extend_48(cc, range);
                                cc.cmp(range, result);
                                arch::jcc(cc, arch::CC::kNE, slow);
                            } else if (rb.is_const && rb.cval > 0) {
                                arch::smod_const(cc, result, lhs, rb.cval);
                            } else {
                                arch::Gp rhs = int_side(rb);
                                arch::test_zero(cc, rhs);
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                arch::cmp_imm(cc, rhs, Imm(-1));
                                arch::jcc(cc, arch::CC::kEQ, slow);
                                arch::smod_only(cc, result, lhs, rhs);
                            }
                            if (rty != ir::Ty::Int48) {
                                arch::Gp tmp = cc.new_gp64("r_mulmod_box");
                                arch::nanbox_encode_int(cc, result, tmp);
                            }
                            arch::jmp(cc, done);
                            cc.bind(slow);
                            RE fallback = escape_ex(helper, 0, 0, 0, { &ra, &rb }, 2, true, rty);
                            arch::mov_reg(cc, result, fallback.reg);
                            cc.bind(done);
                            st.push_back({ result, rty });
                            break;
                        }
                        default: { // comparisons
                            RE rb = st.back();
                            st.pop_back();
                            RE ra = st.back();
                            st.pop_back();
                            // boxed operand, escape to the general-path dynamic comparison helper.
                            const bool mixed_int_bool =
                                (ra.ty == ir::Ty::Int48 && rb.ty == ir::Ty::Bool) || (ra.ty == ir::Ty::Bool && rb.ty == ir::Ty::Int48);
                            const bool is_icmp_op = in.op == ir::Op::ICmpLt || in.op == ir::Op::ICmpLe || in.op == ir::Op::ICmpGt ||
                                                    in.op == ir::Op::ICmpGe || in.op == ir::Op::ICmpEq || in.op == ir::Op::ICmpNe;
                            if (!re_raw(ra) || !re_raw(rb) || (mixed_int_bool && !is_icmp_op)) {
                                const void *h;
                                switch (in.op) {
                                    case ir::Op::DynCmpLt:
                                        h = reinterpret_cast<const void *>(jit_lt);
                                        break;
                                    case ir::Op::DynCmpLe:
                                        h = reinterpret_cast<const void *>(jit_le);
                                        break;
                                    case ir::Op::DynCmpGt:
                                        h = reinterpret_cast<const void *>(jit_gt);
                                        break;
                                    case ir::Op::DynCmpGe:
                                        h = reinterpret_cast<const void *>(jit_ge);
                                        break;
                                    case ir::Op::DynCmpEq:
                                        h = reinterpret_cast<const void *>(jit_eq);
                                        break;
                                    case ir::Op::DynStrictCmpEq:
                                        h = reinterpret_cast<const void *>(jit_strict_eq);
                                        break;
                                    case ir::Op::DynStrictCmpNe:
                                        h = reinterpret_cast<const void *>(jit_strict_ne);
                                        break;
                                    default:
                                        h = reinterpret_cast<const void *>(jit_ne);
                                        break;
                                }
                                const bool can_guard =
                                    (ra.ty == ir::Ty::Int48 || raw_rep(ra.ty)) && (rb.ty == ir::Ty::Int48 || raw_rep(rb.ty));
                                if (!can_guard) {
                                    st.push_back(escape_ex(h, 0, 0, 0, { &ra, &rb }, 2, true, ir::Ty::Bool));
                                    break;
                                }
                                Label slow = cc.new_label();
                                Label done = cc.new_label();
                                arch::Gp g = cc.new_gp64("r_checked_cmp");
                                auto int_side = [&](RE &e) {
                                    if (e.ty == ir::Ty::Int48) {
                                        return reg_of(e);
                                    }
                                    arch::Gp v = cc.new_gp64("r_cmp_payload");
                                    arch::Gp tag_bits = cc.new_gp64("r_cmp_tag");
                                    arch::mov_reg(cc, tag_bits, e.reg);
                                    arch::shr(cc, tag_bits, 48);
                                    arch::cmp_imm(cc, tag_bits.r32(), Imm(static_cast<int>(tag._int)));
                                    arch::jcc(cc, arch::CC::kNE, slow);
                                    arch::mov_reg(cc, v, e.reg);
                                    arch::sign_extend_48(cc, v);
                                    return v;
                                };
                                arch::Gp left = int_side(ra);
                                arch::Gp right = int_side(rb);
                                cc.cmp(left, right);
                                arch::cset(cc, g, cmp_cond(in.op));
                                arch::jmp(cc, done);
                                cc.bind(slow);
                                RE r = escape_ex(h, 0, 0, 0, { &ra, &rb }, 2, true, ir::Ty::Bool);
                                arch::mov_reg(cc, g, r.reg);
                                cc.bind(done);
                                st.push_back({ g, ir::Ty::Bool });
                                break;
                            }
                            if (rb.is_const) {
                                arch::cmp_imm(cc, reg_of(ra), Imm(rb.cval));
                            } else {
                                cc.cmp(reg_of(ra), reg_of(rb));
                            }
                            arch::Gp g = cc.new_gp64();
                            arch::cset(cc, g, cmp_cond(in.op));
                            st.push_back({ g, ir::Ty::Bool });
                            break;
                        }
                    }
                }
                const ir::Inst &t = irFuncs.inst(b.terminator);
                if (t.op == ir::Op::Jump) {
                    // Materialize guarded hoisted array headers at preheader exit.
                    auto mit = hoist_plan.materialize.find((ir::BlockId)bid);
                    if (mit != hoist_plan.materialize.end()) {
                        for (uint32_t s : mit->second) {
                            if (guarded_hoist_candidates.count(s) == 0 || hoisted_in_block.count(s) != 0) {
                                continue;
                            }
                            Label not_arr = cc.new_label();
                            Label hdr_done = cc.new_label();
                            arch::Gp htag = cc.new_gp64("ghdr_tag");
                            arch::mov_reg(cc, htag, slot_reg[s]);
                            arch::shr(cc, htag, 48);
                            arch::cmp_imm(cc, htag.r32(), Imm(static_cast<int>(tag._heap)));
                            arch::jcc(cc, arch::CC::kNE, not_arr);
                            arch::Gp ptr = cc.new_gp64("ghdr_ptr");
                            arch::mov_reg(cc, ptr, slot_reg[s]);
                            arch::zero_extend_48(cc, ptr);
                            arch::cmp_mem8_imm(
                                cc, arch::ptr8(ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))), Imm(static_cast<int>(tag._array))
                            );
                            arch::jcc(cc, arch::CC::kNE, not_arr);
                            arch::load(cc, hdr_base[s], arch::ptr(ptr, static_cast<int>(ArrayVecStartOff)));
                            arch::load(cc, hdr_size[s], arch::ptr(ptr, static_cast<int>(ArrayVecFinishOff)));
                            arch::sub2(cc, hdr_size[s], hdr_base[s]);
                            arch::shr(cc, hdr_size[s], 3);
                            arch::jmp(cc, hdr_done);
                            cc.bind(not_arr);
                            cc.mov(hdr_base[s], Imm(1));
                            cc.mov(hdr_size[s], Imm(0));
                            cc.bind(hdr_done);
                        }
                    }
                    // 0 stack items consumed by Jump, all residual items are phi sources for the successor.
                    emit_phi_writes_to(t.target0, /*st_top_offset=*/0);
                    if (irFuncs.blocks[t.target0].start_pc <= b.start_pc && !irFuncs.blocks[t.target0].short_bounded_loop) {
                        uint32_t inc_slot = UINT32_MAX;
                        for (int idx = static_cast<int>(b.insts.size()) - 1; idx >= 0; --idx) {
                            const ir::Inst &li = irFuncs.inst(b.insts[static_cast<size_t>(idx)]);
                            if (li.op == ir::Op::Pop) {
                                continue;
                            }
                            if (li.op == ir::Op::StoreSlot && li.operands.size() == 1 && li.imm_u32 < irFuncs.num_slots &&
                                slot_types[li.imm_u32] == ir::Ty::Int48) {
                                const ir::Inst &add_in = irFuncs.inst(li.operands[0]);
                                if (add_in.op == ir::Op::IAdd && add_in.operands.size() == 2) {
                                    const ir::Inst &rhs_in = irFuncs.inst(add_in.operands[1]);
                                    if (rhs_in.op == ir::Op::IConst && (rhs_in.imm_int == 1 || rhs_in.imm_int == -1)) {
                                        ir::ValueId lv = add_in.operands[0];
                                        if (irFuncs.inst(lv).op == ir::Op::Dup && !irFuncs.inst(lv).operands.empty()) {
                                            lv = irFuncs.inst(lv).operands[0];
                                        }
                                        if (irFuncs.inst(lv).op == ir::Op::LoadSlot && irFuncs.inst(lv).imm_u32 == li.imm_u32) {
                                            inc_slot = li.imm_u32;
                                        }
                                    }
                                }
                            }
                            break;
                        }
                        if (inc_slot != UINT32_MAX) {
                            Label poll_stub = cc.new_label();
                            backedge_poll_stubs.push_back({ poll_stub, t.target0 });
#if NARI_JIT_ARM64
                            arch::Gp ptmp = cc.new_gp64("poll_m");
                            cc.and_(ptmp, slot_reg[inc_slot], Imm(255));
                            arch::test_zero(cc, ptmp);
                            arch::jcc(cc, arch::CC::kEQ, poll_stub);
#else
                            cc.test(slot_reg[inc_slot].r32(), Imm(255));
                            arch::jcc(cc, arch::CC::kEQ, poll_stub);
#endif
                        } else {
                            poll_shutdown(ctx);
                        }
                    }
                    // Latch-edge loop inversion: when jumping back to a pure 3-inst ICmp header
                    // (`LoadSlot(Int48) cmp (IConst | LoadSlot(Int48)) -> Branch`), duplicate the
                    // compare at the latch so the loop closes with a single conditional branch.
                    bool inverted_latch = false;
                    if (irFuncs.blocks[t.target0].start_pc <= b.start_pc) {
                        const ir::Block &hb = irFuncs.blocks[t.target0];
                        if (hb.phis.empty() && hb.insts.size() == 3 && hb.terminator != ir::InvalidValue) {
                            const ir::Inst &ht = irFuncs.inst(hb.terminator);
                            const ir::Inst &h0 = irFuncs.inst(hb.insts[0]);
                            const ir::Inst &h1 = irFuncs.inst(hb.insts[1]);
                            const ir::Inst &h2 = irFuncs.inst(hb.insts[2]);
                            const bool h_is_icmp = h2.op == ir::Op::ICmpLt || h2.op == ir::Op::ICmpLe || h2.op == ir::Op::ICmpGt ||
                                                   h2.op == ir::Op::ICmpGe || h2.op == ir::Op::ICmpEq || h2.op == ir::Op::ICmpNe;
                            if (ht.op == ir::Op::Branch && ht.operands.size() == 1 && ht.operands[0] == hb.insts[2] && h_is_icmp &&
                                h2.operands.size() == 2 && h2.operands[0] == hb.insts[0] && h2.operands[1] == hb.insts[1] &&
                                h0.op == ir::Op::LoadSlot && h0.imm_u32 < irFuncs.num_slots && slot_types[h0.imm_u32] == ir::Ty::Int48 &&
                                ((h1.op == ir::Op::IConst && h1.imm_int >= INT32_MIN && h1.imm_int <= INT32_MAX) ||
                                 (h1.op == ir::Op::LoadSlot && h1.imm_u32 < irFuncs.num_slots && slot_types[h1.imm_u32] == ir::Ty::Int48)
                                )) {
                                const bool hp0 =
                                    irFuncs.blocks[ht.target0].start_pc <= hb.start_pc && !irFuncs.blocks[ht.target0].short_bounded_loop;
                                const bool hp1 =
                                    irFuncs.blocks[ht.target1].start_pc <= hb.start_pc && !irFuncs.blocks[ht.target1].short_bounded_loop;
                                Label l0 = rlabels[ht.target0];
                                Label l1 = rlabels[ht.target1];
                                if (hp0) {
                                    l0 = cc.new_label();
                                    backedge_poll_stubs.push_back({ l0, ht.target0 });
                                }
                                if (hp1) {
                                    l1 = cc.new_label();
                                    backedge_poll_stubs.push_back({ l1, ht.target1 });
                                }
                                arch::CC::Cond cond = cmp_cond(h2.op);
                                if (h1.op == ir::Op::IConst) {
                                    arch::cmp_imm_jcc(cc, slot_reg[h0.imm_u32], h1.imm_int, cond, l0);
                                } else {
                                    cc.cmp(slot_reg[h0.imm_u32], slot_reg[h1.imm_u32]);
                                    arch::jcc(cc, cond, l0);
                                }
                                if (hp1 || !(fallthrough_opt && ht.target1 == fallthrough_bid[bid])) {
                                    arch::jmp(cc, l1);
                                }
                                inverted_latch = true;
                            }
                        }
                    }
                    // skip the jump if the target is the next block
                    if (!inverted_latch && !(fallthrough_opt && t.target0 == fallthrough_bid[bid])) {
                        arch::jmp(cc, rlabels[t.target0]);
                    }
                } else if (t.op == ir::Op::Branch) {
                    const bool poll_t0 = irFuncs.blocks[t.target0].start_pc <= b.start_pc && !irFuncs.blocks[t.target0].short_bounded_loop;
                    const bool poll_t1 = irFuncs.blocks[t.target1].start_pc <= b.start_pc && !irFuncs.blocks[t.target1].short_bounded_loop;
                    ir::BlockId poll_swapped_bid = ir::InvalidBlock;
                    Label poll_saved_label;
                    if (poll_t0 && poll_t1) {
                        poll_shutdown(ctx);
                    } else if (poll_t0 || poll_t1) {
                        poll_swapped_bid = poll_t0 ? t.target0 : t.target1;
                        poll_saved_label = rlabels[poll_swapped_bid];
                        Label poll_stub = cc.new_label();
                        backedge_poll_stubs.push_back({ poll_stub, poll_swapped_bid });
                        rlabels[poll_swapped_bid] = poll_stub;
                    }
                    if (fuse_fcmp) {
                        // fused ordered float-cmp -> branch.
                        RE rb = st.back();
                        st.pop_back();
                        RE ra = st.back();
                        st.pop_back();
                        const bool swap = (fused_op == ir::Op::FCmpLt || fused_op == ir::Op::FCmpLe);
                        arch::CC::Cond cond = (fused_op == ir::Op::FCmpLt || fused_op == ir::Op::FCmpGt) ? arch::CC::kFGT : arch::CC::kFGE;
                        // vec_of may materialize a const via reg_of; take both
                        // vecs before emitting the compare.
                        arch::Vec fa = vec_of(ra);
                        arch::Vec fb = vec_of(rb);
                        bool ft_truthy = fallthrough_opt && t.target0 == fallthrough_bid[bid];
                        bool ft_falsy = fallthrough_opt && t.target1 == fallthrough_bid[bid];
                        ir::BlockId jcc_target = t.target0; // truthy edge
                        if (ft_truthy && !ft_falsy) {
                            cond = arch::CC::invert(cond);
                            jcc_target = t.target1; // falsy edge takes the jump
                        }
                        if (swap) {
                            arch::float_cmp(cc, fb, fa);
                        } else {
                            arch::float_cmp(cc, fa, fb);
                        }
                        arch::jcc(cc, cond, rlabels[jcc_target]);
                        ir::BlockId other = (jcc_target == t.target0) ? t.target1 : t.target0;
                        if (!(fallthrough_opt && other == fallthrough_bid[bid])) {
                            arch::jmp(cc, rlabels[other]);
                        }
                    } else if (fuse_dyn_cmp) {
                        RE rb = st.back();
                        st.pop_back();
                        RE ra = st.back();
                        st.pop_back();
                        const void *h;
                        switch (fused_op) {
                            case ir::Op::DynCmpLt:
                                h = reinterpret_cast<const void *>(jit_lt);
                                break;
                            case ir::Op::DynCmpLe:
                                h = reinterpret_cast<const void *>(jit_le);
                                break;
                            case ir::Op::DynCmpGt:
                                h = reinterpret_cast<const void *>(jit_gt);
                                break;
                            case ir::Op::DynCmpGe:
                                h = reinterpret_cast<const void *>(jit_ge);
                                break;
                            case ir::Op::DynCmpEq:
                                h = reinterpret_cast<const void *>(jit_eq);
                                break;
                            case ir::Op::DynStrictCmpEq:
                                h = reinterpret_cast<const void *>(jit_strict_eq);
                                break;
                            case ir::Op::DynStrictCmpNe:
                                h = reinterpret_cast<const void *>(jit_strict_ne);
                                break;
                            default:
                                h = reinterpret_cast<const void *>(jit_ne);
                                break;
                        }
                        Label slow = cc.new_label();
                        const bool is_eq_ne = fused_op == ir::Op::DynCmpEq || fused_op == ir::Op::DynCmpNe ||
                                              fused_op == ir::Op::DynStrictCmpEq || fused_op == ir::Op::DynStrictCmpNe;
                        arch::Gp left, right;
                        if (is_eq_ne && ((ra.ty == ir::Ty::None && raw_rep(rb.ty)) || (rb.ty == ir::Ty::None && raw_rep(ra.ty)))) {
                            // `v == null` / `v != null`: in Nari, null/none equals only none_tag.
                            RE &other_re = (ra.ty == ir::Ty::None) ? rb : ra;
                            arch::Gp ntag = cc.new_gp64("r_fd_nt");
                            cc.mov(ntag, Imm(static_cast<int64_t>(nb.none_tag)));
                            cc.cmp(other_re.reg, ntag);
                            arch::CC::Cond cond =
                                (fused_op == ir::Op::DynCmpEq || fused_op == ir::Op::DynStrictCmpEq) ? arch::CC::kEQ : arch::CC::kNE;
                            bool ft_truthy = fallthrough_opt && t.target0 == fallthrough_bid[bid];
                            bool ft_falsy = fallthrough_opt && t.target1 == fallthrough_bid[bid];
                            ir::BlockId jcc_target = t.target0;
                            if (ft_truthy && !ft_falsy) {
                                cond = arch::CC::invert(cond);
                                jcc_target = t.target1;
                            }
                            arch::jcc(cc, cond, rlabels[jcc_target]);
                            ir::BlockId other = (jcc_target == t.target0) ? t.target1 : t.target0;
                            if (st.empty()) {
                                if (!fallthrough_opt || other != fallthrough_bid[bid]) {
                                    arch::jmp(cc, rlabels[other]);
                                }
                            } else {
                                arch::jmp(cc, rlabels[other]);
                            }
                            break;
                        }
                        if (is_eq_ne && raw_rep(ra.ty) && raw_rep(rb.ty)) {
                            // Identical NaN-boxed bits (same StringObj*, ObjectObj*, Int48, Bool, None)
                            // are equal unless NaN (float); check non-float equality fast path first.
                            Label check_ints = cc.new_label();
                            const bool is_eq_op = (fused_op == ir::Op::DynCmpEq || fused_op == ir::Op::DynStrictCmpEq);
                            cc.cmp(ra.reg, rb.reg);
                            arch::jcc(cc, arch::CC::kNE, check_ints);
                            arch::Gp et = cc.new_gp64("r_fd_et");
                            arch::mov_reg(cc, et, ra.reg);
                            arch::shr(cc, et, 48);
                            arch::cmp_imm(cc, et.r32(), Imm(static_cast<int>(tag._heap)));
                            arch::jcc(cc, arch::CC::kULT, slow);
                            arch::jmp(cc, rlabels[is_eq_op ? t.target0 : t.target1]);
                            cc.bind(check_ints);
                            arch::Gp ta = cc.new_gp64("r_fd_ta");
                            arch::mov_reg(cc, ta, ra.reg);
                            arch::shr(cc, ta, 48);
                            Label check_strs = cc.new_label();
                            arch::cmp_imm(cc, ta.r32(), Imm(static_cast<int>(tag._int)));
                            arch::jcc(cc, arch::CC::kNE, check_strs);
                            arch::Gp tb = cc.new_gp64("r_fd_tb");
                            arch::mov_reg(cc, tb, rb.reg);
                            arch::shr(cc, tb, 48);
                            arch::cmp_imm(cc, tb.r32(), Imm(static_cast<int>(tag._int)));
                            arch::jcc(cc, arch::CC::kNE, slow);
                            arch::Gp dummy_neq = cc.new_gp64("r_fd_neq");
                            Label int_neq_go = cc.new_label();
                            arch::jmp(cc, int_neq_go);
                            cc.bind(check_strs);
                            arch::cmp_imm(cc, ta.r32(), Imm(static_cast<int>(tag._heap)));
                            arch::jcc(cc, arch::CC::kNE, slow);
                            arch::Gp stb = cc.new_gp64("r_fd_stb");
                            arch::mov_reg(cc, stb, rb.reg);
                            arch::shr(cc, stb, 48);
                            arch::cmp_imm(cc, stb.r32(), Imm(static_cast<int>(tag._heap)));
                            arch::jcc(cc, arch::CC::kNE, slow);
                            arch::Gp pa = cc.new_gp64("r_fd_pa");
                            arch::mov_reg(cc, pa, ra.reg);
                            arch::zero_extend_48(cc, pa);
                            arch::cmp_mem8_imm(
                                cc, arch::ptr8(pa, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))), Imm(static_cast<int>(tag._string))
                            );
                            arch::jcc(cc, arch::CC::kNE, slow);
                            arch::Gp pb = cc.new_gp64("r_fd_pb");
                            arch::mov_reg(cc, pb, rb.reg);
                            arch::zero_extend_48(cc, pb);
                            arch::cmp_mem8_imm(
                                cc, arch::ptr8(pb, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))), Imm(static_cast<int>(tag._string))
                            );
                            arch::jcc(cc, arch::CC::kNE, slow);
                            arch::Gp la = cc.new_gp64("r_fd_la");
                            arch::load(cc, la, arch::ptr(pa, static_cast<int>(StringObjLenOff)));
                            arch::cmp_mem(cc, la, arch::ptr(pb, static_cast<int>(StringObjLenOff)));
                            arch::jcc(cc, arch::CC::kEQ, slow);
                            arch::jmp(cc, rlabels[is_eq_op ? t.target1 : t.target0]);
                            cc.bind(int_neq_go);
                            cc.cmp(ra.reg, rb.reg);
                        } else if (is_eq_ne && ((raw_rep(ra.ty) && rb.ty == ir::Ty::Int48) || (ra.ty == ir::Ty::Int48 && raw_rep(rb.ty)))) {
                            RE &boxed = raw_rep(ra.ty) ? ra : rb;
                            RE &unboxed = raw_rep(ra.ty) ? rb : ra;
                            arch::Gp tb = cc.new_gp64("r_fd_tb");
                            arch::mov_reg(cc, tb, boxed.reg);
                            arch::shr(cc, tb, 48);
                            arch::cmp_imm(cc, tb.r32(), Imm(static_cast<int>(tag._int)));
                            arch::jcc(cc, arch::CC::kNE, slow);
                            // Low 48 bits of a NaN-boxed Int48 equal low 48 bits of sign-extended Int48 if the integers are equal.
                            // x86's xor+shl set ZF, ARM64's eor/lsl do not,
                            // so set flags explicitly before the branch.
                            arch::Gp diff = cc.new_gp64("r_fd_diff");
                            arch::xor3(cc, diff, boxed.reg, reg_of(unboxed));
                            arch::shl(cc, diff, diff, 16);
                            arch::test_zero(cc, diff);
                        } else {
                            // Shifting a 48-bit two's-complement integer left by 16 places its
                            // sign bit at bit 63, so signed 64-bit comparison of (a << 16) vs
                            // (b << 16) is exact for all Int48 values without needing sar 16.
                            auto int_side_shl16 = [&](RE &e) {
                                arch::Gp v = cc.new_gp64("r_fd_val");
                                if (e.ty == ir::Ty::Int48) {
                                    arch::mov_reg(cc, v, reg_of(e));
                                    arch::shl(cc, v, v, 16);
                                    return v;
                                }
                                arch::Gp tag_bits = cc.new_gp64("r_fd_tag");
                                arch::mov_reg(cc, tag_bits, e.reg);
                                arch::shr(cc, tag_bits, 48);
                                arch::cmp_imm(cc, tag_bits.r32(), Imm(static_cast<int>(tag._int)));
                                arch::jcc(cc, arch::CC::kNE, slow);
                                arch::mov_reg(cc, v, e.reg);
                                arch::shl(cc, v, v, 16);
                                return v;
                            };
                            left = int_side_shl16(ra);
                            right = int_side_shl16(rb);
                            cc.cmp(left, right);
                        }
                        arch::CC::Cond cond = cmp_cond(fused_op);
                        bool ft_truthy = fallthrough_opt && t.target0 == fallthrough_bid[bid];
                        bool ft_falsy = fallthrough_opt && t.target1 == fallthrough_bid[bid];
                        ir::BlockId jcc_target = t.target0;
                        if (ft_truthy && !ft_falsy) {
                            cond = arch::CC::invert(cond);
                            jcc_target = t.target1;
                        }
                        arch::jcc(cc, cond, rlabels[jcc_target]);
                        ir::BlockId other = (jcc_target == t.target0) ? t.target1 : t.target0;
                        if (st.empty()) {
                            // Defer the cold slow path to function end so the hot edge can fall through.
                            if (!(fallthrough_opt && other == fallthrough_bid[bid])) {
                                arch::jmp(cc, rlabels[other]);
                            }
                            dyn_cmp_stubs.push_back({ slow, h, ra, rb, t.target0, t.target1 });
                        } else {
                            arch::jmp(cc, rlabels[other]);
                            cc.bind(slow);
                            RE fallback = escape_ex(h, 0, 0, 0, { &ra, &rb }, 2, true, ir::Ty::Bool);
                            arch::test_zero(cc, fallback.reg);
                            arch::jcc(cc, arch::CC::kNE, rlabels[t.target0]);
                            if (!(fallthrough_opt && t.target1 == fallthrough_bid[bid])) {
                                arch::jmp(cc, rlabels[t.target1]);
                            }
                        }
                    } else if (fuse_cmp) {
                        // guarantees neither successor has phis when fuse_cmp is true
                        RE rb = st.back();
                        st.pop_back();
                        RE ra = st.back();
                        st.pop_back();
                        // if the truthy target is the fallthrough, invert the condition
                        // so the jcc takes the falsy edge and the truthy edge falls through
                        arch::CC::Cond cond = cmp_cond(fused_op);
                        ir::BlockId eff_t0 = t.target0;
                        ir::BlockId eff_t1 = t.target1;
                        bool eff_const = rb.is_const;
                        int64_t eff_cval = rb.cval;
                        if (range_fuse[bid].active) {
                            cond = arch::CC::kULT;
                            eff_t0 = range_fuse[bid].target0;
                            eff_const = true;
                            eff_cval = range_fuse[bid].upper;
                        }
                        bool ft_truthy = fallthrough_opt && eff_t0 == fallthrough_bid[bid];
                        bool ft_falsy = fallthrough_opt && eff_t1 == fallthrough_bid[bid];
                        ir::BlockId jcc_target = eff_t0; // truthy
                        if (ft_truthy && !ft_falsy) {
                            cond = arch::CC::invert(cond);
                            jcc_target = eff_t1; // falsy edge takes the jump
                        }
                        if (eff_const) {
                            arch::cmp_imm_jcc(cc, reg_of(ra), eff_cval, cond, rlabels[jcc_target]);
                        } else {
                            cc.cmp(reg_of(ra), reg_of(rb));
                            arch::jcc(cc, cond, rlabels[jcc_target]);
                        }
                        // Emit the residual unconditional jump only if the
                        // other edge is not the fallthrough block.
                        ir::BlockId other = (jcc_target == eff_t0) ? eff_t1 : eff_t0;
                        if (!(fallthrough_opt && other == fallthrough_bid[bid])) {
                            arch::jmp(cc, rlabels[other]);
                        }
                    } else {
                        // Branch consumes 1 (the cond at TOS), the values below it are phi sources for BOTH successors
                        emit_phi_writes_to(t.target0, /*st_top_offset=*/1);
                        emit_phi_writes_to(t.target1, /*st_top_offset=*/1);
                        RE c = st.back();
                        st.pop_back();
                        const bool inverted = !re_raw(c);
                        if (inverted) {
                            c = escape_ex(reinterpret_cast<const void *>(jit_not), 0, 0, 0, { &c }, 1, true, ir::Ty::Bool);
                        }
                        arch::test_zero(cc, reg_of(c));
                        // same fallthrough elision as the fused path
                        // Truthy edge is taken on kNE (non-zero), invert to kE
                        // when the truthy target is the fallthrough.
                        arch::CC::Cond cond = inverted ? arch::CC::kEQ : arch::CC::kNE;
                        bool ft_truthy = fallthrough_opt && t.target0 == fallthrough_bid[bid];
                        bool ft_falsy = fallthrough_opt && t.target1 == fallthrough_bid[bid];
                        ir::BlockId jcc_target = t.target0; // truthy
                        if (ft_truthy && !ft_falsy) {
                            cond = arch::CC::invert(cond);
                            jcc_target = t.target1; // falsy edge takes the jump
                        }
                        arch::jcc(cc, cond, rlabels[jcc_target]);
                        ir::BlockId other = (jcc_target == t.target0) ? t.target1 : t.target0;
                        if (!(fallthrough_opt && other == fallthrough_bid[bid])) {
                            arch::jmp(cc, rlabels[other]);
                        }
                    }
                    if (poll_swapped_bid != ir::InvalidBlock) {
                        rlabels[poll_swapped_bid] = poll_saved_label;
                    }
                } else {
                    // fused return: box the result in a register, pop the frame,
                    // and store the result directly at the popped frame's slot_base
                    arch::Gp rv;
                    if (t.operands.empty() || st.empty() || st.back().ty == ir::Ty::None) {
                        rv = cc.new_gp64("r_ret_none");
                        cc.mov(rv, Imm(static_cast<int64_t>(nb.none_tag)));
                    } else {
                        rv = box_re(st.back());
                    }
                    // Register-frugal (rv + 2 vregs): extra vregs here
                    // have been observed to spill hot-loop values (see
                    // emit_inline_return's comment).
                    Label ret_empty = cc.new_label();
                    arch::Gp ff = cc.new_gp64("r_ret_ff");
                    arch::Gp sc = cc.new_gp64("r_ret_sc");
                    arch::load(cc, ff, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)));
                    arch::sub_imm(cc, ff, static_cast<int>(FrameSize));
                    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)), ff);
                    arch::load(cc, sc, arch::ptr(vm_reg, static_cast<int>(FramesStartOff)));
                    cc.cmp(ff, sc);
                    arch::load(cc, sc, arch::ptr(ff, static_cast<int>(SlotBaseOff))); // flags live
                    arch::jcc(cc, arch::CC::kEQ, ret_empty);
                    arch::shl(cc, sc, sc, 3);
                    arch::load(cc, ff, arch::ptr(vm_reg, static_cast<int>(VMStackStartOff)));
                    arch::add2(cc, ff, sc);
                    arch::store(cc, arch::ptr(ff, 0), rv);
                    arch::add_imm(cc, ff, static_cast<int>(ValSize));
                    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)), ff);
                    cc.ret();
                    cc.bind(ret_empty);
                    // frames now empty (top-level): plain push.
                    arch::load(cc, ff, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)));
                    arch::store(cc, arch::ptr(ff, 0), rv);
                    arch::add_imm(cc, ff, static_cast<int>(ValSize));
                    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)), ff);
                    cc.ret();
                }
                blk_fexpr_out[bid] = std::move(fexpr_cache);
                blk_fexpr_emitted[bid] = 1;
            }
            // Cold slow-path stubs for leaf CallMethod (emitted out-of-line).
            for (auto &stub : call_method_stubs) {
                st.clear();
                cc.bind(stub.slow);
                RE r =
                    escape_ex(reinterpret_cast<const void *>(jit_call_method), 2, stub.method_idx, 0, { &stub.rrecv }, 1, true, stub.rty);
                arch::mov_reg(cc, stub.res, r.reg);
                arch::jmp(cc, stub.done);
            }
            // Cold slow-path stubs for fused DynCmp + Branch (emitted out-of-line so hot edges fall through).
            for (auto &stub : dyn_cmp_stubs) {
                st.clear();
                cc.bind(stub.slow);
                RE fallback = escape_ex(stub.helper, 0, 0, 0, { &stub.ra, &stub.rb }, 2, true, ir::Ty::Bool);
                arch::test_zero(cc, fallback.reg);
                arch::jcc(cc, arch::CC::kNE, rlabels[stub.t0]);
                arch::jmp(cc, rlabels[stub.t1]);
            }
            // Cold slow-path stubs for non-negative 32-bit DynAdd (emitted out-of-line).
            for (auto &stub : dyn_add_stubs) {
                st.clear();
                cc.bind(stub.slow);
                RE r = escape_ex(stub.helper, 0, 0, 0, { &stub.ra, &stub.rb }, 2, true, stub.rty);
                arch::mov_reg(cc, stub.dst, r.reg);
                arch::jmp(cc, stub.done);
            }
            // Cold OOB-none stubs for proven-array LoadIndex (emitted out-of-line).
            for (auto &stub : oob_none_stubs) {
                cc.bind(stub.oob);
                cc.mov(stub.dst, Imm(static_cast<int64_t>(nb.none_tag)));
                arch::jmp(cc, stub.done);
            }
            // Cold slow-path stubs for LoadIndex (emitted out-of-line).
            for (auto &stub : load_index_stubs) {
                st.clear();
                cc.bind(stub.oob);
                cc.mov(stub.dst, Imm(static_cast<int64_t>(nb.none_tag)));
                arch::jmp(cc, stub.done);
                cc.bind(stub.slow);
                RE r = escape_ex(reinterpret_cast<const void *>(jit_get_index), 0, 0, 0, { &stub.ra, &stub.ri }, 2, true, stub.rty);
                arch::mov_reg(cc, stub.dst, r.reg);
                arch::jmp(cc, stub.done);
            }
            // Cold slow-path stubs for StoreIndex (emitted out-of-line).
            for (auto &stub : store_index_stubs) {
                st.clear();
                cc.bind(stub.slow);
                escape_ex(reinterpret_cast<const void *>(jit_set_index), 0, 0, 0, { &stub.ra, &stub.ri, &stub.rv }, 3, true, stub.in_ty);
                if (stub.use_hoist) {
                    arch::Gp rptr = cc.new_gp64("r_si_rptr_ol");
                    arch::mov_reg(cc, rptr, slot_reg[stub.si_slot]);
                    arch::zero_extend_48(cc, rptr);
                    arch::load(cc, hdr_base[stub.si_slot], arch::ptr(rptr, static_cast<int>(ArrayVecStartOff)));
                    arch::load(cc, hdr_size[stub.si_slot], arch::ptr(rptr, static_cast<int>(ArrayVecFinishOff)));
                    arch::sub2(cc, hdr_size[stub.si_slot], hdr_base[stub.si_slot]);
                    arch::shr(cc, hdr_size[stub.si_slot], 3);
                }
                arch::jmp(cc, stub.done);
            }
            // Cold slow-path stubs for inlined leaf global Calls (emitted out-of-line).
            for (auto &stub : inline_call_stubs) {
                st.clear();
                cc.bind(stub.slow);
                std::vector<RE *> aptrs(stub.args.size());
                for (size_t k = 0; k < stub.args.size(); k++) {
                    aptrs[k] = &stub.args[k];
                }
                RE r = escape_ex(
                    nullptr, 3, stub.argc, stub.site_imm, aptrs, static_cast<uint32_t>(aptrs.size()), true, stub.in_ty, stub.hint, &stub.dc
                );
                arch::mov_reg(cc, stub.dst, r.reg);
                arch::jmp(cc, stub.done);
            }
            // Cold slow-path stubs for CallMethod("length") (emitted out-of-line).
            for (auto &stub : length_stubs) {
                st.clear();
                cc.bind(stub.check_str);
                arch::cmp_mem8_imm(
                    cc, arch::ptr8(stub.ptr, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))), Imm(static_cast<int>(tag._string))
                );
                arch::jcc(cc, arch::CC::kNE, stub.slow);
                if (stub.fused_hoist_slot != UINT32_MAX) {
                    cc.mov(hdr_base[stub.fused_hoist_slot], Imm(1));
                }
                arch::load(cc, stub.dst, arch::ptr(stub.ptr, static_cast<int>(StringObjLenOff)));
                if (stub.rty != ir::Ty::Int48) {
                    arch::Gp itag = cc.new_gp64("r_slen_it_ol");
                    arch::nanbox_encode_int(cc, stub.dst, itag);
                }
                arch::jmp(cc, stub.done);
                cc.bind(stub.slow);
                if (stub.fused_hoist_slot != UINT32_MAX) {
                    cc.mov(hdr_base[stub.fused_hoist_slot], Imm(1));
                }
                RE r = escape_ex(reinterpret_cast<const void *>(jit_method_length), 0, 0, 0, { &stub.rrecv }, 1, true, stub.rty);
                arch::mov_reg(cc, stub.dst, r.reg);
                arch::jmp(cc, stub.done);
            }
            // Out-of-line shutdown poll trampolines for single-backedge Branches.
            for (auto &ps : backedge_poll_stubs) {
                cc.bind(ps.first);
                poll_shutdown(ctx);
                arch::jmp(cc, rlabels[ps.second]);
            }
            // guard-failure trampoline. Reached only from the entry tag checks,
            // before any state was modified. This avoids running the whole call.
            if (spec_fail_used) {
                cc.bind(spec_fail);
                InvokeNode *fb_inv;
                (void)vm_arg0(ctx);
                arch::invoke_imm(
                    cc, &fb_inv, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(spec_fallback)), FuncSignature::build<void, void *>()
                );
                fb_inv->set_arg(0, vm_arg_scratch);
                cc.ret();
            }
            cc.bind(ctx.error_bail);
            cc.ret();
            cc.bind(shutdown_requested);
            {
                InvokeNode *invoke;
                (void)vm_arg0(ctx);
                arch::invoke_imm(
                    cc, &invoke, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(jit_poll_shutdown)), FuncSignature::build<void, void *>()
                );
                invoke->set_arg(0, vm_arg_scratch);
            }
            cc.ret();
            cc.end_func();
            if (cc.finalize() != kErrorOk) {
                return { RegTierOutcome::Failed, nullptr };
            }
            size_t sz = code_holder.code_size();
            CompiledFunc fn = nullptr;
            {
                std::lock_guard<std::mutex> lk(jit_runtime_mutex());
                if (this->rt.add(&fn, &code_holder) != kErrorOk || !fn) {
                    return { RegTierOutcome::Failed, nullptr };
                }
                std::string sym = chunk.functions[chunk_idx].name.empty()
                                      ? std::string(spec ? "anon_ir_reg_spec" : "anon_ir_reg")
                                      : chunk.functions[chunk_idx].name + (spec ? "_ir_reg_spec" : "_ir_reg");
                register_gdb_jit_function(this, sym, reinterpret_cast<const void *>(fn), sz);
                perf_jitdump_register(sym, reinterpret_cast<const void *>(fn), sz);
            }
            const char *tier_tag = spec ? " [ir-reg-spec]" : " [ir-reg]";
            jit_dump_asm(
                chunk.functions[chunk_idx].name.empty() ? std::string("<anon>") + tier_tag : chunk.functions[chunk_idx].name + tier_tag,
                asm_logger.data(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(spec_fallback)),
                spec_fallback ? "spec_fallback (general tier)" : nullptr
            );

            report(chunk, chunk_idx, spec ? "OK  [ir-reg spec-param]" : "OK  [ir-reg fast path]");
            return { RegTierOutcome::Ok, fn };
        }
    }
    return { RegTierOutcome::FallThrough, nullptr };
}

static bool can_inline_leaf_fn(
    const nari::bytecode::Chunk &chunk, uint32_t chunk_idx, uint32_t argc, const std::unordered_map<uint32_t, int64_t> &global_const_ints
) {
    if (chunk_idx >= chunk.functions.size() || argc == 0 || argc > 2) {
        return false;
    }
    ir::Func irFuncs;
    if (!ir::build(chunk, chunk_idx, irFuncs) || irFuncs.num_params != argc || irFuncs.num_slots != argc || irFuncs.blocks.size() != 1) {
        return false;
    }
    const ir::Block &b = irFuncs.blocks[0];
    if (!b.phis.empty() || b.insts.size() > 32 || b.terminator == ir::InvalidValue || irFuncs.inst(b.terminator).op != ir::Op::Return ||
        irFuncs.inst(b.terminator).operands.empty()) {
        return false;
    }
    for (ir::ValueId vid : b.insts) {
        const ir::Inst &in = irFuncs.inst(vid);
        switch (in.op) {
            case ir::Op::LoadSlot:
                if (in.imm_u32 >= argc) {
                    return false;
                }
                break;
            case ir::Op::LoadGlobal:
                if (global_const_ints.find(in.imm_u32) == global_const_ints.end()) {
                    return false;
                }
                break;
            case ir::Op::IConst:
            case ir::Op::Pop:
            case ir::Op::Dup:
            case ir::Op::DynAdd:
            case ir::Op::IAdd:
            case ir::Op::DynSub:
            case ir::Op::ISub:
            case ir::Op::DynMul:
            case ir::Op::IMul:
            case ir::Op::DynMod:
            case ir::Op::IMod:
                break;
            default:
                return false;
        }
    }
    return true;
}

static bool emit_leaf_fn_body(
    arch::Compiler &lcc, const nari::bytecode::Chunk &chunk, uint32_t chunk_idx,
    const std::unordered_map<uint32_t, int64_t> &global_const_ints, const arch::Gp *param_regs, uint32_t argc, Label deopt,
    arch::Gp out_ret, bool box_result
) {
    ir::Func irFuncs;
    if (!ir::build(chunk, chunk_idx, irFuncs) || irFuncs.blocks.size() != 1) {
        return false;
    }
    const ir::Block &b = irFuncs.blocks[0];
    struct LVal {
        bool is_const = false;
        int64_t cval = 0;
        arch::Gp reg;
    };
    std::vector<LVal> vst;
    auto to_reg = [&](const LVal &v) -> arch::Gp {
        if (!v.is_const) {
            return v.reg;
        }
        arch::Gp g = lcc.new_gp64("lf_c");
        lcc.mov(g, Imm(v.cval));
        return g;
    };
    auto check_i48 = [&](arch::Gp v) {
        arch::Gp chk = lcc.new_gp64("lf_chk");
        arch::mov_reg(lcc, chk, v);
        arch::sign_extend_48(lcc, chk);
        lcc.cmp(chk, v);
        arch::jcc(lcc, arch::CC::kNE, deopt);
    };
    for (ir::ValueId vid : b.insts) {
        const ir::Inst &in = irFuncs.inst(vid);
        switch (in.op) {
            case ir::Op::LoadSlot:
                vst.push_back({ false, 0, param_regs[in.imm_u32] });
                break;
            case ir::Op::IConst:
                vst.push_back({ true, in.imm_int, {} });
                break;
            case ir::Op::LoadGlobal:
                vst.push_back({ true, global_const_ints.at(in.imm_u32), {} });
                break;
            case ir::Op::Pop:
                if (!vst.empty()) {
                    vst.pop_back();
                }
                break;
            case ir::Op::Dup:
                if (!vst.empty()) {
                    vst.push_back(vst.back());
                }
                break;
            case ir::Op::DynAdd:
            case ir::Op::IAdd: {
                LVal rb = vst.back();
                vst.pop_back();
                LVal ra = vst.back();
                vst.pop_back();
                arch::Gp res = lcc.new_gp64("lf_add");
                if (rb.is_const && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                    arch::lea(lcc, res, to_reg(ra), static_cast<int32_t>(rb.cval));
                } else {
                    arch::add3(lcc, res, to_reg(ra), to_reg(rb));
                }
                check_i48(res);
                vst.push_back({ false, 0, res });
                break;
            }
            case ir::Op::DynSub:
            case ir::Op::ISub: {
                LVal rb = vst.back();
                vst.pop_back();
                LVal ra = vst.back();
                vst.pop_back();
                arch::Gp res = lcc.new_gp64("lf_sub");
                arch::sub3(lcc, res, to_reg(ra), to_reg(rb));
                check_i48(res);
                vst.push_back({ false, 0, res });
                break;
            }
            case ir::Op::DynMul:
            case ir::Op::IMul: {
                LVal rb = vst.back();
                vst.pop_back();
                LVal ra = vst.back();
                vst.pop_back();
                arch::Gp res = lcc.new_gp64("lf_mul");
#if NARI_JIT_ARM64
                arch::Gp va = to_reg(ra);
                arch::Gp vb = to_reg(rb);
                arch::Gp hi = lcc.new_gp64("lf_mhi");
                lcc.smulh(hi, va, vb);
                arch::imul(lcc, res, va, vb);
                arch::Gp sgn = lcc.new_gp64("lf_msgn");
                lcc.asr(sgn, res, Imm(63));
                lcc.cmp(hi, sgn);
                arch::jcc(lcc, arch::CC::kNE, deopt);
#else
                if (rb.is_const && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                    arch::imul_imm(lcc, res, to_reg(ra), rb.cval);
                } else if (ra.is_const && ra.cval >= INT32_MIN && ra.cval <= INT32_MAX) {
                    arch::imul_imm(lcc, res, to_reg(rb), ra.cval);
                } else {
                    arch::imul(lcc, res, to_reg(ra), to_reg(rb));
                }
                lcc.jo(deopt);
#endif
                check_i48(res);
                vst.push_back({ false, 0, res });
                break;
            }
            case ir::Op::DynMod:
            case ir::Op::IMod: {
                LVal rb = vst.back();
                vst.pop_back();
                LVal ra = vst.back();
                vst.pop_back();
                arch::Gp res = lcc.new_gp64("lf_mod");
                if (rb.is_const && rb.cval > 0) {
                    arch::smod_const(lcc, res, to_reg(ra), rb.cval);
                } else {
                    arch::Gp vb = to_reg(rb);
                    arch::test_zero(lcc, vb);
                    arch::jcc(lcc, arch::CC::kEQ, deopt);
                    arch::cmp_imm(lcc, vb, Imm(-1));
                    arch::jcc(lcc, arch::CC::kEQ, deopt);
                    arch::smod_only(lcc, res, to_reg(ra), vb);
                }
                vst.push_back({ false, 0, res });
                break;
            }
            default:
                return false;
        }
    }
    if (vst.empty()) {
        return false;
    }
    arch::mov_reg(lcc, out_ret, to_reg(vst.back()));
    if (box_result) {
        arch::Gp itag = lcc.new_gp64("lf_itag");
        arch::nanbox_encode_int(lcc, out_ret, itag);
    }
    return true;
}

static bool can_inline_leaf_method(const nari::bytecode::Chunk &chunk, uint32_t chunk_idx, const ClassLayout *layout) {
    if (!layout || chunk_idx >= chunk.functions.size()) {
        return false;
    }
    ir::Func irFuncs;
    if (!ir::build(chunk, chunk_idx, irFuncs) || irFuncs.num_params != 0 || irFuncs.num_slots != 0 || irFuncs.blocks.size() != 1) {
        return false;
    }
    const ir::Block &b = irFuncs.blocks[0];
    if (!b.phis.empty() || b.terminator == ir::InvalidValue || irFuncs.inst(b.terminator).op != ir::Op::Return) {
        return false;
    }
    bool has_this = false;
    for (ir::ValueId vid : b.insts) {
        const ir::Inst &in = irFuncs.inst(vid);
        switch (in.op) {
            case ir::Op::LoadThis:
                has_this = true;
                break;
            case ir::Op::LoadProperty:
            case ir::Op::StoreProperty:
                if (in.imm_u32 >= chunk.strings.size() || layout->index.find(chunk.strings[in.imm_u32]) == layout->index.end()) {
                    return false;
                }
                break;
            case ir::Op::DynMul:
            case ir::Op::IMul:
            case ir::Op::DynMod:
            case ir::Op::IMod:
            case ir::Op::DynSub:
            case ir::Op::ISub:
            case ir::Op::LoadGlobal:
            case ir::Op::IConst:
            case ir::Op::NConst:
            case ir::Op::BConst:
            case ir::Op::Pop:
            case ir::Op::Dup:
            case ir::Op::DynAdd:
            case ir::Op::IAdd:
                break;
            default:
                return false;
        }
    }
    return has_this;
}

static bool emit_leaf_method_body(
    arch::Compiler &lcc, const nari::bytecode::Chunk &chunk, uint32_t chunk_idx, const ClassLayout *layout,
    const std::unordered_map<uint32_t, int64_t> &global_const_ints, arch::Gp lvm, arch::Gp linst, Label deopt, arch::Gp out_ret
) {
    auto emit_impl = [&]() -> void * {
        if (!layout || chunk_idx >= chunk.functions.size()) {
            return nullptr;
        }
        ir::Func irFuncs;
        if (!ir::build(chunk, chunk_idx, irFuncs) || irFuncs.num_params != 0 || irFuncs.num_slots != 0 || irFuncs.blocks.size() != 1) {
            return nullptr;
        }
        const ir::Block &b = irFuncs.blocks[0];
        if (!b.phis.empty() || b.terminator == ir::InvalidValue || irFuncs.inst(b.terminator).op != ir::Op::Return) {
            return nullptr;
        }
        const ir::Inst &t = irFuncs.inst(b.terminator);
        bool has_this = false;
        bool has_var_mul = false;
        bool has_const_mod = false;
        bool has_potential_late_deopt = false;
        std::vector<uint32_t> read_fields;
        std::unordered_set<uint32_t> read_fields_seen;
        for (ir::ValueId vid : b.insts) {
            const ir::Inst &in = irFuncs.inst(vid);
            switch (in.op) {
                case ir::Op::LoadThis:
                    has_this = true;
                    break;
                case ir::Op::LoadProperty:
                    if (in.imm_u32 >= chunk.strings.size() || layout->index.find(chunk.strings[in.imm_u32]) == layout->index.end()) {
                        return nullptr;
                    }
                    if (read_fields_seen.insert(in.imm_u32).second) {
                        read_fields.push_back(in.imm_u32);
                    }
                    break;
                case ir::Op::StoreProperty:
                    if (in.imm_u32 >= chunk.strings.size() || layout->index.find(chunk.strings[in.imm_u32]) == layout->index.end()) {
                        return nullptr;
                    }
                    break;
                case ir::Op::DynMul:
                case ir::Op::IMul:
                    if (in.operands.size() == 2) {
                        const ir::Inst &la = irFuncs.inst(in.operands[0]);
                        const ir::Inst &lb = irFuncs.inst(in.operands[1]);
                        if (la.op != ir::Op::IConst && lb.op != ir::Op::IConst) {
                            has_var_mul = true;
                        }
                        if (la.op == ir::Op::DynMul || la.op == ir::Op::IMul || lb.op == ir::Op::DynMul || lb.op == ir::Op::IMul) {
                            has_potential_late_deopt = true;
                        }
                    }
                    break;
                case ir::Op::DynMod:
                case ir::Op::IMod:
                    if (in.operands.size() == 2 && irFuncs.inst(in.operands[1]).op == ir::Op::IConst &&
                        irFuncs.inst(in.operands[1]).imm_int > 0) {
                        has_const_mod = true;
                    } else {
                        has_potential_late_deopt = true;
                    }
                    break;
                case ir::Op::DynSub:
                case ir::Op::ISub:
                    has_potential_late_deopt = true;
                    break;
                case ir::Op::LoadGlobal:
                    if (global_const_ints.find(in.imm_u32) == global_const_ints.end()) {
                        has_potential_late_deopt = true;
                    }
                    break;
                case ir::Op::IConst:
                case ir::Op::NConst:
                case ir::Op::BConst:
                case ir::Op::Pop:
                case ir::Op::Dup:
                case ir::Op::DynAdd:
                case ir::Op::IAdd:
                    break;
                default:
                    return nullptr;
            }
        }
        const uint64_t leaf_fast_max = (has_var_mul && has_const_mod) ? 0x00007FFFULL : 0x007FFFFFULL;
        // When no instruction after unboxing all read fields can deopt, we can
        // pre-unbox all read fields at entry and commit StoreProperty immediately,
        // cutting register pressure and eliminating callee-saved spills.
        const bool immediate_stores = !has_potential_late_deopt && read_fields.size() <= 6;
        if (!has_this) {
            return nullptr;
        }

        arch::Gp lfb = lcc.new_gp64("l_fb");
        arch::load(lcc, lfb, arch::ptr(linst, static_cast<int>(ClassInstanceFieldsStartOff)));
        arch::Gp int_tag_reg = lcc.new_gp64("l_itag_k");
        lcc.mov(int_tag_reg, Imm(static_cast<int64_t>(nb.int_tag)));

        struct LRE {
            enum Kind {
                This,
                IntConst,
                IntReg,
                BoolConst,
                NoneVal,
                BoxedReg
            } kind = NoneVal;
            arch::Gp reg;
            int64_t cval = 0;
            uint32_t from_field = UINT32_MAX;  // if loaded from this.<field>, caches unboxed IntReg back
            bool non_neg = false;              // proven 0 <= value < 2^47
            uint64_t upper_bound = UINT64_MAX; // proven <= upper_bound when non_neg is true
        };
        std::vector<LRE> lst;
        std::unordered_map<uint32_t, LRE> field_val_cache;
        struct BufferedStore {
            uint32_t name_idx;
            int32_t byte_off;
            LRE val;
        };
        std::vector<BufferedStore> buffered_stores;

        auto field_byte_off = [&](uint32_t name_idx) -> int32_t {
            auto it = layout->index.find(chunk.strings[name_idx]);
            return static_cast<int32_t>(it->second * static_cast<size_t>(ValSize));
        };

        constexpr uint64_t kInt48MaxU = (1ULL << 47) - 1;
        auto unbox_int = [&](const LRE &e, arch::Gp &out, bool &out_non_neg, uint64_t &out_upper) -> bool {
            if (e.kind == LRE::IntReg) {
                out = e.reg;
                out_non_neg = e.non_neg;
                out_upper = e.upper_bound;
                return true;
            }
            if (e.kind == LRE::IntConst) {
                out = lcc.new_gp64("l_ic");
                lcc.mov(out, Imm(e.cval));
                out_non_neg = (e.cval >= 0);
                out_upper = e.cval >= 0 ? static_cast<uint64_t>(e.cval) : UINT64_MAX;
                return true;
            }
            if (e.kind == LRE::BoxedReg) {
                // Speculate non-negative Int48 in [0, 2^23 - 1]:
                //   out = e.reg ^ int_tag_reg
                //   if ((uint64_t)out > 0x007FFFFF) goto deopt
                // This combines tag check, non-negativity, range check, and unboxing into 3 instructions
                out = lcc.new_gp64("l_iunbox");
                arch::xor3(lcc, out, e.reg, int_tag_reg);
                arch::cmp_imm(lcc, out, Imm(static_cast<int32_t>(leaf_fast_max)));
                arch::jcc(lcc, arch::CC::kUGT, deopt);
                out_non_neg = true;
                out_upper = leaf_fast_max;
                if (e.from_field != UINT32_MAX) {
                    auto fit = field_val_cache.find(e.from_field);
                    if (fit != field_val_cache.end() && fit->second.kind == LRE::BoxedReg) {
                        LRE unboxed;
                        unboxed.kind = LRE::IntReg;
                        unboxed.reg = out;
                        unboxed.non_neg = true;
                        unboxed.upper_bound = leaf_fast_max;
                        fit->second = unboxed;
                    }
                }
                return true;
            }
            return false;
        };

        auto box_lre = [&](const LRE &e) -> arch::Gp {
            if (e.kind == LRE::BoxedReg) {
                return e.reg;
            }
            arch::Gp g = lcc.new_gp64("l_box");
            if (e.kind == LRE::NoneVal) {
                lcc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
            } else if (e.kind == LRE::BoolConst) {
                lcc.mov(g, Imm(static_cast<int64_t>(nb.bool_tag | (e.cval ? 1ULL : 0ULL))));
            } else if (e.kind == LRE::IntConst) {
                lcc.mov(g, Imm(static_cast<int64_t>(nb.int_tag | (static_cast<uint64_t>(e.cval) & nb.ptr_mask))));
            } else if (e.kind == LRE::IntReg) {
                if (e.non_neg) {
                    arch::or3(lcc, g, e.reg, int_tag_reg);
                } else {
                    arch::mov_reg(lcc, g, e.reg);
                    arch::zero_extend_48(lcc, g);
                    arch::or3(lcc, g, g, int_tag_reg);
                }
            } else {
                lcc.mov(g, Imm(static_cast<int64_t>(nb.none_tag)));
            }
            return g;
        };

        if (immediate_stores) {
            for (uint32_t fidx : read_fields) {
                const int32_t boff = field_byte_off(fidx);
                arch::Gp raw_f = lcc.new_gp64("l_pf_raw");
                arch::load(lcc, raw_f, arch::ptr(lfb, boff));
                arch::Gp out_f = lcc.new_gp64("l_pf_u");
                arch::xor3(lcc, out_f, raw_f, int_tag_reg);
                arch::cmp_imm(lcc, out_f, Imm(static_cast<int32_t>(leaf_fast_max)));
                arch::jcc(lcc, arch::CC::kUGT, deopt);
                LRE e;
                e.kind = LRE::IntReg;
                e.reg = out_f;
                e.non_neg = true;
                e.upper_bound = leaf_fast_max;
                field_val_cache.emplace(fidx, e);
            }
        }

        for (ir::ValueId vid : b.insts) {
            const ir::Inst &in = irFuncs.inst(vid);
            switch (in.op) {
                case ir::Op::LoadThis: {
                    LRE e;
                    e.kind = LRE::This;
                    lst.push_back(e);
                    break;
                }
                case ir::Op::IConst: {
                    LRE e;
                    e.kind = LRE::IntConst;
                    e.cval = in.imm_int;
                    lst.push_back(e);
                    break;
                }
                case ir::Op::BConst: {
                    LRE e;
                    e.kind = LRE::BoolConst;
                    e.cval = in.imm_int;
                    lst.push_back(e);
                    break;
                }
                case ir::Op::NConst: {
                    LRE e;
                    e.kind = LRE::NoneVal;
                    lst.push_back(e);
                    break;
                }
                case ir::Op::Pop:
                    if (lst.empty()) {
                        return nullptr;
                    }
                    lst.pop_back();
                    break;
                case ir::Op::Dup:
                    if (lst.empty()) {
                        return nullptr;
                    }
                    lst.push_back(lst.back());
                    break;
                case ir::Op::LoadGlobal: {
                    const uint32_t name_idx = in.imm_u32;
                    auto cit = global_const_ints.find(name_idx);
                    if (cit != global_const_ints.end()) {
                        LRE e;
                        e.kind = LRE::IntConst;
                        e.cval = cit->second;
                        lst.push_back(e);
                        break;
                    }
                    arch::Gp vaddr = lcc.new_gp64("l_lg_va");
                    arch::Gp vfin = lcc.new_gp64("l_lg_vf");
                    arch::load(lcc, vaddr, arch::ptr(lvm, static_cast<int>(VMGlobalCacheValidStartOff)));
                    arch::load(lcc, vfin, arch::ptr(lvm, static_cast<int>(VMGlobalCacheValidFinishOff)));
                    arch::add_imm(lcc, vaddr, static_cast<int64_t>(name_idx));
                    lcc.cmp(vaddr, vfin);
                    arch::jcc(lcc, arch::CC::kUGE, deopt);
                    arch::Gp valid = lcc.new_gp64("l_lg_ok");
                    arch::load8_zx(lcc, valid, arch::ptr8(vaddr, 0));
                    arch::test_zero(lcc, valid);
                    arch::jcc(lcc, arch::CC::kEQ, deopt);
                    arch::Gp cstart = lcc.new_gp64("l_lg_cs");
                    arch::load(lcc, cstart, arch::ptr(lvm, static_cast<int>(VMGlobalCacheStartOff)));
                    arch::Gp g = lcc.new_gp64("l_lg_v");
                    const int64_t cache_off = static_cast<int64_t>(name_idx) * static_cast<int64_t>(ValSize);
                    if (cache_off >= INT32_MIN && cache_off <= INT32_MAX) {
                        arch::load(lcc, g, arch::ptr(cstart, static_cast<int>(cache_off)));
                    } else {
                        arch::add_imm(lcc, cstart, cache_off);
                        arch::load(lcc, g, arch::ptr(cstart, 0));
                    }
                    LRE e;
                    e.kind = LRE::BoxedReg;
                    e.reg = g;
                    lst.push_back(e);
                    break;
                }
                case ir::Op::LoadProperty: {
                    if (lst.empty() || lst.back().kind != LRE::This) {
                        return nullptr;
                    }
                    lst.pop_back();
                    const uint32_t name_idx = in.imm_u32;
                    auto fit = field_val_cache.find(name_idx);
                    if (fit != field_val_cache.end()) {
                        lst.push_back(fit->second);
                        break;
                    }
                    const int32_t boff = field_byte_off(name_idx);
                    arch::Gp g = lcc.new_gp64("l_fval");
                    arch::load(lcc, g, arch::ptr(lfb, boff));
                    LRE e;
                    e.kind = LRE::BoxedReg;
                    e.reg = g;
                    e.from_field = name_idx;
                    field_val_cache.emplace(name_idx, e);
                    lst.push_back(e);
                    break;
                }
                case ir::Op::StoreProperty: {
                    if (lst.size() < 2) {
                        return nullptr;
                    }
                    LRE rval = lst.back();
                    lst.pop_back();
                    LRE robj = lst.back();
                    lst.pop_back();
                    if (robj.kind != LRE::This || rval.kind == LRE::This) {
                        return nullptr;
                    }
                    const uint32_t name_idx = in.imm_u32;
                    const int32_t boff = field_byte_off(name_idx);
                    if (immediate_stores) {
                        arch::Gp bval = box_lre(rval);
                        arch::store(lcc, arch::ptr(lfb, boff), bval);
                    } else {
                        bool updated = false;
                        for (auto &bs : buffered_stores) {
                            if (bs.name_idx == name_idx) {
                                bs.val = rval;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) {
                            buffered_stores.push_back({ name_idx, boff, rval });
                        }
                    }
                    field_val_cache[name_idx] = rval;
                    lst.push_back(rval);
                    break;
                }
                case ir::Op::DynAdd:
                case ir::Op::IAdd:
                case ir::Op::DynSub:
                case ir::Op::ISub: {
                    if (lst.size() < 2) {
                        return nullptr;
                    }
                    LRE rb = lst.back();
                    lst.pop_back();
                    LRE ra = lst.back();
                    lst.pop_back();
                    const bool is_add = in.op == ir::Op::DynAdd || in.op == ir::Op::IAdd;
                    arch::Gp va;
                    bool a_nn = false;
                    uint64_t a_up = UINT64_MAX;
                    if (!unbox_int(ra, va, a_nn, a_up)) {
                        return nullptr;
                    }
                    bool b_nn = false;
                    uint64_t b_up = UINT64_MAX;
                    arch::Gp res = lcc.new_gp64("l_add");
                    if (rb.kind == LRE::IntConst && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                        b_nn = (rb.cval >= 0);
                        b_up = b_nn ? static_cast<uint64_t>(rb.cval) : UINT64_MAX;
                        if (is_add) {
                            arch::lea(lcc, res, va, rb.cval);
                        } else {
                            arch::mov_reg(lcc, res, va);
                            arch::sub_imm(lcc, res, rb.cval);
                        }
                    } else {
                        arch::Gp vb;
                        if (!unbox_int(rb, vb, b_nn, b_up)) {
                            return nullptr;
                        }
                        arch::mov_reg(lcc, res, va);
                        if (is_add) {
                            arch::add2(lcc, res, vb);
                        } else {
                            arch::sub2(lcc, res, vb);
                        }
                    }
                    const bool res_nn = is_add && a_nn && b_nn;
                    uint64_t res_up = UINT64_MAX;
                    if (res_nn && a_up <= kInt48MaxU && b_up <= kInt48MaxU - a_up) {
                        res_up = a_up + b_up; // statically proven in [0, Int48Max]
                    } else if (res_nn) {
                        arch::Gp chk = lcc.new_gp64("l_achk");
                        arch::mov_reg(lcc, chk, res);
                        arch::shr(lcc, chk, 47);
                        arch::test_zero(lcc, chk);
                        arch::jcc(lcc, arch::CC::kNE, deopt);
                        res_up = kInt48MaxU;
                    } else {
                        arch::Gp chk = lcc.new_gp64("l_achk");
                        arch::mov_reg(lcc, chk, res);
                        arch::sign_extend_48(lcc, chk);
                        lcc.cmp(chk, res);
                        arch::jcc(lcc, arch::CC::kNE, deopt);
                    }
                    LRE out;
                    out.kind = LRE::IntReg;
                    out.reg = res;
                    out.non_neg = res_nn;
                    out.upper_bound = res_up;
                    lst.push_back(out);
                    break;
                }
                case ir::Op::DynMul:
                case ir::Op::IMul: {
                    if (lst.size() < 2) {
                        return nullptr;
                    }
                    LRE rb = lst.back();
                    lst.pop_back();
                    LRE ra = lst.back();
                    lst.pop_back();
                    arch::Gp va;
                    bool a_nn = false;
                    uint64_t a_up = UINT64_MAX;
                    if (!unbox_int(ra, va, a_nn, a_up)) {
                        return nullptr;
                    }
                    bool b_nn = false;
                    uint64_t b_up = UINT64_MAX;
                    arch::Gp res = lcc.new_gp64("l_mul");
                    if (rb.kind == LRE::IntConst && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                        b_nn = (rb.cval >= 0);
                        b_up = b_nn ? static_cast<uint64_t>(rb.cval) : UINT64_MAX;
                    }
                    const bool res_nn = a_nn && b_nn;
                    const bool static_safe = res_nn && a_up <= kInt48MaxU && b_up <= kInt48MaxU && (b_up == 0 || a_up <= kInt48MaxU / b_up);
                    const bool no_64_overflow = res_nn && a_up <= 0xFFFFFFFFULL && b_up <= 0xFFFFFFFFULL;
#if NARI_JIT_ARM64
                    arch::Gp vb;
                    if (!unbox_int(rb, vb, b_nn, b_up)) {
                        return nullptr;
                    }
                    if (!static_safe && !no_64_overflow) {
                        arch::Gp high = lcc.new_gp64("l_mhi");
                        lcc.smulh(high, va, vb);
                        arch::imul(lcc, res, va, vb);
                        arch::Gp sign = lcc.new_gp64("l_msgn");
                        lcc.asr(sign, res, Imm(63));
                        lcc.cmp(high, sign);
                        arch::jcc(lcc, arch::CC::kNE, deopt);
                    } else {
                        arch::imul(lcc, res, va, vb);
                    }
#else
                    if (rb.kind == LRE::IntConst && rb.cval >= INT32_MIN && rb.cval <= INT32_MAX) {
                        arch::imul_imm(lcc, res, va, rb.cval);
                    } else {
                        arch::Gp vb;
                        if (!unbox_int(rb, vb, b_nn, b_up)) {
                            return nullptr;
                        }
                        arch::imul(lcc, res, va, vb);
                    }
                    const bool res_nn2 = a_nn && b_nn;
                    const bool static_safe2 =
                        res_nn2 && a_up <= kInt48MaxU && b_up <= kInt48MaxU && (b_up == 0 || a_up <= kInt48MaxU / b_up);
                    const bool no_64_overflow2 = res_nn2 && a_up <= 0xFFFFFFFFULL && b_up <= 0xFFFFFFFFULL;
                    if (!static_safe2 && !no_64_overflow2) {
                        lcc.jo(deopt);
                    }
#endif
                    const bool final_nn = a_nn && b_nn;
                    const bool final_safe =
                        final_nn && a_up <= kInt48MaxU && b_up <= kInt48MaxU && (b_up == 0 || a_up <= kInt48MaxU / b_up);
                    uint64_t res_up = UINT64_MAX;
                    if (final_safe) {
                        res_up = a_up * b_up;
                    } else if (final_nn) {
                        arch::Gp chk = lcc.new_gp64("l_mchk");
                        arch::mov_reg(lcc, chk, res);
                        arch::shr(lcc, chk, 47);
                        arch::test_zero(lcc, chk);
                        arch::jcc(lcc, arch::CC::kNE, deopt);
                        res_up = kInt48MaxU;
                    } else {
                        arch::Gp chk = lcc.new_gp64("l_mchk");
                        arch::mov_reg(lcc, chk, res);
                        arch::sign_extend_48(lcc, chk);
                        lcc.cmp(chk, res);
                        arch::jcc(lcc, arch::CC::kNE, deopt);
                    }
                    LRE out;
                    out.kind = LRE::IntReg;
                    out.reg = res;
                    out.non_neg = final_nn;
                    out.upper_bound = res_up;
                    lst.push_back(out);
                    break;
                }
                case ir::Op::DynMod:
                case ir::Op::IMod: {
                    if (lst.size() < 2) {
                        return nullptr;
                    }
                    LRE rb = lst.back();
                    lst.pop_back();
                    LRE ra = lst.back();
                    lst.pop_back();
                    arch::Gp va;
                    bool a_nn = false;
                    uint64_t a_up = UINT64_MAX;
                    if (!unbox_int(ra, va, a_nn, a_up)) {
                        return nullptr;
                    }
                    arch::Gp res = lcc.new_gp64("l_mod");
                    uint64_t res_up = UINT64_MAX;
                    if (rb.kind == LRE::IntConst && rb.cval > 0) {
                        if (a_nn) {
                            arch::smod_const_nonneg(lcc, res, va, rb.cval, a_up);
                            res_up = static_cast<uint64_t>(rb.cval - 1);
                        } else {
                            arch::smod_const(lcc, res, va, rb.cval);
                        }
                    } else {
                        arch::Gp vb;
                        bool b_nn = false;
                        uint64_t b_up = UINT64_MAX;
                        if (!unbox_int(rb, vb, b_nn, b_up)) {
                            return nullptr;
                        }
                        arch::test_zero(lcc, vb);
                        arch::jcc(lcc, arch::CC::kEQ, deopt);
                        arch::cmp_imm(lcc, vb, Imm(-1));
                        arch::jcc(lcc, arch::CC::kEQ, deopt);
                        arch::smod_only(lcc, res, va, vb);
                    }
                    LRE out;
                    out.kind = LRE::IntReg;
                    out.reg = res;
                    out.non_neg = a_nn;
                    out.upper_bound = res_up;
                    lst.push_back(out);
                    break;
                }
                default:
                    return nullptr;
            }
        }

        // All guards passed!
        for (const auto &bs : buffered_stores) {
            arch::Gp bval = box_lre(bs.val);
            arch::store(lcc, arch::ptr(lfb, bs.byte_off), bval);
        }
        if (t.operands.empty() || lst.empty() || lst.back().kind == LRE::NoneVal) {
            lcc.mov(out_ret, Imm(static_cast<int64_t>(nb.none_tag)));
        } else if (lst.back().kind == LRE::This) {
            return nullptr;
        } else {
            arch::mov_reg(lcc, out_ret, box_lre(lst.back()));
        }
        return reinterpret_cast<void *>(1);
    };
    return emit_impl() != nullptr;
}

nari::bytecode::LeafMethodFn
AsmJITMethodCompiler::compile_leaf_method_for_layout(const nari::bytecode::Chunk &chunk, uint32_t chunk_idx, const ClassLayout *layout) {
    if (!can_inline_leaf_method(chunk, chunk_idx, layout)) {
        return nullptr;
    }
    CodeHolder leaf_code;
    leaf_code.init(this->rt.environment(), this->rt.cpu_features());
    arch::Compiler lcc(&leaf_code);
    FuncNode *fn_node = lcc.add_func(FuncSignature::build<uint64_t, void *, void *>());
    arch::Gp lvm = lcc.new_gp64("l_vm");
    arch::Gp linst = lcc.new_gp64("l_inst");
    fn_node->set_arg(0, lvm);
    fn_node->set_arg(1, linst);

    Label deopt = lcc.new_label();
    arch::Gp ret_reg = lcc.new_gp64("l_ret");
    if (!emit_leaf_method_body(lcc, chunk, chunk_idx, layout, this->global_const_ints, lvm, linst, deopt, ret_reg)) {
        return nullptr;
    }
    lcc.ret(ret_reg);

    lcc.bind(deopt);
    arch::Gp dret = lcc.new_gp64("l_dret");
    lcc.mov(dret, Imm(static_cast<int64_t>(nari::bytecode::kLeafDeoptSentinel)));
    lcc.ret(dret);

    lcc.end_func();
    if (lcc.finalize() != kErrorOk) {
        return nullptr;
    }
    nari::bytecode::LeafMethodFn lfn = nullptr;
    {
        std::lock_guard<std::mutex> lk(jit_runtime_mutex());
        if (this->rt.add(&lfn, &leaf_code) != kErrorOk || !lfn) {
            return nullptr;
        }
    }
    return lfn;
}

} // namespace jit
} // namespace nari

#endif // !DISABLE_JIT
