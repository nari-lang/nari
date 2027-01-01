#ifndef DISABLE_JIT

#include "aot/llvm_emitter.h"
#include "aot/aot_abi.h"
#include "aot/llvm_emitter_internal.h"
#include "core_types.h"
#include "jit/abi.h"
#include "jit/ir_build.h"
#include "runtime.h"
#include "text_builder.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <unordered_map>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {

const char *aot_global_builtin_thunk_for_name(const std::string &name) {
#define NARI_AOT_BUILTIN_THUNK_NAME(bname, method)                                                                                                             \
    if (name == bname)                                                                                                                                         \
        return "nari_aot_bg_" #method;
    BUILTIN_FUNCTIONS(NARI_AOT_BUILTIN_THUNK_NAME)
#undef NARI_AOT_BUILTIN_THUNK_NAME
    return nullptr;
}

using namespace detail;

bool LlvmModuleEmitter::emit_function(
    const Chunk &chunk,
    uint32_t chunk_idx,
    const Func &f_main,
    const std::vector<Ty> &slot_types_main,
    const GlobalIntMap &global_const_ints,
    const ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> &leaf_methods_by_name,
    const std::unordered_set<uint32_t> &fast_call_funcs,
    const std::unordered_set<uint32_t> &int48_param_fast_funcs,
    const Func *fast_ir_override,
    const std::vector<Ty> *fast_slot_types_override,
    const AotMethodIndices &methods,
    const std::string &symbol,
    uint32_t *out_required_slots
) {
    if (chunk_idx >= chunk.functions.size()) {
        return false;
    }
    const FunctionMeta &fm = chunk.functions[chunk_idx];

    auto emit_variant = [&](const Func &f, const std::vector<Ty> &slot_types, bool is_fast_call, bool raw_int48_params) -> bool {
        if (f.blocks.empty() || f.entry == InvalidBlock || !f.meta) {
            return false;
        }
        const uint32_t orig_slots = f.num_slots;

        FunctionPrep prep = analyze_function_variant(
            chunk,
            fm,
            f,
            slot_types,
            global_const_ints,
            immutable_global_funcs,
            fast_call_funcs,
            methods,
            leaf_methods_by_name,
            orig_slots,
            raw_int48_params,
            obj_site_id_,
            module_globals_
        );
        const auto &prepared_delegate_slots = prep.delegate_info.slots;
        auto &prepared_delegate_trap_fn = prep.delegate_info.trap_fn;
        const auto &delegate_prepare_vids = prep.delegate_info.prepare_vids;
        auto &gc_root_slot = prep.gc_root_slot;
        auto &def_blk = prep.def_blk;
        auto &clear_gc_roots_after = prep.clear_gc_roots_after;
        uint32_t num_slots = prep.num_slots;
        if (!is_fast_call && out_required_slots) {
            *out_required_slots = num_slots;
        }
        const uint32_t reserve_slots = num_slots + 64;
        auto &slot_in_alloca = prep.slot_in_alloca;
        auto &slot_wt_alloca = prep.slot_wt_alloca;
        auto &slot_alloca_ty = prep.slot_alloca_ty;
        auto &slot_unboxed_arr = prep.slot_unboxed_arr;
        auto &slot_ua_is_boxed = prep.slot_ua_is_boxed;
        auto &slot_ua_is_i32 = prep.slot_ua_is_i32;
        auto &make_array_ua_slot = prep.make_array_ua_slot;
        auto &const_int_arr_global = prep.const_int_arr_global;
        bool &has_unboxed_arr = prep.has_unboxed_arr;
        auto &flat2d_infos = prep.flat2d_infos;
        auto &flat2d_adj_map = prep.flat2d_adj_map;
        auto &flat2d_row_map = prep.flat2d_row_map;
        auto &flat2d_view_map = prep.flat2d_view_map;
        auto &flat2d_ma_adj = prep.flat2d_ma_adj;
        auto &flat2d_ma_row = prep.flat2d_ma_row;
        auto &flat2d_li_view = prep.flat2d_li_view;
        auto &ua_filled_min_len = prep.ua_filled_min_len;
        auto &slot_from_f2d_lt = prep.slot_from_f2d_lt;
        auto &slot_stack_str = prep.slot_stack_str;
        auto &slot_stack_split = prep.slot_stack_split;
        auto &slot_str_slice = prep.slot_str_slice;
        auto &strconcat_stack_slot = prep.strconcat_stack_slot;
        auto &split_stack_slot = prep.split_stack_slot;
        auto &loadidx_slice_slot = prep.loadidx_slice_slot;
        auto &aot_short_loop = prep.aot_short_loop;
        auto &aot_unroll_loop = prep.aot_unroll_loop;
        auto &flat2d_inbounds_loads = prep.flat2d_inbounds_loads;
        auto ua_check_type_satisfied = [&](uint32_t type_idx, bool int_elements) -> bool {
            if (type_idx >= chunk.strings.size()) {
                return false;
            }
            const std::string &tn = chunk.strings[type_idx];
            if (tn == "any" || tn == "unknown" || tn == "array" || tn == "Array" || tn == "any[]") {
                return true;
            }
            if (!int_elements) {
                return false;
            }
            auto accepts_int = [](const std::string &base) {
                return base == "int" || base == "number" || base == "float" || base == "any" || base == "unknown";
            };
            if (tn.size() > 2 && tn.compare(tn.size() - 2, 2, "[]") == 0) {
                return accepts_int(tn.substr(0, tn.size() - 2));
            }
            if (tn.size() > 7 && tn.compare(0, 6, "Array<") == 0 && tn.back() == '>') {
                return accepts_int(tn.substr(6, tn.size() - 7));
            }
            return false;
        };
        auto ua_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = make_array_ua_slot.find(v);
            if (mit != make_array_ua_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_unboxed_arr[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };
        auto emit_ua_cleanup = [&]() {
            if (has_unboxed_arr) {
                for (uint32_t s = 0; s < orig_slots; ++s) {
                    if (!slot_unboxed_arr[s] || const_int_arr_global.count(s)) {
                        continue;
                    }
                    std::string p = tmp("uafp");
                    line("  " + p + " = load ptr, ptr %uap_" + std::to_string(s));
                    line("  call void @aot_ua_free(ptr " + p + ", ptr %uas_" + std::to_string(s) + ")");
                }
            }
            for (const auto &fi : flat2d_infos) {
                std::string p = tmp("f2fp");
                line("  " + p + " = load ptr, ptr %f2p_" + std::to_string(fi.adj_slot));
                line("  call void @free(ptr " + p + ")");
            }
        };
        auto sstr_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = strconcat_stack_slot.find(v);
            if (mit != strconcat_stack_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_stack_str[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };
        auto ssplit_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = split_stack_slot.find(v);
            if (mit != split_stack_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_stack_split[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };
        auto sslice_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = loadidx_slice_slot.find(v);
            if (mit != loadidx_slice_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_str_slice[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };
        std::vector<int8_t> scalar_memo(f.insts.size(), -1);
        std::function<bool(ValueId, int)> is_provably_scalar = [&](ValueId v, int depth) -> bool {
            if (v == InvalidValue || static_cast<size_t>(v) >= f.insts.size() || depth > 8) {
                return false;
            }
            if (scalar_memo[v] != -1) {
                return scalar_memo[v] == 1;
            }
            const Inst &in = f.inst(v);
            bool res = false;
            if (in.type == Ty::Int48 || in.type == Ty::Float || in.type == Ty::Bool || in.type == Ty::None || in.type == Ty::Number) {
                res = true;
            } else if (in.op == Op::Dup && in.operands.size() == 1) {
                res = is_provably_scalar(in.operands[0], depth + 1);
            } else if (in.op == Op::LoadIndex && in.operands.size() >= 2 && ua_slot_of(in.operands[0]) >= 0) {
                res = true;
            } else if ((in.op == Op::DynAdd || in.op == Op::DynSub || in.op == Op::DynMul || in.op == Op::DynMod || in.op == Op::DynDiv) &&
                       in.operands.size() == 2) {
                res = is_provably_scalar(in.operands[0], depth + 1) && is_provably_scalar(in.operands[1], depth + 1);
            } else if (in.op == Op::CheckType && in.operands.size() == 1 && in.imm_u32 < chunk.strings.size()) {
                const std::string &tn = chunk.strings[in.imm_u32];
                if (tn == "int" || tn == "float" || tn == "number" || tn == "bool" || tn == "null") {
                    res = is_provably_scalar(in.operands[0], depth + 1);
                }
            }
            scalar_memo[v] = res ? 1 : 0;
            return res;
        };

        std::unordered_map<BlockId, std::string> unroll_loop_md;
        for (BlockId hb_id = 0; hb_id < static_cast<BlockId>(f.blocks.size()); ++hb_id) {
            if (aot_unroll_loop[hb_id] != 0) {
                std::string md_id = "!" + std::to_string(100 + obj_site_id_++);
                const char *hint = (aot_unroll_loop[hb_id] == 1) ? "!10" : "!11";
                module_globals_.push_back(md_id + " = distinct !{" + md_id + ", " + hint + "}");
                unroll_loop_md[hb_id] = md_id;
            }
        }

        std::vector<bool> skip_load_global = find_skippable_load_globals(chunk, f, immutable_global_funcs, fast_call_funcs, methods.frozen_global_builtins);
        // Track LLVM value name for each ValueId.
        std::vector<std::string> vname(f.insts.size());
        std::vector<std::string> ua_raw_i64(f.insts.size());
        std::unordered_map<uint32_t, std::string> block_ua_raw;

        auto get_val = [&](ValueId vid) -> std::string {
            if (vid < 0 || static_cast<size_t>(vid) >= vname.size()) {
                return std::to_string(nb.none_tag);
            }
            if (vname[vid].empty()) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::IConst) {
                    return std::to_string(in.imm_int);
                }
                if (in.op == Op::FConst) {
                    return fmt_double_hex(in.imm_float);
                }
                if (in.op == Op::BConst) {
                    return in.imm_int ? "true" : "false";
                }
                if (in.op == Op::NConst) {
                    return std::to_string(nb.none_tag);
                }
                return std::to_string(nb.none_tag);
            }
            return vname[vid];
        };

        auto as_boxed = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Int48) {
                std::string r = tmp("bi");
                line("  " + r + " = call i64 @nb_box_int(i64 " + v + ")");
                return r;
            }
            if (ty == Ty::Float) {
                std::string r = tmp("bf");
                line("  " + r + " = call i64 @nb_box_float(double " + v + ")");
                return r;
            }
            if (ty == Ty::Bool) {
                std::string r = tmp("bb");
                line("  " + r + " = call i64 @nb_box_bool(i1 " + v + ")");
                return r;
            }
            return v;
        };

        auto as_i64 = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Int48) {
                return v;
            }
            if (ty == Ty::Float) {
                std::string r = tmp("f2i");
                line("  " + r + " = fptosi double " + v + " to i64");
                return r;
            }
            if (ty == Ty::Bool) {
                std::string r = tmp("b2i");
                line("  " + r + " = zext i1 " + v + " to i64");
                return r;
            }
            std::string r = tmp("ui");
            line("  " + r + " = call i64 @nb_unbox_int(i64 " + v + ")");
            return r;
        };

        auto as_f64 = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Float) {
                return v;
            }
            if (ty == Ty::Int48) {
                std::string r = tmp("i2f");
                line("  " + r + " = sitofp i64 " + v + " to double");
                return r;
            }
            std::string r = tmp("uf");
            line("  " + r + " = call double @nb_to_double(i64 " + v + ")");
            return r;
        };

        auto as_i1 = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Bool) {
                return v;
            }
            if (ty == Ty::Int48) {
                std::string r = tmp("i2b");
                line("  " + r + " = icmp ne i64 " + v + ", 0");
                return r;
            }
            if (ty == Ty::None) {
                return "false";
            }
            std::string r = tmp("tr");
            line("  " + r + " = call i1 @nb_is_truthy(ptr %vm, i64 " + v + ")");
            return r;
        };

        auto convert_from_boxed = [&](const std::string &boxed, Ty dst_ty) -> std::string {
            if (dst_ty == Ty::Int48) {
                std::string r = tmp("u");
                line("  " + r + " = call i64 @nb_unbox_int(i64 " + boxed + ")");
                return r;
            }
            if (dst_ty == Ty::Float) {
                std::string r = tmp("uf");
                line("  " + r + " = call double @nb_to_double(i64 " + boxed + ")");
                return r;
            }
            if (dst_ty == Ty::Bool) {
                std::string r = tmp("ub");
                line("  " + r + " = call i1 @nb_is_truthy(ptr %vm, i64 " + boxed + ")");
                return r;
            }
            return boxed;
        };

        auto emit_check_bail = [&]() {
            std::string bp = tmp("bp");
            std::string bv = tmp("bv");
            std::string bc = tmp("bc");
            std::string ok_lbl = "ok_" + std::to_string(tmp_id_++);
            line("  " + bp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
            line("  " + bv + " = load i8, ptr " + bp);
            line("  " + bc + " = icmp ne i8 " + bv + ", 0");
            line("  br i1 " + bc + ", label %error_bail, label %" + ok_lbl + ", !prof !8");
            line(ok_lbl + ":");
        };

        // check if a fast-call function can skip the VM stack
        bool can_fast_no_stack = true;
        if (can_fast_no_stack) {
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (!slot_in_alloca[s] && !slot_wt_alloca[s]) {
                    can_fast_no_stack = false;
                    break;
                }
            }
        }
        if (can_fast_no_stack) {
            for (const Inst &in : f.insts) {
                switch (in.op) {
                    case Op::MakeObject:
                    case Op::MakeArray:
                    case Op::ArrayPush:
                    case Op::ArraySpread:
                    case Op::ObjectSpread:
                    case Op::ObjectSet:
                    case Op::MakeClosure:
                    case Op::NewInstance:
                    case Op::StrConcat:
                    case Op::StrConcatN:
                    case Op::StrAppendSlot:
                    case Op::StrAppendGlobal:
                    case Op::SubstrToNumber:
                    case Op::FormatValue:
                    case Op::MakeKvPairs:
                    case Op::CallSpread:
                    case Op::StoreGlobal:
                    case Op::StoreProperty:
                        can_fast_no_stack = false;
                        break;
                    case Op::IterArray: {
                        // safe in fast_no_stack when iterating param 0 and no other param is loaded
                        bool iter_safe = false;
                        if (is_fast_call && num_slots == orig_slots && in.operands.size() == 1 && !f.blocks.empty()) {
                            const Inst &oi = f.inst(in.operands[0]);
                            if (oi.op == Op::LoadSlot && oi.imm_u32 < f.num_params) {
                                const uint32_t ps = oi.imm_u32;
                                bool in_b0 = false;
                                for (ValueId bvid : f.blocks[0].insts) {
                                    if (&f.inst(bvid) == &in) {
                                        in_b0 = true;
                                        break;
                                    }
                                }
                                if (in_b0) {
                                    bool other_param_used = false;
                                    for (const Block &cb : f.blocks) {
                                        for (ValueId cvid : cb.insts) {
                                            const Inst &ci = f.inst(cvid);
                                            if (ci.op == Op::LoadSlot && ci.imm_u32 < f.num_params && ci.imm_u32 != ps) {
                                                other_param_used = true;
                                                break;
                                            }
                                        }
                                        if (other_param_used) {
                                            break;
                                        }
                                    }
                                    if (!other_param_used) {
                                        iter_safe = true;
                                    }
                                }
                            }
                        }
                        if (!iter_safe) {
                            can_fast_no_stack = false;
                        }
                        break;
                    }
                    case Op::StoreIndex: {
                        // only safe in fast_no_stack when no GC roots are live across it
                        if (num_slots != orig_slots) {
                            can_fast_no_stack = false;
                        } else {
                            bool tail_safe = false;
                            for (const Block &tb : f.blocks) {
                                for (size_t ti = 0; ti < tb.insts.size(); ++ti) {
                                    if (&f.inst(tb.insts[ti]) == &in) {
                                        // must be the last instruction before Return, ignoring Pop
                                        bool only_pop_after = true;
                                        for (size_t tj = ti + 1; tj < tb.insts.size(); ++tj) {
                                            const Op top = f.inst(tb.insts[tj]).op;
                                            if (top != Op::Pop && top != Op::CheckType && top != Op::NConst) {
                                                only_pop_after = false;
                                                break;
                                            }
                                        }
                                        if (only_pop_after && tb.terminator != InvalidValue && f.inst(tb.terminator).op == Op::Return) {
                                            tail_safe = true;
                                        }
                                    }
                                }
                            }
                            if (!tail_safe) {
                                can_fast_no_stack = false;
                            }
                        }
                        break;
                    }
                    case Op::Call: {
                        if (in.operands.empty() || in.operands.size() != in.imm_u32 + 1) {
                            can_fast_no_stack = false;
                        } else {
                            const Inst &cin = f.inst(in.operands[0]);
                            if (cin.op != Op::LoadGlobal) {
                                can_fast_no_stack = false;
                            } else {
                                auto fit = immutable_global_funcs.find(cin.imm_u32);
                                if (fit == immutable_global_funcs.end() || fit->second != chunk_idx || chunk.functions[fit->second].param_count != in.imm_u32) {
                                    can_fast_no_stack = false;
                                }
                            }
                        }
                        break;
                    }
                    case Op::CallMethod: {
                        if (in.imm_u32 == methods.length_method_idx || in.imm_u32 == methods.char_code_at_idx) {
                            break;
                        }
                        if (in.imm_u32 == methods.has_key_idx && num_slots == orig_slots) {
                            bool tail_safe = false;
                            for (const Block &tb : f.blocks) {
                                for (size_t ti = 0; ti < tb.insts.size(); ++ti) {
                                    if (&f.inst(tb.insts[ti]) == &in) {
                                        bool only_trivial_after = true;
                                        for (size_t tj = ti + 1; tj < tb.insts.size(); ++tj) {
                                            const Op top = f.inst(tb.insts[tj]).op;
                                            if (top != Op::Pop && top != Op::CheckType) {
                                                only_trivial_after = false;
                                                break;
                                            }
                                        }
                                        if (only_trivial_after && tb.terminator != InvalidValue && f.inst(tb.terminator).op == Op::Return) {
                                            tail_safe = true;
                                        }
                                    }
                                }
                            }
                            if (tail_safe) {
                                break;
                            }
                        }
                        can_fast_no_stack = false;
                        break;
                    }
                    default:
                        break;
                }
                if (!can_fast_no_stack) {
                    break;
                }
            }
        }

        const bool fast_no_stack = is_fast_call && can_fast_no_stack;
        // start compacted GC root slots at 0 when all locals live in allocas
        bool compact_fast_gc_slots = false;
        if (is_fast_call && !fast_no_stack && orig_slots > 0) {
            bool all_orig_in_alloca = true;
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (!slot_in_alloca[s] && !slot_unboxed_arr[s]) {
                    all_orig_in_alloca = false;
                    break;
                }
            }
            if (all_orig_in_alloca) {
                uint32_t compact_slots = 0;
                std::unordered_map<uint32_t, uint32_t> remap;
                for (size_t v = 0; v < gc_root_slot.size(); ++v) {
                    if (gc_root_slot[v] != UINT32_MAX) {
                        auto it = remap.find(gc_root_slot[v]);
                        if (it == remap.end()) {
                            uint32_t ns = compact_slots++;
                            remap[gc_root_slot[v]] = ns;
                            gc_root_slot[v] = ns;
                        } else {
                            gc_root_slot[v] = it->second;
                        }
                    }
                }
                for (auto &vec : clear_gc_roots_after) {
                    for (uint32_t &s : vec) {
                        auto it = remap.find(s);
                        if (it != remap.end()) {
                            s = it->second;
                        }
                    }
                }
                num_slots = compact_slots;
                compact_fast_gc_slots = true;
            }
        }
        // lazily push a single short-lived GC root only while it is live
        bool lazy_1slot_gc = false;
        if (compact_fast_gc_slots && num_slots == 1) {
            int wr_cnt = 0, clr_cnt = 0;
            BlockId wr_blk = InvalidBlock, clr_blk = InvalidBlock;
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    if (gc_root_slot[vid] == 0) {
                        wr_cnt++;
                        wr_blk = b.id;
                    }
                    for (uint32_t cs : clear_gc_roots_after[vid]) {
                        if (cs == 0) {
                            clr_cnt++;
                            clr_blk = b.id;
                        }
                    }
                }
            }
            if (wr_cnt == 1 && clr_cnt == 1 && wr_blk == clr_blk && wr_blk != InvalidBlock) {
                lazy_1slot_gc = true;
            }
        }
        if (minimal_entry_) {
            lazy_1slot_gc = false;
        }
        // cache param 0 shape and property loads for read-only fast functions
        bool p0_readonly_cache = fast_no_stack && f.num_params >= 1 && !raw_int48_params;
        if (p0_readonly_cache) {
            bool has_p0_lp = false;
            for (const Inst &in : f.insts) {
                if ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot) &&
                    in.imm_u32 == 0) {
                    p0_readonly_cache = false;
                    break;
                }
                if (in.op == Op::CopySlot && static_cast<uint32_t>(in.imm_int) == 0) {
                    p0_readonly_cache = false;
                    break;
                }
                if (in.op == Op::LoadProperty && !in.operands.empty()) {
                    const Inst &base = f.inst(in.operands[0]);
                    if (base.op == Op::LoadSlot && base.imm_u32 == 0) {
                        has_p0_lp = true;
                    }
                }
            }
            if (!has_p0_lp) {
                p0_readonly_cache = false;
            }
        }
        std::unordered_set<uint32_t> p0_entry_props;
        if (p0_readonly_cache) {
            for (ValueId vid : f.blocks[f.entry].insts) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::LoadProperty && !in.operands.empty()) {
                    const Inst &base = f.inst(in.operands[0]);
                    if (base.op == Op::LoadSlot && base.imm_u32 == 0) {
                        p0_entry_props.insert(in.imm_u32);
                    }
                }
            }
        }
        std::unordered_set<uint32_t> p0_cached_props_emitted;
        bool p0_hdr_emitted = false;
        auto emit_stack_helper =
            [&](const char *helper_name, const std::vector<ValueId> &ops, const std::string &extra_args, bool has_result, Ty res_ty, bool is_cold = false
            ) -> std::string {
            std::string base;
            std::string saved_sb = "%sb_idx";
            if (fast_no_stack || lazy_1slot_gc) {
                std::string bgp = tmp("lbgp"), edp = tmp("ledp"), bg = tmp("lbg"), ed = tmp("led");
                std::string bgi = tmp("lbgi"), edi = tmp("ledi"), df = tmp("ldf");
                line("  " + bgp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackStartOff));
                line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  " + bg + " = load ptr, ptr " + bgp);
                line("  " + ed + " = load ptr, ptr " + edp);
                line("  " + bgi + " = ptrtoint ptr " + bg + " to i64");
                line("  " + edi + " = ptrtoint ptr " + ed + " to i64");
                line("  " + df + " = sub i64 " + edi + ", " + bgi);
                saved_sb = tmp("lsb");
                line("  " + saved_sb + " = lshr i64 " + df + ", 3");
                base = ed;
            } else {
                base = tmp("hsp");
                line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            }
            for (size_t i = 0; i < ops.size(); ++i) {
                std::string bv = as_boxed(ops[i]);
                std::string ep = tmp("hep");
                line("  " + ep + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(i));
                line("  store i64 " + bv + ", ptr " + ep);
            }
            if (!ops.empty()) {
                std::string new_end = tmp("hne");
                std::string endp_ptr = tmp("hepp");
                line("  " + new_end + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(ops.size()));
                line("  " + endp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  store ptr " + new_end + ", ptr " + endp_ptr);
            }
            line("  call void @" + std::string(helper_name) + "(ptr %vm" + extra_args + ")" + (is_cold ? " #0" : ""));
            emit_check_bail();
            std::string res;
            if (has_result) {
                std::string endp_ptr = tmp("hrpp");
                std::string endp = tmp("hrp");
                std::string top = tmp("htop");
                std::string raw = tmp("hraw");
                line("  " + endp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  " + endp + " = load ptr, ptr " + endp_ptr);
                line("  " + top + " = getelementptr i8, ptr " + endp + ", i64 -8");
                line("  " + raw + " = load i64, ptr " + top);
                res = convert_from_boxed(raw, res_ty);
            }
            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 " + saved_sb + ", i64 " + std::to_string((fast_no_stack || lazy_1slot_gc) ? 0 : num_slots) + ")");
            return res;
        };
        auto call_helper = emit_stack_helper;
        vname.assign(f.insts.size(), "");
        // detect small numeric fast-call functions for an unboxed fast path
        bool can_emit_int_fast = false;
        if (is_fast_call && fast_no_stack && !raw_int48_params && f.blocks.size() == 1 && f.num_params >= 1 && f.num_params <= 4 && f.insts.size() <= 32) {
            const Block &eb = f.blocks[f.entry];
            if (eb.phis.empty() && eb.terminator != InvalidValue && f.inst(eb.terminator).op == Op::Return && f.inst(eb.terminator).operands.size() == 1) {
                bool all_ok = true;
                uint32_t dyn_cnt = 0;
                for (ValueId vid : eb.insts) {
                    const Inst &in = f.inst(vid);
                    switch (in.op) {
                        case Op::LoadSlot:
                            if (in.imm_u32 >= f.num_params) {
                                all_ok = false;
                            }
                            break;
                        case Op::IConst:
                        case Op::Pop:
                            break;
                        case Op::LoadGlobal:
                            if (!global_const_ints.count(in.imm_u32)) {
                                all_ok = false;
                            }
                            break;
                        case Op::DynAdd:
                        case Op::DynSub:
                        case Op::DynMul:
                        case Op::DynMod:
                            ++dyn_cnt;
                            break;
                        case Op::IAdd:
                        case Op::ISub:
                        case Op::IMul:
                        case Op::IMod:
                        case Op::IAnd:
                        case Op::IOr:
                        case Op::IXor:
                        case Op::IShl:
                        case Op::IShr:
                        case Op::INeg:
                            break;
                        default:
                            all_ok = false;
                            break;
                    }
                    if (!all_ok) {
                        break;
                    }
                }
                if (all_ok && dyn_cnt >= 2) {
                    can_emit_int_fast = true;
                }
            }
        }

        // mark large loop-free non-fast functions as optsize
        bool has_back_edge = false;
        for (const Block &b : f.blocks) {
            if (b.terminator != InvalidValue) {
                const Inst &t = f.inst(b.terminator);
                if ((t.op == Op::Jump || t.op == Op::Branch) &&
                    ((t.target0 != InvalidBlock && t.target0 <= b.id) || (t.target1 != InvalidBlock && t.target1 <= b.id))) {
                    has_back_edge = true;
                    break;
                }
            }
        }
        const bool cold_entry_optsize = !is_fast_call && (f.insts.size() > 64 || fm.name == "<main>") && (!has_back_edge || fm.name == "<main>");

        // emit function header and prologue
        if (!is_fast_call) {
            defined_fn_funcs_.insert(chunk_idx);
            line("define void @" + symbol + "(ptr nonnull noundef %vm)" + (cold_entry_optsize ? " optsize {" : " {"));
        } else {
            defined_fast_funcs_.insert(chunk_idx);
            const char *vis = sharded_ ? "hidden" : "internal";
            std::string hdr = std::string("define ") + vis + " fastcc i64 @nari_aot_fast_" + std::to_string(chunk_idx) + "(ptr nonnull noundef %vm";
            for (uint32_t p = 0; p < f.num_params; ++p) {
                hdr += ", i64 %arg_" + std::to_string(p);
            }
            hdr += can_emit_int_fast ? ") alwaysinline {" : ") {";
            line(hdr);
        }
        line("entry:");

        // allocate slot, phi and scratch allocas
        line("  %poll_ctr = alloca i32");
        line("  store i32 0, ptr %poll_ctr");
        line("  %tmp_i64 = alloca i64");
        line("  %tmp_i1 = alloca i1");
        if (!prepared_delegate_slots.empty()) {
            line("  %dc3_buf = alloca [3 x i64], align 8");
            line("  %dc3_arr = alloca [48 x i8], align 8");
        }
        {
            bool has_stringify_call = false;
            for (const Block &jb : f.blocks) {
                for (ValueId jv : jb.insts) {
                    const Inst &ji = f.inst(jv);
                    if (ji.op == Op::CallMethod && ji.imm_u32 < chunk.strings.size() && chunk.strings[ji.imm_u32] == "stringify") {
                        has_stringify_call = true;
                        break;
                    }
                }
                if (has_stringify_call) {
                    break;
                }
            }
            if (has_stringify_call) {
                line("  %jsb = alloca [512 x i8], align 8");
                for (uint32_t s = 0; s < orig_slots; ++s) {
                    line("  %jpok_" + std::to_string(s) + " = alloca i1");
                    line("  store i1 false, ptr %jpok_" + std::to_string(s));
                    line("  %jpo_" + std::to_string(s) + " = alloca [16 x i64], align 8");
                }
            }
        }
        // detect nested tick loops over self-contained leaf methods
        std::unordered_map<BlockId, AosTickLoop> aos_tick_loops;
        if (is_fast_call) {
            for (const Block &oh : f.blocks) {
                if (!oh.phis.empty() || oh.terminator == InvalidValue) {
                    continue;
                }
                const Inst &otm = f.inst(oh.terminator);
                if (otm.op != Op::Branch || otm.operands.size() != 1) {
                    continue;
                }
                const Inst &ocmp = f.inst(otm.operands[0]);
                if (ocmp.op != Op::ICmpLt || ocmp.operands.size() != 2) {
                    continue;
                }
                const Inst &ol = f.inst(ocmp.operands[0]);
                const Inst &orhs = f.inst(ocmp.operands[1]);
                if (ol.op != Op::LoadSlot || orhs.op != Op::IConst || orhs.imm_int < 2) {
                    continue;
                }
                const BlockId init_id = otm.target0, exit_id = otm.target1;
                if (init_id < 0 || static_cast<size_t>(init_id) >= f.blocks.size()) {
                    continue;
                }
                if (exit_id < 0 || static_cast<size_t>(exit_id) >= f.blocks.size()) {
                    continue;
                }
                const Block &ib = f.blocks[init_id];
                if (!ib.phis.empty() || ib.insts.size() != 1 || ib.terminator == InvalidValue) {
                    continue;
                }
                const Inst &ii0 = f.inst(ib.insts[0]);
                const Inst &itm = f.inst(ib.terminator);
                if (ii0.op != Op::StoreImmSlot || ii0.imm_int != 0 || itm.op != Op::Jump) {
                    continue;
                }
                const uint32_t i_slot = ii0.imm_u32;
                const BlockId ih_id = itm.target0;
                if (ih_id < 0 || static_cast<size_t>(ih_id) >= f.blocks.size()) {
                    continue;
                }
                const Block &ih = f.blocks[ih_id];
                if (!ih.phis.empty() || ih.terminator == InvalidValue) {
                    continue;
                }
                const Inst &ihtm = f.inst(ih.terminator);
                if (ihtm.op != Op::Branch || ihtm.operands.size() != 1) {
                    continue;
                }
                const Inst &ihcmp = f.inst(ihtm.operands[0]);
                if (ihcmp.op != Op::ICmpLt || ihcmp.operands.size() != 2) {
                    continue;
                }
                const Inst &ihl = f.inst(ihcmp.operands[0]);
                const Inst &ihr = f.inst(ihcmp.operands[1]);
                if (ihl.op != Op::LoadSlot || ihl.imm_u32 != i_slot || ihr.op != Op::IConst || ihr.imm_int < 1 || ihr.imm_int > 4096) {
                    continue;
                }
                const BlockId body_id = ihtm.target0, oinc_id = ihtm.target1;
                if (body_id < 0 || static_cast<size_t>(body_id) >= f.blocks.size()) {
                    continue;
                }
                if (oinc_id < 0 || static_cast<size_t>(oinc_id) >= f.blocks.size()) {
                    continue;
                }
                const Block &bd = f.blocks[body_id];
                if (!bd.phis.empty() || bd.terminator == InvalidValue || f.inst(bd.terminator).op != Op::Jump || f.inst(bd.terminator).target0 != ih_id) {
                    continue;
                }
                uint32_t arr_s = UINT32_MAX, m_idx = UINT32_MAX;
                int call_cnt = 0, inc_cnt = 0;
                bool ok = true;
                for (ValueId bvid : bd.insts) {
                    const Inst &bi = f.inst(bvid);
                    if (bi.op == Op::LoadSlot || bi.op == Op::Pop || bi.op == Op::Dup || bi.op == Op::IConst) {
                        continue;
                    }
                    if (bi.op == Op::LoadIndex && bi.operands.size() == 2 && f.inst(bi.operands[0]).op == Op::LoadSlot &&
                        f.inst(bi.operands[1]).op == Op::LoadSlot && f.inst(bi.operands[1]).imm_u32 == i_slot) {
                        arr_s = f.inst(bi.operands[0]).imm_u32;
                        continue;
                    }
                    if (bi.op == Op::CallMethod && bi.imm_int == 0 && bi.operands.size() == 1 && f.inst(bi.operands[0]).op == Op::LoadIndex) {
                        m_idx = bi.imm_u32;
                        call_cnt++;
                        continue;
                    }
                    if (bi.op == Op::IAdd && bi.operands.size() == 2 && f.inst(bi.operands[1]).op == Op::IConst && f.inst(bi.operands[1]).imm_int == 1) {
                        continue;
                    }
                    if (bi.op == Op::StoreSlot && bi.imm_u32 == i_slot && bi.operands.size() == 1 && f.inst(bi.operands[0]).op == Op::IAdd) {
                        inc_cnt++;
                        continue;
                    }
                    ok = false;
                    break;
                }
                if (!ok || call_cnt != 1 || inc_cnt != 1 || arr_s >= orig_slots || !slot_wt_alloca[arr_s]) {
                    continue;
                }
                const Block &oi = f.blocks[oinc_id];
                if (!oi.phis.empty() || oi.terminator == InvalidValue || f.inst(oi.terminator).op != Op::Jump || f.inst(oi.terminator).target0 != oh.id) {
                    continue;
                }
                int oinc_cnt = 0;
                bool o_ok = true;
                for (ValueId ovid : oi.insts) {
                    const Inst &oin = f.inst(ovid);
                    if (oin.op == Op::LoadSlot || oin.op == Op::Pop || oin.op == Op::Dup || oin.op == Op::IConst) {
                        continue;
                    }
                    if (oin.op == Op::IAdd && oin.operands.size() == 2 && f.inst(oin.operands[1]).op == Op::IConst && f.inst(oin.operands[1]).imm_int == 1) {
                        continue;
                    }
                    if (oin.op == Op::StoreSlot && oin.imm_u32 == ol.imm_u32 && oin.operands.size() == 1 && f.inst(oin.operands[0]).op == Op::IAdd) {
                        oinc_cnt++;
                        continue;
                    }
                    o_ok = false;
                    break;
                }
                if (!o_ok || oinc_cnt != 1) {
                    continue;
                }
                auto lmit = leaf_methods_by_name.find(m_idx);
                if (lmit == leaf_methods_by_name.end() || lmit->second.empty() || lmit->second.size() > 4) {
                    continue;
                }
                bool all_aos = true;
                for (const auto &c : lmit->second) {
                    if (c.aos_symbol.empty()) {
                        all_aos = false;
                        break;
                    }
                }
                if (!all_aos) {
                    continue;
                }
                const std::string bid = std::to_string(oh.id);
                const std::string ns = std::to_string(ihr.imm_int);
                line("  %aos_ptrs_" + bid + " = alloca [" + ns + " x ptr], align 8");
                line("  %aos_fields_" + bid + " = alloca [" + ns + " x [6 x i32]], align 8");
                line("  %aos_kinds_" + bid + " = alloca [" + ns + " x i8], align 8");
                aos_tick_loops[oh.id] = AosTickLoop{oh.id, exit_id, ol.imm_u32, arr_s, orhs.imm_int, ihr.imm_int, lmit->second};
            }
        }
        // cache ArrayObj begin and length for read-only IterArray locals in fast_no_stack functions
        std::unordered_set<uint32_t> iter_arr_slots;
        std::unordered_map<ValueId, uint32_t> iter_arr_def_slot;
        if (fast_no_stack && f.entry != InvalidBlock) {
            std::vector<uint32_t> sw(orig_slots, 0);
            std::vector<ValueId> sv(orig_slots, InvalidValue);
            std::vector<BlockId> sb(orig_slots, InvalidBlock);
            std::vector<bool> mutated(orig_slots, false);
            for (const Block &cb : f.blocks) {
                for (ValueId cvid : cb.insts) {
                    const Inst &ci = f.inst(cvid);
                    if ((ci.op == Op::StoreSlot || ci.op == Op::StoreImmSlot || ci.op == Op::StoreBImmSlot || ci.op == Op::StoreNSlot ||
                         ci.op == Op::StoreCSlot || ci.op == Op::CopySlot || ci.op == Op::StrAppendSlot) &&
                        ci.imm_u32 < orig_slots) {
                        sw[ci.imm_u32]++;
                        sb[ci.imm_u32] = cb.id;
                        sv[ci.imm_u32] = (ci.op == Op::StoreSlot && ci.operands.size() == 1) ? ci.operands[0] : InvalidValue;
                    }
                    if (ci.op == Op::StoreIndex && !ci.operands.empty() && f.inst(ci.operands[0]).op == Op::LoadSlot &&
                        f.inst(ci.operands[0]).imm_u32 < orig_slots) {
                        mutated[f.inst(ci.operands[0]).imm_u32] = true;
                    }
                }
            }
            for (uint32_t s = f.num_params; s < orig_slots; ++s) {
                if (sw[s] == 1 && sb[s] == f.entry && sv[s] != InvalidValue && !mutated[s] && f.inst(sv[s]).op == Op::IterArray) {
                    iter_arr_slots.insert(s);
                    iter_arr_def_slot[sv[s]] = s;
                    line("  %ia_beg_" + std::to_string(s) + " = alloca ptr");
                    line("  store ptr null, ptr %ia_beg_" + std::to_string(s));
                    line("  %ia_len_" + std::to_string(s) + " = alloca i64");
                    line("  store i64 0, ptr %ia_len_" + std::to_string(s));
                }
            }
        }
        if (lazy_1slot_gc) {
            line("  %lazy_gc_pushed = alloca i1");
            line("  store i1 false, ptr %lazy_gc_pushed");
        }
        if (p0_readonly_cache) {
            line("  %p0_hdr_ok = alloca i1");
            line("  store i1 false, ptr %p0_hdr_ok");
            line("  %p0_shape = alloca ptr");
            line("  %p0_fb = alloca ptr");
            for (uint32_t pn : p0_entry_props) {
                line("  %p0_prop_" + std::to_string(pn) + " = alloca i64");
            }
        }
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (s < orig_slots && slot_stack_str[s]) {
                std::string ss_id = std::to_string(s);
                line("  %ssb_" + ss_id + " = alloca [512 x i8], align 16");
                line("  %ssl_" + ss_id + " = alloca i64");
                line("  store i64 -1, ptr %ssl_" + ss_id);
                line("  %ssa_" + ss_id + " = alloca [16 x i64], align 16");
            }
            if (s < orig_slots && slot_stack_split[s]) {
                std::string sp_id = std::to_string(s);
                line("  %spp_" + sp_id + " = alloca [32 x ptr], align 16");
                line("  %spl_" + sp_id + " = alloca [32 x i64], align 16");
                line("  %spc_" + sp_id + " = alloca i64");
                line("  store i64 -1, ptr %spc_" + sp_id);
            }
            if (s < orig_slots && slot_str_slice[s]) {
                std::string sl_id = std::to_string(s);
                line("  %slp_" + sl_id + " = alloca ptr");
                line("  %sll_" + sl_id + " = alloca i64");
                line("  store i64 -1, ptr %sll_" + sl_id);
            }
            if (s < orig_slots && slot_unboxed_arr[s]) {
                if (const_int_arr_global.count(s)) {
                    continue;
                }
                std::string ss_id = std::to_string(s);
                const char *ety = slot_ua_is_i32[s] ? "i32" : "i64";
                line("  %uas_" + ss_id + " = alloca [64 x " + ety + "], align 16");
                line("  %uap_" + ss_id + " = alloca ptr");
                line("  store ptr %uas_" + ss_id + ", ptr %uap_" + ss_id);
                line("  %ual_" + ss_id + " = alloca i64");
                line("  store i64 0, ptr %ual_" + ss_id);
                line("  %uac_" + ss_id + " = alloca i64");
                line("  store i64 64, ptr %uac_" + ss_id);
            } else if (s < orig_slots && flat2d_adj_map.count(s)) {
                const auto &fi = flat2d_infos[flat2d_adj_map[s]];
                std::string id = std::to_string(s);
                const char *ety = fi.use_i32 ? "i32" : "i64";
                line("  %f2p_" + id + " = alloca ptr");
                line("  store ptr null, ptr %f2p_" + id);
                line("  %f2r_" + id + " = alloca i64");
                line("  store i64 0, ptr %f2r_" + id);
                line("  %f2c_" + id + " = alloca i64");
                line("  store i64 0, ptr %f2c_" + id);
                line("  %f2t_" + id + " = alloca [" + std::to_string(fi.degree) + " x " + ety + "], align 16");
                line("  %f2rl_" + id + " = alloca i64");
                line("  store i64 0, ptr %f2rl_" + id);
            } else if (s < orig_slots && flat2d_view_map.count(s)) {
                line("  %f2v_" + std::to_string(s) + " = alloca i64");
                line("  store i64 -1, ptr %f2v_" + std::to_string(s));
            } else if (s < orig_slots && flat2d_row_map.count(s)) {
                // backed by the flat 2D table and row length allocas
            } else if (slot_in_alloca[s]) {
                const char *ty = llvm_ty_for(slot_alloca_ty[s]);
                line("  %slot_" + std::to_string(s) + " = alloca " + ty);
                if (slot_alloca_ty[s] == Ty::Int48) {
                    line("  store i64 0, ptr %slot_" + std::to_string(s));
                } else if (slot_alloca_ty[s] == Ty::Float) {
                    line("  store double 0.0, ptr %slot_" + std::to_string(s));
                } else if (slot_alloca_ty[s] == Ty::Bool) {
                    line("  store i1 false, ptr %slot_" + std::to_string(s));
                } else {
                    line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
                }
            } else if (slot_wt_alloca[s]) {
                line("  %slot_" + std::to_string(s) + " = alloca i64");
                line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
            }
        }
        for (const Block &b : f.blocks) {
            for (ValueId pvid : b.phis) {
                const char *ty = llvm_ty_for(f.inst(pvid).type);
                line("  %phi_" + std::to_string(pvid) + " = alloca " + ty);
            }
        }

        // Reserve VM stack headroom
        if (!fast_no_stack && !lazy_1slot_gc && !minimal_entry_) {
            std::string endp_ptr = tmp("rep");
            std::string capp_ptr = tmp("rcp");
            std::string endp = tmp("re");
            std::string capp = tmp("rc");
            std::string need = tmp("rn");
            std::string ok = tmp("rok");
            line("  " + endp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  " + capp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackCapacityOff));
            line("  " + endp + " = load ptr, ptr " + endp_ptr);
            line("  " + capp + " = load ptr, ptr " + capp_ptr);
            line("  " + need + " = getelementptr i64, ptr " + endp + ", i64 " + std::to_string(reserve_slots));
            line("  " + ok + " = icmp ult ptr " + need + ", " + capp);
            line("  br i1 " + ok + ", label %entry_ready, label %entry_reserve, !prof !7");
            line("entry_reserve:");
            line("  call void @jit_reserve(ptr %vm, i32 " + std::to_string(reserve_slots) + ") #0");
            {
                std::string bp = tmp("bp"), bv = tmp("bv"), bc = tmp("bc");
                std::string ok_lbl = "ok_" + std::to_string(tmp_id_++);
                line("  " + bp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
                line("  " + bv + " = load i8, ptr " + bp);
                line("  " + bc + " = icmp ne i8 " + bv + ", 0");
                line("  br i1 " + bc + ", label %entry_bail, label %" + ok_lbl);
                line(ok_lbl + ":");
            }
            line("  br label %entry_ready");
            line("entry_bail:");
            if (!is_fast_call) {
                line("  ret void");
            } else {
                line("  ret i64 0");
            }
            line("entry_ready:");
        }

        // load current frame slot base
        if (!is_fast_call) {
            std::string ff_ptr = tmp("ffp");
            std::string ff = tmp("ff");
            std::string topf = tmp("topf");
            std::string sbp = tmp("sbp");
            line("  " + ff_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(FramesFinishOff));
            line("  " + ff + " = load ptr, ptr " + ff_ptr);
            line("  " + topf + " = getelementptr i8, ptr " + ff + ", i64 " + std::to_string(-FrameSize));
            line("  " + sbp + " = getelementptr i8, ptr " + topf + ", i64 " + std::to_string(SlotBaseOff));
            line("  %sb_idx = load i64, ptr " + sbp);
            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            // copy parameter values from the VM frame
            for (uint32_t s = 0; s < f.num_params && s < num_slots; ++s) {
                if (slot_wt_alloca[s]) {
                    std::string pp = tmp("pp"), pv = tmp("pv");
                    line("  " + pp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                    line("  " + pv + " = load i64, ptr " + pp);
                    line("  store i64 " + pv + ", ptr %slot_" + std::to_string(s));
                }
            }
        } else if (fast_no_stack || lazy_1slot_gc) {
            // fast-call entry with no VM stack traffic
            for (uint32_t s = 0; s < f.num_params && s < orig_slots; ++s) {
                if (slot_in_alloca[s] || slot_wt_alloca[s]) {
                    line("  store i64 %arg_" + std::to_string(s) + ", ptr %slot_" + std::to_string(s));
                }
            }
        } else {
            // fast-call entry using the top of the VM stack
            std::string bgp = tmp("fbgp"), edp = tmp("fedp"), bg = tmp("fbg"), ed = tmp("fed");
            std::string bgi = tmp("fbgi"), edi = tmp("fedi"), df = tmp("fdf");
            line("  " + bgp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackStartOff));
            line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  " + bg + " = load ptr, ptr " + bgp);
            line("  " + ed + " = load ptr, ptr " + edp);
            line("  " + bgi + " = ptrtoint ptr " + bg + " to i64");
            line("  " + edi + " = ptrtoint ptr " + ed + " to i64");
            line("  " + df + " = sub i64 " + edi + ", " + bgi);
            line("  %sb_idx = lshr i64 " + df + ", 3");
            if (compact_fast_gc_slots) {
                for (uint32_t s = 0; s < f.num_params && s < orig_slots; ++s) {
                    if (slot_in_alloca[s]) {
                        line("  store i64 %arg_" + std::to_string(s) + ", ptr %slot_" + std::to_string(s));
                    }
                }
                for (uint32_t s = 0; s < num_slots; ++s) {
                    std::string ep = tmp("fsp");
                    line("  " + ep + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(s));
                    line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + ep);
                }
            } else {
                for (uint32_t s = 0; s < num_slots; ++s) {
                    if (s < f.num_params && raw_int48_params) {
                        line("  store i64 %arg_" + std::to_string(s) + ", ptr %slot_" + std::to_string(s));
                        std::string ep = tmp("fsp");
                        line("  " + ep + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(s));
                        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + ep);
                        continue;
                    }
                    if (s >= f.num_params && slot_in_alloca[s]) {
                        continue;
                    }
                    std::string ep = tmp("fsp");
                    line("  " + ep + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(s));
                    if (s < f.num_params) {
                        std::string arg_name = "%arg_" + std::to_string(s);
                        line("  store i64 " + arg_name + ", ptr " + ep);
                        if (slot_wt_alloca[s]) {
                            line("  store i64 " + arg_name + ", ptr %slot_" + std::to_string(s));
                        }
                    } else {
                        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + ep);
                    }
                }
            }
            std::string ned = tmp("fned");
            line("  " + ned + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(num_slots));
            line("  store ptr " + ned + ", ptr " + edp);
        }
        if (can_emit_int_fast) {
            std::string guard = "";
            for (uint32_t p = 0; p < f.num_params; ++p) {
                std::string is_i = tmp("ifi");
                line("  " + is_i + " = call i1 @nb_is_int(i64 %arg_" + std::to_string(p) + ")");
                if (guard.empty()) {
                    guard = is_i;
                } else {
                    std::string g2 = tmp("ifg");
                    line("  " + g2 + " = and i1 " + guard + ", " + is_i);
                    guard = g2;
                }
            }
            line("  br i1 " + guard + ", label %int_fast, label %b" + std::to_string(f.entry) + ", !prof !7");
            line("int_fast:");
            std::vector<std::string> if_arg(f.num_params);
            for (uint32_t p = 0; p < f.num_params; ++p) {
                if_arg[p] = tmp("ifu");
                line("  " + if_arg[p] + " = call i64 @nb_unbox_int(i64 %arg_" + std::to_string(p) + ")");
            }
            std::vector<std::string> if_val(f.insts.size());
            const Block &eb = f.blocks[f.entry];
            for (ValueId vid : eb.insts) {
                const Inst &in = f.inst(vid);
                switch (in.op) {
                    case Op::LoadSlot:
                        if_val[vid] = if_arg[in.imm_u32];
                        break;
                    case Op::IConst:
                        if_val[vid] = std::to_string(in.imm_int);
                        break;
                    case Op::LoadGlobal:
                        if_val[vid] = std::to_string(global_const_ints.at(in.imm_u32));
                        break;
                    case Op::DynAdd:
                    case Op::DynSub:
                    case Op::DynMul: {
                        const std::string &a = if_val[in.operands[0]];
                        const std::string &b = if_val[in.operands[1]];
                        std::string rv = tmp("ifrv"), ovf;
                        if (in.op == Op::DynMul) {
                            std::string pr = tmp("ifpr"), ov64 = tmp("ifo64"), sh = tmp("ifsh"), as = tmp("ifas"), ov48 = tmp("ifo48");
                            line("  " + pr + " = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 " + a + ", i64 " + b + ")");
                            line("  " + rv + " = extractvalue { i64, i1 } " + pr + ", 0");
                            line("  " + ov64 + " = extractvalue { i64, i1 } " + pr + ", 1");
                            line("  " + sh + " = shl i64 " + rv + ", 16");
                            line("  " + as + " = ashr i64 " + sh + ", 16");
                            line("  " + ov48 + " = icmp ne i64 " + as + ", " + rv);
                            ovf = tmp("ifov");
                            line("  " + ovf + " = or i1 " + ov64 + ", " + ov48);
                        } else {
                            const char *opn = (in.op == Op::DynAdd) ? "add" : "sub";
                            line("  " + rv + " = " + std::string(opn) + " i64 " + a + ", " + b);
                            std::string sh = tmp("ifsh"), as = tmp("ifas");
                            line("  " + sh + " = shl i64 " + rv + ", 16");
                            line("  " + as + " = ashr i64 " + sh + ", 16");
                            ovf = tmp("ifov");
                            line("  " + ovf + " = icmp ne i64 " + as + ", " + rv);
                        }
                        std::string l_ok = "ifok_" + std::to_string(tmp_id_++);
                        line("  br i1 " + ovf + ", label %b" + std::to_string(f.entry) + ", label %" + l_ok + ", !prof !8");
                        line(l_ok + ":");
                        if_val[vid] = rv;
                        break;
                    }
                    case Op::DynMod:
                    case Op::IMod: {
                        const std::string &a = if_val[in.operands[0]];
                        const std::string &b = if_val[in.operands[1]];
                        int64_t mod_c = 0;
                        const Inst &bi = f.inst(in.operands[1]);
                        if (bi.op == Op::IConst) {
                            mod_c = bi.imm_int;
                        } else if (bi.op == Op::LoadGlobal && global_const_ints.count(bi.imm_u32)) {
                            mod_c = global_const_ints.at(bi.imm_u32);
                        }
                        if (mod_c == 2147483647LL) {
                            std::string nn = tmp("ifnn");
                            std::string l_pos = "ifmp_" + std::to_string(tmp_id_++);
                            std::string l_neg = "ifmn_" + std::to_string(tmp_id_++);
                            std::string l_join = "ifmj_" + std::to_string(tmp_id_++);
                            line("  " + nn + " = icmp sge i64 " + a + ", 0");
                            line("  br i1 " + nn + ", label %" + l_pos + ", label %" + l_neg + ", !prof !7");
                            line(l_pos + ":");
                            std::string lo1 = tmp("ifl1"), hi1 = tmp("ifh1"), t1 = tmp("ift1");
                            std::string lo2 = tmp("ifl2"), hi2 = tmp("ifh2"), t2 = tmp("ift2");
                            std::string ism = tmp("ifim"), rp = tmp("ifrp");
                            line("  " + lo1 + " = and i64 " + a + ", 2147483647");
                            line("  " + hi1 + " = lshr i64 " + a + ", 31");
                            line("  " + t1 + " = add nuw nsw i64 " + lo1 + ", " + hi1);
                            line("  " + lo2 + " = and i64 " + t1 + ", 2147483647");
                            line("  " + hi2 + " = lshr i64 " + t1 + ", 31");
                            line("  " + t2 + " = add nuw nsw i64 " + lo2 + ", " + hi2);
                            line("  " + ism + " = icmp eq i64 " + t2 + ", 2147483647");
                            line("  " + rp + " = select i1 " + ism + ", i64 0, i64 " + t2);
                            line("  br label %" + l_join);
                            line(l_neg + ":");
                            std::string rn = tmp("ifrn");
                            line("  " + rn + " = srem i64 " + a + ", 2147483647");
                            line("  br label %" + l_join);
                            line(l_join + ":");
                            std::string rm = tmp("ifrm");
                            line("  " + rm + " = phi i64 [ " + rp + ", %" + l_pos + " ], [ " + rn + ", %" + l_neg + " ]");
                            if_val[vid] = rm;
                        } else {
                            std::string z = tmp("ifz"), l_nz = "ifnz_" + std::to_string(tmp_id_++);
                            line("  " + z + " = icmp eq i64 " + b + ", 0");
                            line("  br i1 " + z + ", label %b" + std::to_string(f.entry) + ", label %" + l_nz + ", !prof !8");
                            line(l_nz + ":");
                            std::string rm = tmp("ifrm");
                            line("  " + rm + " = srem i64 " + a + ", " + b);
                            if_val[vid] = rm;
                        }
                        break;
                    }
                    case Op::IAdd:
                        if_val[vid] = tmp("ifa");
                        line("  " + if_val[vid] + " = add i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::ISub:
                        if_val[vid] = tmp("ifs");
                        line("  " + if_val[vid] + " = sub i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IMul:
                        if_val[vid] = tmp("ifm");
                        line("  " + if_val[vid] + " = mul i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IAnd:
                        if_val[vid] = tmp("ifan");
                        line("  " + if_val[vid] + " = and i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IOr:
                        if_val[vid] = tmp("ifor");
                        line("  " + if_val[vid] + " = or i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IXor:
                        if_val[vid] = tmp("ifxo");
                        line("  " + if_val[vid] + " = xor i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IShl:
                        if_val[vid] = tmp("ifsl");
                        line("  " + if_val[vid] + " = shl i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IShr:
                        if_val[vid] = tmp("ifsr");
                        line("  " + if_val[vid] + " = ashr i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::INeg:
                        if_val[vid] = tmp("ifng");
                        line("  " + if_val[vid] + " = sub i64 0, " + if_val[in.operands[0]]);
                        break;
                    default:
                        break;
                }
            }
            const ValueId ret_op = f.inst(eb.terminator).operands[0];
            std::string rbx = tmp("ifbx");
            line("  " + rbx + " = call i64 @nb_box_int(i64 " + if_val[ret_op] + ")");
            line("  ret i64 " + rbx);
        } else {
            line("  br label %b" + std::to_string(f.entry));
        }

        // Shared error bail block
        line("error_bail:");
        emit_ua_cleanup();
        if (!is_fast_call) {
            line("  ret void");
        } else if (fast_no_stack) {
            line("  ret i64 0");
        } else if (lazy_1slot_gc) {
            std::string lp = tmp("elgp");
            std::string l_pop = "elgpop_" + std::to_string(tmp_id_++);
            std::string l_ret = "elgret_" + std::to_string(tmp_id_++);
            line("  " + lp + " = load i1, ptr %lazy_gc_pushed");
            line("  br i1 " + lp + ", label %" + l_pop + ", label %" + l_ret);
            line(l_pop + ":");
            std::string edp = tmp("elgedp"), ed = tmp("elged"), ed1 = tmp("elged1");
            line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  " + ed + " = load ptr, ptr " + edp);
            line("  " + ed1 + " = getelementptr i64, ptr " + ed + ", i64 -1");
            line("  store ptr " + ed1 + ", ptr " + edp);
            line("  br label %" + l_ret);
            line(l_ret + ":");
            line("  ret i64 0");
        } else {
            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
            line("  ret i64 0");
        }

        // emit a shutdown poll inside loops without an opaque call
        auto emit_backedge_poll = [&]() {
            std::string c0 = tmp("pc0");
            std::string c1 = tmp("pc1");
            std::string m = tmp("pcm");
            std::string chk = tmp("pcc");
            std::string l_poll = "poll_" + std::to_string(tmp_id_++);
            std::string l_cont = "pcont_" + std::to_string(tmp_id_++);
            line("  " + c0 + " = load i32, ptr %poll_ctr");
            line("  " + c1 + " = add i32 " + c0 + ", 1");
            line("  store i32 " + c1 + ", ptr %poll_ctr");
            line("  " + m + " = and i32 " + c1 + ", 4095");
            line("  " + chk + " = icmp eq i32 " + m + ", 0");
            line("  br i1 " + chk + ", label %" + l_poll + ", label %" + l_cont + ", !prof !8");
            line(l_poll + ":");
            std::string sfp_ptr = tmp("sfpp");
            std::string sfp = tmp("sfp");
            std::string sfv = tmp("sfv");
            std::string sfc = tmp("sfc");
            std::string l_bail = "pbail_" + std::to_string(tmp_id_++);
            line("  " + sfp_ptr + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMAotShutdownFlagOff));
            line("  " + sfp + " = load ptr, ptr " + sfp_ptr + ", !tbaa !4");
            line("  " + sfv + " = load atomic i8, ptr " + sfp + " monotonic, align 1");
            line("  " + sfc + " = icmp ne i8 " + sfv + ", 0");
            line("  br i1 " + sfc + ", label %" + l_bail + ", label %" + l_cont + ", !prof !8");
            line(l_bail + ":");
            std::string bp = tmp("pbp");
            line("  " + bp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
            line("  store i8 1, ptr " + bp);
            line("  br label %error_bail");
            line(l_cont + ":");
        };

        // write incoming phi values for an edge
        auto emit_phi_stores = [&](BlockId from_bid, BlockId to_bid) {
            if (to_bid < 0 || static_cast<size_t>(to_bid) >= f.blocks.size()) {
                return;
            }
            const Block &tb = f.blocks[to_bid];
            if (tb.phis.empty()) {
                return;
            }
            size_t pred_pos = SIZE_MAX;
            for (size_t i = 0; i < tb.preds.size(); ++i) {
                if (tb.preds[i] == from_bid) {
                    pred_pos = i;
                    break;
                }
            }
            if (pred_pos == SIZE_MAX) {
                return;
            }
            for (ValueId pvid : tb.phis) {
                const Inst &phi = f.inst(pvid);
                ValueId src = InvalidValue;
                // prefer operands defined in the source block
                for (ValueId op : phi.operands) {
                    if (op >= 0 && static_cast<size_t>(op) < def_blk.size() && def_blk[op] == from_bid) {
                        src = op;
                        break;
                    }
                }
                if (src == InvalidValue && pred_pos < phi.operands.size()) {
                    src = phi.operands[pred_pos];
                }
                if (src == InvalidValue) {
                    continue;
                }
                const Ty dst_ty = phi.type;
                std::string val;
                if (dst_ty == Ty::Int48) {
                    val = as_i64(src);
                } else if (dst_ty == Ty::Float) {
                    val = as_f64(src);
                } else if (dst_ty == Ty::Bool) {
                    val = as_i1(src);
                } else {
                    val = as_boxed(src);
                }
                line("  store " + std::string(llvm_ty_for(dst_ty)) + " " + val + ", ptr %phi_" + std::to_string(pvid));
            }
        };

        // Emit each basic block
        std::unordered_set<BlockId> skip_blocks;
        for (const Block &b : f.blocks) {
            if (skip_blocks.count(b.id)) {
                continue;
            }
            if (aot_unroll_loop[b.id]) {
                line("latch_b" + std::to_string(b.id) + ":");
                line("  br label %b" + std::to_string(b.id) + ", !llvm.loop " + unroll_loop_md[b.id]);
            }
            block_ua_raw.clear();
            line("b" + std::to_string(b.id) + ":");
            if (auto alit = aos_tick_loops.find(b.id); alit != aos_tick_loops.end()) {
                const auto &al = alit->second;
                const std::string id = std::to_string(al.outer_hdr);
                const std::string ns = std::to_string(al.N);
                const std::string ts = std::to_string(al.T);
                const std::string l_orig = "aos_orig_" + id;
                const std::string l_chk = "aos_chk_" + id;
                const std::string l_cin_h = "aos_ch_" + id;
                const std::string l_cin_b = "aos_cb_" + id;
                const std::string l_t_h = "aos_th_" + id;
                const std::string l_i_h = "aos_ih_" + id;
                const std::string l_i_b = "aos_ib_" + id;
                const std::string l_i_latch = "aos_il_" + id;
                const std::string l_t_inc = "aos_ti_" + id;
                const std::string l_cout_h = "aos_oh_" + id;
                const std::string l_cout_b = "aos_ob_" + id;
                const std::string l_done = "aos_dn_" + id;
                // enter the AoS path only when layouts are warmed and t is below T
                std::string tv0 = tmp("aost0"), tlt0 = tmp("aostl"), all_ok = tlt0;
                line("  " + tv0 + " = load i64, ptr %slot_" + std::to_string(al.t_slot));
                line("  " + tlt0 + " = icmp slt i64 " + tv0 + ", " + ts);
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    std::string lv = tmp("aosl"), nn = tmp("aosnn"), nxt = tmp("aosok");
                    line("  " + lv + " = load ptr, ptr @" + al.cands[ci].symbol + "_lay, !tbaa !4");
                    line("  " + nn + " = icmp ne ptr " + lv + ", null");
                    line("  " + nxt + " = and i1 " + all_ok + ", " + nn);
                    all_ok = nxt;
                }
                std::string av = tmp("aosa"), ah = tmp("aosah");
                line("  " + av + " = load i64, ptr %slot_" + std::to_string(al.arr_slot));
                line("  " + ah + " = call i1 @nb_is_heap(i64 " + av + ")");
                std::string aok = tmp("aosaok");
                line("  " + aok + " = and i1 " + all_ok + ", " + ah);
                line("  br i1 " + aok + ", label %" + l_chk + ", label %" + l_orig);
                line(l_chk + ":");
                std::string ap = tmp("aosap"), attp = tmp("aostp"), att = tmp("aostt"), aia = tmp("aosia");
                std::string abp = tmp("aosabp"), aep = tmp("aosaep"), abg = tmp("aosbg"), aed = tmp("aosed");
                std::string abi = tmp("aosbi"), aei = tmp("aosei"), adf = tmp("aosdf"), aln = tmp("aosln"), alok = tmp("aoslok"), achk = tmp("aosck");
                line("  " + ap + " = call ptr @nb_heap_ptr(i64 " + av + ")");
                line("  " + attp + " = getelementptr inbounds i8, ptr " + ap + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                line("  " + att + " = load i8, ptr " + attp + ", !tbaa !5");
                line("  " + aia + " = icmp eq i8 " + att + ", " + std::to_string(tag._array));
                line("  " + abp + " = getelementptr inbounds i8, ptr " + ap + ", i64 " + std::to_string(ArrayVecStartOff));
                line("  " + aep + " = getelementptr inbounds i8, ptr " + ap + ", i64 " + std::to_string(ArrayVecFinishOff));
                line("  " + abg + " = load ptr, ptr " + abp + ", !tbaa !5");
                line("  " + aed + " = load ptr, ptr " + aep + ", !tbaa !5");
                line("  " + abi + " = ptrtoint ptr " + abg + " to i64");
                line("  " + aei + " = ptrtoint ptr " + aed + " to i64");
                line("  " + adf + " = sub i64 " + aei + ", " + abi);
                line("  " + aln + " = lshr i64 " + adf + ", 3");
                line("  " + alok + " = icmp uge i64 " + aln + ", " + ns);
                line("  " + achk + " = and i1 " + aia + ", " + alok);
                std::string ci_idx = tmp("aosci"), ti_idx = tmp("aosti"), ii_idx = tmp("aosii"), co_idx = tmp("aosco");
                line("  br i1 " + achk + ", label %" + l_cin_h + ", label %" + l_orig);
                // copy in and validate loop
                line(l_cin_h + ":");
                line("  " + ci_idx + " = phi i64 [ 0, %" + l_chk + " ], [ %aos_cn_" + id + ", %aos_cok_" + id + " ]");
                std::string cdone = tmp("aoscd");
                line("  " + cdone + " = icmp ult i64 " + ci_idx + ", " + ns);
                line("  br i1 " + cdone + ", label %" + l_cin_b + ", label %" + l_t_h);
                line(l_cin_b + ":");
                std::string ep = tmp("aosep"), ev = tmp("aosev"), eh = tmp("aoseh");
                std::string l_chp = "aos_chp_" + id;
                line("  " + ep + " = getelementptr inbounds i64, ptr " + abg + ", i64 " + ci_idx);
                line("  " + ev + " = load i64, ptr " + ep + ", !tbaa !6");
                line("  " + eh + " = call i1 @nb_is_heap(i64 " + ev + ")");
                line("  br i1 " + eh + ", label %" + l_chp + ", label %" + l_orig);
                line(l_chp + ":");
                std::string ip = tmp("aosip"), ittp = tmp("aositp"), itt = tmp("aositt"), ici = tmp("aosici");
                std::string l_clay = "aos_cly_" + id;
                line("  " + ip + " = call ptr @nb_heap_ptr(i64 " + ev + ")");
                line("  " + ittp + " = getelementptr inbounds i8, ptr " + ip + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                line("  " + itt + " = load i8, ptr " + ittp + ", !tbaa !5");
                line("  " + ici + " = icmp eq i8 " + itt + ", " + std::to_string(static_cast<int>(ValueTag::ClassInstance)));
                line("  br i1 " + ici + ", label %" + l_clay + ", label %" + l_orig);
                line(l_clay + ":");
                std::string ilp = tmp("aosilp"), ilay = tmp("aosily");
                line("  " + ilp + " = getelementptr inbounds i8, ptr " + ip + ", i64 " + std::to_string(ClassInstanceLayoutOff));
                line("  " + ilay + " = load ptr, ptr " + ilp + ", !tbaa !5");
                std::string l_cok = "aos_cok_" + id;
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    const auto &cand = al.cands[ci];
                    const std::string l_match = "aos_cm_" + id + "_" + std::to_string(ci);
                    const std::string l_next = (ci + 1 < al.cands.size()) ? ("aos_cnxt_" + id + "_" + std::to_string(ci)) : l_orig;
                    std::string gl = tmp("aosgl"), eq = tmp("aoseq");
                    line("  " + gl + " = load ptr, ptr @" + cand.symbol + "_lay, !tbaa !4");
                    line("  " + eq + " = icmp eq ptr " + ilay + ", " + gl);
                    line("  br i1 " + eq + ", label %" + l_match + ", label %" + l_next);
                    line(l_match + ":");
                    std::string fbase = tmp("aosfb"), comb;
                    line("  " + fbase + " = getelementptr inbounds i8, ptr " + ip + ", i64 " + std::to_string(ClassInstanceInlineFieldsOff));
                    std::vector<std::string> uvals(cand.aos_num_fields);
                    for (uint32_t fi = 0; fi < cand.aos_num_fields; ++fi) {
                        std::string ffp = tmp("aosfp"), fv = tmp("aosfv"), fu = tmp("aosfu");
                        line("  " + ffp + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fi));
                        line("  " + fv + " = load i64, ptr " + ffp + ", !tbaa !6");
                        line("  " + fu + " = sub i64 " + fv + ", " + std::to_string(nb.int_tag));
                        uvals[fi] = fu;
                        if (comb.empty()) {
                            comb = fu;
                        } else {
                            std::string nx = tmp("aosor");
                            line("  " + nx + " = or i64 " + comb + ", " + fu);
                            comb = nx;
                        }
                    }
                    std::string fok = tmp("aosfok"), l_cp = "aos_cp_" + id + "_" + std::to_string(ci);
                    line("  " + fok + " = icmp ule i64 " + comb + ", " + std::to_string(cand.aos_fast_max));
                    line("  br i1 " + fok + ", label %" + l_cp + ", label %" + l_orig);
                    line(l_cp + ":");
                    for (uint32_t fi = 0; fi < cand.aos_num_fields; ++fi) {
                        std::string v32 = tmp("aosv32"), dstp = tmp("aosdp");
                        line("  " + v32 + " = trunc i64 " + uvals[fi] + " to i32");
                        line(
                            "  " + dstp + " = getelementptr inbounds [" + ns + " x [6 x i32]], ptr %aos_fields_" + id + ", i64 0, i64 " + ci_idx + ", i64 " +
                            std::to_string(fi)
                        );
                        line("  store i32 " + v32 + ", ptr " + dstp);
                    }
                    std::string pp = tmp("aospp"), kp = tmp("aoskp");
                    line("  " + pp + " = getelementptr inbounds [" + ns + " x ptr], ptr %aos_ptrs_" + id + ", i64 0, i64 " + ci_idx);
                    line("  store ptr " + ip + ", ptr " + pp);
                    line("  " + kp + " = getelementptr inbounds [" + ns + " x i8], ptr %aos_kinds_" + id + ", i64 0, i64 " + ci_idx);
                    line("  store i8 " + std::to_string(ci) + ", ptr " + kp);
                    line("  br label %" + l_cok);
                    if (ci + 1 < al.cands.size()) {
                        line(l_next + ":");
                    }
                }
                line(l_cok + ":");
                line("  %aos_cn_" + id + " = add nuw nsw i64 " + ci_idx + ", 1");
                line("  br label %" + l_cin_h);
                // hot flat i32 AoS loop
                line(l_t_h + ":");
                line("  " + ti_idx + " = load i64, ptr %slot_" + std::to_string(al.t_slot));
                std::string tcond = tmp("aostc");
                line("  " + tcond + " = icmp slt i64 " + ti_idx + ", " + ts);
                line("  br i1 " + tcond + ", label %" + l_i_h + ", label %" + l_cout_h);
                line(l_i_h + ":");
                line("  " + ii_idx + " = phi i64 [ 0, %" + l_t_h + " ], [ %aos_in_" + id + ", %" + l_i_latch + " ]");
                std::string icond = tmp("aosic");
                line("  " + icond + " = icmp ult i64 " + ii_idx + ", " + ns);
                line("  br i1 " + icond + ", label %" + l_i_b + ", label %" + l_t_inc);
                line(l_i_b + ":");
                std::string kp2 = tmp("aoskp"), kv = tmp("aoskv"), fp2 = tmp("aosf");
                line("  " + kp2 + " = getelementptr inbounds [" + ns + " x i8], ptr %aos_kinds_" + id + ", i64 0, i64 " + ii_idx);
                line("  " + kv + " = load i8, ptr " + kp2);
                line("  " + fp2 + " = getelementptr inbounds [" + ns + " x [6 x i32]], ptr %aos_fields_" + id + ", i64 0, i64 " + ii_idx + ", i64 0");
                if (al.cands.size() == 1) {
                    line("  call void @" + al.cands[0].aos_symbol + "(ptr " + fp2 + ")");
                    line("  br label %" + l_i_latch);
                } else {
                    std::string sw = "  switch i8 " + kv + ", label %" + l_i_latch + " [";
                    for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                        sw += " i8 " + std::to_string(ci) + ", label %aos_sw_" + id + "_" + std::to_string(ci);
                    }
                    sw += " ]";
                    line(sw);
                    for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                        line("aos_sw_" + id + "_" + std::to_string(ci) + ":");
                        line("  call void @" + al.cands[ci].aos_symbol + "(ptr " + fp2 + ")");
                        line("  br label %" + l_i_latch);
                    }
                }
                line(l_i_latch + ":");
                line("  %aos_in_" + id + " = add nuw nsw i64 " + ii_idx + ", 1");
                if (al.N % 4 == 0 && al.N >= 32) {
                    std::string md_id = "!" + std::to_string(100 + obj_site_id_++);
                    module_globals_.push_back(md_id + " = distinct !{" + md_id + ", !11}");
                    line("  br label %" + l_i_h + ", !llvm.loop " + md_id);
                } else {
                    line("  br label %" + l_i_h);
                }
                line(l_t_inc + ":");
                emit_backedge_poll();
                line("  %aos_tn_" + id + " = add nsw i64 " + ti_idx + ", 1");
                line("  store i64 %aos_tn_" + id + ", ptr %slot_" + std::to_string(al.t_slot));
                line("  br label %" + l_t_h);
                // copy out loop
                line(l_cout_h + ":");
                line("  " + co_idx + " = phi i64 [ 0, %" + l_t_h + " ], [ %aos_on_" + id + ", %aos_odn_" + id + " ]");
                std::string ocond = tmp("aosoc");
                line("  " + ocond + " = icmp ult i64 " + co_idx + ", " + ns);
                line("  br i1 " + ocond + ", label %" + l_cout_b + ", label %" + l_done);
                line(l_cout_b + ":");
                std::string pp3 = tmp("aospp"), ip3 = tmp("aosip"), kp3 = tmp("aoskp"), kv3 = tmp("aoskv");
                line("  " + pp3 + " = getelementptr inbounds [" + ns + " x ptr], ptr %aos_ptrs_" + id + ", i64 0, i64 " + co_idx);
                line("  " + ip3 + " = load ptr, ptr " + pp3);
                line("  " + kp3 + " = getelementptr inbounds [" + ns + " x i8], ptr %aos_kinds_" + id + ", i64 0, i64 " + co_idx);
                line("  " + kv3 + " = load i8, ptr " + kp3);
                std::string osw = "  switch i8 " + kv3 + ", label %aos_odn_" + id + " [";
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    osw += " i8 " + std::to_string(ci) + ", label %aos_osw_" + id + "_" + std::to_string(ci);
                }
                osw += " ]";
                line(osw);
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    line("aos_osw_" + id + "_" + std::to_string(ci) + ":");
                    std::string fbase = tmp("aosfb");
                    line("  " + fbase + " = getelementptr inbounds i8, ptr " + ip3 + ", i64 " + std::to_string(ClassInstanceInlineFieldsOff));
                    for (uint32_t fi = 0; fi < al.cands[ci].aos_num_fields; ++fi) {
                        std::string srcp = tmp("aosp"), v32 = tmp("aosv"), v64 = tmp("aosz"), bx = tmp("aosbx"), ffp = tmp("aosfp");
                        line(
                            "  " + srcp + " = getelementptr inbounds [" + ns + " x [6 x i32]], ptr %aos_fields_" + id + ", i64 0, i64 " + co_idx + ", i64 " +
                            std::to_string(fi)
                        );
                        line("  " + v32 + " = load i32, ptr " + srcp);
                        line("  " + v64 + " = zext i32 " + v32 + " to i64");
                        line("  " + bx + " = or i64 " + v64 + ", " + std::to_string(nb.int_tag));
                        line("  " + ffp + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fi));
                        line("  store i64 " + bx + ", ptr " + ffp + ", !tbaa !6");
                    }
                    line("  br label %aos_odn_" + id);
                }
                line("aos_odn_" + id + ":");
                line("  %aos_on_" + id + " = add nuw nsw i64 " + co_idx + ", 1");
                line("  br label %" + l_cout_h);
                line(l_done + ":");
                line("  store i64 " + ts + ", ptr %slot_" + std::to_string(al.t_slot));
                line("  br label %b" + std::to_string(al.exit_blk));
                line(l_orig + ":");
            }

            // load phi values from allocas
            for (ValueId pvid : b.phis) {
                const Ty pty = f.inst(pvid).type;
                std::string r = tmp("p");
                line("  " + r + " = load " + std::string(llvm_ty_for(pty)) + ", ptr %phi_" + std::to_string(pvid));
                vname[pvid] = r;
            }

            JsonSpecInfo json_info = analyze_json_specialization(chunk, fm, f, orig_slots, obj_site_id_, module_globals_);
            const uint32_t json_stringify_fn_idx = json_info.json_stringify_fn_idx;
            const uint32_t json_parse_fn_idx = json_info.json_parse_fn_idx;
            auto &fused_json_producer = json_info.fused_json_producer;
            auto &fused_json_unwrap = json_info.fused_json_unwrap;
            auto &spec_json_stringify = json_info.spec_json_stringify;
            auto &skipped_json_make_obj = json_info.skipped_json_make_obj;
            auto &skipped_json_make_arr = json_info.skipped_json_make_arr;
            auto &skipped_json_store_slot = json_info.skipped_json_store_slot;
            auto &skipped_json_transparent = json_info.skipped_json_transparent;
            auto &spec_json_parse = json_info.spec_json_parse;
            auto &scalar_json_prop_read = json_info.scalar_json_prop_read;
            auto &scalar_json_arr_prop_skip = json_info.scalar_json_arr_prop_skip;
            auto &scalar_json_arr_idx_read = json_info.scalar_json_arr_idx_read;
            // emit inline DelegateData trap call for a get, set or has trap
            // call aot_fast_entry directly
            // fall back to l_miss if a guard fails, otherwise return the raw result
            auto emit_delegate_trap_fast = [&](const std::string &dptr,
                                               int trap_id,
                                               const std::string &a1,
                                               const std::string &a2,
                                               const std::string &l_miss,
                                               bool prepared = false,
                                               uint32_t devirt_fn_idx = UINT32_MAX) -> std::string {
                if (prepared) {
                    std::string fnp = tmp("dlfnp"), fnv = tmp("dlfnv"), fnok = tmp("dlfnok");
                    std::string gdboff = tmp("dlgdb"), gdbv = tmp("dlgdbv"), nogdb = tmp("dlnogdb");
                    std::string dpp = tmp("dldpp"), dv0 = tmp("dldv0"), dok = tmp("dldok"), ck = tmp("dlck");
                    std::string l_call = "dlcl_" + std::to_string(tmp_id_++);
                    line("  " + fnp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapFastEntryOff + trap_id * 8));
                    line("  " + fnv + " = load ptr, ptr " + fnp + ", !tbaa !5");
                    line("  " + fnok + " = icmp ne ptr " + fnv + ", null");
                    line("  " + gdboff + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMGdbNariActiveOff));
                    line("  " + gdbv + " = load i8, ptr " + gdboff);
                    line("  " + nogdb + " = icmp eq i8 " + gdbv + ", 0");
                    line("  " + dpp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
                    line("  " + dv0 + " = load i32, ptr " + dpp);
                    line("  " + dok + " = icmp ult i32 " + dv0 + ", 512");
                    line("  " + ck + " = and i1 " + fnok + ", " + nogdb);
                    std::string ck2 = tmp("dlck2");
                    line("  " + ck2 + " = and i1 " + ck + ", " + dok);
                    line("  br i1 " + ck2 + ", label %" + l_call + ", label %" + l_miss + ", !prof !7");
                    line(l_call + ":");
                    std::string tgp = tmp("dltgp"), tgv = tmp("dltgv"), dv1 = tmp("dldv1"), rv = tmp("dlrv");
                    line("  " + tgp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTargetOff));
                    line("  " + tgv + " = load i64, ptr " + tgp + ", !tbaa !5");
                    line("  " + dv1 + " = add i32 " + dv0 + ", 1");
                    line("  store i32 " + dv1 + ", ptr " + dpp);
                    if (devirt_fn_idx != UINT32_MAX && !sharded_) {
                        std::string dsym = "@nari_aot_cfast_" + std::to_string(devirt_fn_idx);
                        std::string isd = tmp("dlisd"), rvd = tmp("dlrvd"), rvi = tmp("dlrvi");
                        std::string l_dir = "dldir_" + std::to_string(tmp_id_++);
                        std::string l_ind = "dlind_" + std::to_string(tmp_id_++);
                        std::string l_jn = "dljn_" + std::to_string(tmp_id_++);
                        line("  " + isd + " = icmp eq ptr " + fnv + ", " + dsym);
                        line("  br i1 " + isd + ", label %" + l_dir + ", label %" + l_ind + ", !prof !7");
                        line(l_dir + ":");
                        line("  " + rvd + " = call i64 " + dsym + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ") alwaysinline");
                        line("  br label %" + l_jn);
                        line(l_ind + ":");
                        line("  " + rvi + " = call i64 " + fnv + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ")");
                        line("  br label %" + l_jn);
                        line(l_jn + ":");
                        line("  " + rv + " = phi i64 [ " + rvd + ", %" + l_dir + " ], [ " + rvi + ", %" + l_ind + " ]");
                    } else {
                        line("  " + rv + " = call i64 " + fnv + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ")");
                    }
                    line("  store i32 " + dv0 + ", ptr " + dpp);
                    emit_check_bail();
                    return rv;
                }
                std::string hp = tmp("dlhp"), hv = tmp("dlhv"), hih = tmp("dlhih");
                std::string l_obj = "dlo_" + std::to_string(tmp_id_++);
                std::string l_chk_d = "dlcd_" + std::to_string(tmp_id_++);
                std::string l_chk_t = "dlct_" + std::to_string(tmp_id_++);
                std::string l_chk_f = "dlcf_" + std::to_string(tmp_id_++);
                std::string l_call = "dlcl_" + std::to_string(tmp_id_++);
                line("  " + hp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateHandlerOff));
                line("  " + hv + " = load i64, ptr " + hp + ", !tbaa !5");
                line("  " + hih + " = call i1 @nb_is_heap(i64 " + hv + ")");
                line("  br i1 " + hih + ", label %" + l_obj + ", label %" + l_miss + ", !prof !7");
                line(l_obj + ":");
                std::string ho = tmp("dlho"), htt = tmp("dlhtt"), httv = tmp("dlhttv"), isobj = tmp("dliso");
                line("  " + ho + " = call ptr @nb_heap_ptr(i64 " + hv + ")");
                line("  " + htt + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                line("  " + httv + " = load i8, ptr " + htt + ", !tbaa !5");
                line("  " + isobj + " = icmp eq i8 " + httv + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
                line("  br i1 " + isobj + ", label %" + l_chk_d + ", label %" + l_miss + ", !prof !7");
                line(l_chk_d + ":");
                std::string dmp = tmp("dldmp"), dmv = tmp("dldmv"), lmp = tmp("dllmp"), lmv = tmp("dllmv");
                std::string hsp = tmp("dlhsp"), hsv = tmp("dlhsv"), tsp = tmp("dltsp"), tsv = tmp("dltsv");
                std::string nodm = tmp("dlnodm"), nolm = tmp("dlnolm"), shok = tmp("dlshok"), ok1 = tmp("dlok1"), ok2 = tmp("dlok2");
                line("  " + dmp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjDictModeOff));
                line("  " + dmv + " = load i8, ptr " + dmp + ", !tbaa !5");
                line("  " + nodm + " = icmp eq i8 " + dmv + ", 0");
                line("  " + lmp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjLazyMaskOff));
                line("  " + lmv + " = load i64, ptr " + lmp + ", !tbaa !5");
                line("  " + nolm + " = icmp eq i64 " + lmv + ", 0");
                line("  " + hsp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjShapeOff));
                line("  " + hsv + " = load ptr, ptr " + hsp + ", !tbaa !5");
                line("  " + tsp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapShapeOff));
                line("  " + tsv + " = load ptr, ptr " + tsp + ", !tbaa !5");
                line("  " + shok + " = icmp eq ptr " + hsv + ", " + tsv);
                line("  " + ok1 + " = and i1 " + nodm + ", " + nolm);
                line("  " + ok2 + " = and i1 " + ok1 + ", " + shok);
                line("  br i1 " + ok2 + ", label %" + l_chk_t + ", label %" + l_miss + ", !prof !7");
                line(l_chk_t + ":");
                std::string slp = tmp("dlslp"), slv = tmp("dlslv"), slok = tmp("dlslok");
                line("  " + slp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapSlotsOff + trap_id * 4));
                line("  " + slv + " = load i32, ptr " + slp + ", !tbaa !5");
                line("  " + slok + " = icmp sge i32 " + slv + ", 0");
                line("  br i1 " + slok + ", label %" + l_chk_f + ", label %" + l_miss + ", !prof !7");
                line(l_chk_f + ":");
                std::string sl64 = tmp("dlsl64"), fbp = tmp("dlfbp"), fbv = tmp("dlfbv"), fep = tmp("dlfep"), fev = tmp("dlfev");
                std::string frp = tmp("dlfrp"), frv = tmp("dlfrv"), fnp = tmp("dlfnp"), fnv = tmp("dlfnv");
                std::string fmatch = tmp("dlfm"), fnok = tmp("dlfnok"), gdboff = tmp("dlgdb"), gdbv = tmp("dlgdbv"), nogdb = tmp("dlnogdb");
                std::string dpp = tmp("dldpp"), dv0 = tmp("dldv0"), dok = tmp("dldok"), ck1 = tmp("dlck1"), ck2 = tmp("dlck2"), ck3 = tmp("dlck3");
                line("  " + sl64 + " = sext i32 " + slv + " to i64");
                line("  " + fbp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjFieldsStartOff));
                line("  " + fbv + " = load ptr, ptr " + fbp + ", !tbaa !5");
                line("  " + fep + " = getelementptr inbounds i64, ptr " + fbv + ", i64 " + sl64);
                line("  " + fev + " = load i64, ptr " + fep + ", !tbaa !6");
                line("  " + frp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapFnRawOff + trap_id * 8));
                line("  " + frv + " = load i64, ptr " + frp + ", !tbaa !5");
                line("  " + fmatch + " = icmp eq i64 " + fev + ", " + frv);
                line("  " + fnp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapFastEntryOff + trap_id * 8));
                line("  " + fnv + " = load ptr, ptr " + fnp + ", !tbaa !5");
                line("  " + fnok + " = icmp ne ptr " + fnv + ", null");
                line("  " + gdboff + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMGdbNariActiveOff));
                line("  " + gdbv + " = load i8, ptr " + gdboff);
                line("  " + nogdb + " = icmp eq i8 " + gdbv + ", 0");
                line("  " + dpp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
                line("  " + dv0 + " = load i32, ptr " + dpp);
                line("  " + dok + " = icmp ult i32 " + dv0 + ", 512");
                line("  " + ck1 + " = and i1 " + fmatch + ", " + fnok);
                line("  " + ck2 + " = and i1 " + nogdb + ", " + dok);
                line("  " + ck3 + " = and i1 " + ck1 + ", " + ck2);
                line("  br i1 " + ck3 + ", label %" + l_call + ", label %" + l_miss + ", !prof !7");
                line(l_call + ":");
                std::string tgp = tmp("dltgp"), tgv = tmp("dltgv"), dv1 = tmp("dldv1"), rv = tmp("dlrv");
                line("  " + tgp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTargetOff));
                line("  " + tgv + " = load i64, ptr " + tgp + ", !tbaa !5");
                line("  " + dv1 + " = add i32 " + dv0 + ", 1");
                line("  store i32 " + dv1 + ", ptr " + dpp);
                line("  " + rv + " = call i64 " + fnv + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ")");
                line("  store i32 " + dv0 + ", ptr " + dpp);
                emit_check_bail();
                return rv;
            };

            LoweringContext lowering{
                *this,
                chunk,
                fm,
                f,
                slot_types,
                leaf_methods_by_name,
                fast_call_funcs,
                immutable_global_funcs,
                int48_param_fast_funcs,
                methods,
                orig_slots,
                num_slots,
                reserve_slots,
                is_fast_call,
                raw_int48_params,
                fast_no_stack,
                prepared_delegate_slots,
                prepared_delegate_trap_fn,
                delegate_prepare_vids,
                gc_root_slot,
                def_blk,
                clear_gc_roots_after,
                slot_in_alloca,
                slot_wt_alloca,
                slot_alloca_ty,
                slot_unboxed_arr,
                slot_ua_is_boxed,
                slot_ua_is_i32,
                make_array_ua_slot,
                const_int_arr_global,
                has_unboxed_arr,
                flat2d_infos,
                flat2d_adj_map,
                flat2d_row_map,
                flat2d_view_map,
                flat2d_ma_adj,
                flat2d_ma_row,
                flat2d_li_view,
                ua_filled_min_len,
                slot_from_f2d_lt,
                slot_stack_str,
                slot_stack_split,
                slot_str_slice,
                strconcat_stack_slot,
                split_stack_slot,
                loadidx_slice_slot,
                scalar_memo,
                aot_short_loop,
                aot_unroll_loop,
                flat2d_inbounds_loads,
                unroll_loop_md,
                skip_load_global,
                vname,
                ua_raw_i64,
                block_ua_raw,
                compact_fast_gc_slots,
                lazy_1slot_gc,
                p0_readonly_cache,
                p0_entry_props,
                p0_cached_props_emitted,
                p0_hdr_emitted,
                can_emit_int_fast,
                has_back_edge,
                aos_tick_loops,
                iter_arr_slots,
                iter_arr_def_slot,
                skip_blocks,
                json_info,
                fused_json_producer,
                fused_json_unwrap,
                spec_json_stringify,
                skipped_json_make_obj,
                skipped_json_make_arr,
                skipped_json_store_slot,
                skipped_json_transparent,
                spec_json_parse,
                scalar_json_prop_read,
                scalar_json_arr_prop_skip,
                scalar_json_arr_idx_read,
                tmp_id_,
                obj_site_id_,
                sharded_,
                minimal_entry_,
                debug_codegen_,
                module_globals_,
                defined_fn_funcs_,
                defined_fast_funcs_,
                called_fast_funcs_,
                direct_builtin_decls_
            };
            lowering.ua_check_type_satisfied = ua_check_type_satisfied;
            lowering.ua_slot_of = ua_slot_of;
            lowering.emit_ua_cleanup = emit_ua_cleanup;
            lowering.sstr_slot_of = sstr_slot_of;
            lowering.ssplit_slot_of = ssplit_slot_of;
            lowering.sslice_slot_of = sslice_slot_of;
            lowering.is_provably_scalar = is_provably_scalar;
            lowering.get_val = get_val;
            lowering.as_boxed = as_boxed;
            lowering.as_i64 = as_i64;
            lowering.as_f64 = as_f64;
            lowering.as_i1 = as_i1;
            lowering.convert_from_boxed = convert_from_boxed;
            lowering.emit_check_bail = emit_check_bail;
            lowering.stack_helper_fn = emit_stack_helper;
            lowering.delegate_trap_fn = emit_delegate_trap_fast;
            lowering.phi_stores_fn = emit_phi_stores;
            lowering.backedge_poll_fn = emit_backedge_poll;

            for (ValueId vid : b.insts) {
                if (fused_json_producer.count(vid)) {
                    continue;
                }
                const Inst &in = f.inst(vid);
                switch (in.op) {
                    case Op::IConst:
                        vname[vid] = std::to_string(in.imm_int);
                        break;
                    case Op::FConst:
                        vname[vid] = fmt_double_hex(in.imm_float);
                        break;
                    case Op::BConst:
                        vname[vid] = in.imm_int ? "true" : "false";
                        break;
                    case Op::NConst:
                        vname[vid] = std::to_string(nb.none_tag);
                        break;
                    case Op::Pop:
                        break;
                    case Op::Dup: {
                        const ValueId src = in.operands[0];
                        if (in.type == f.inst(src).type) {
                            vname[vid] = get_val(src);
                        } else if (in.type == Ty::Int48) {
                            vname[vid] = as_i64(src);
                        } else if (in.type == Ty::Float) {
                            vname[vid] = as_f64(src);
                        } else if (in.type == Ty::Bool) {
                            vname[vid] = as_i1(src);
                        } else {
                            vname[vid] = as_boxed(src);
                        }
                        break;
                    }
                    case Op::LoadConst: {
                        if (in.imm_u32 < fm.constants.size()) {
                            const Constant &c = fm.constants[in.imm_u32];
                            if (c.type == Constant::Type::STRING) {
                                runtime_string_consts_.insert(c.string_idx);
                                if (minimal_entry_ && debug_codegen_) {
                                    std::string lit_ptr = tmp("dmlitp");
                                    std::string lit_val = tmp("dmlitv");
                                    line("  " + lit_ptr + " = getelementptr inbounds i8, ptr @.mlit_" + std::to_string(c.string_idx) + ", i64 8");
                                    line("  " + lit_val + " = ptrtoint ptr " + lit_ptr + " to i64");
                                    vname[vid] = lit_val;
                                    break;
                                }
                                std::string tbl_ptr = tmp("stblp");
                                std::string tbl = tmp("stbl");
                                std::string ep = tmp("sep");
                                std::string val = tmp("sval");
                                line("  " + tbl_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMAotStringConstsOff));
                                line("  " + tbl + " = load ptr, ptr " + tbl_ptr);
                                line("  " + ep + " = getelementptr i64, ptr " + tbl + ", i64 " + std::to_string(c.string_idx));
                                line("  " + val + " = load i64, ptr " + ep);
                                if (debug_codegen_) {
                                    line("  store volatile ptr @.dstr_" + std::to_string(c.string_idx) + ", ptr @nari_aot_debug_literal_sink");
                                }
                                vname[vid] = val;
                                break;
                            }
                            if (c.type == Constant::Type::INT) {
                                vname[vid] = (in.type == Ty::Int48) ? std::to_string(c.as_int) : std::to_string(Value::make_int(c.as_int).raw_bits());
                                break;
                            }
                            if (c.type == Constant::Type::FLOAT) {
                                vname[vid] = (in.type == Ty::Float) ? fmt_double_hex(c.as_float) : std::to_string(Value::make_float(c.as_float).raw_bits());
                                break;
                            }
                            if (c.type == Constant::Type::NONE || c.type == Constant::Type::FUNCTION) {
                                vname[vid] = std::to_string(nb.none_tag);
                                break;
                            }
                        }
                        vname[vid] = emit_stack_helper("jit_load_const", {}, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    }
                    case Op::LoadSlot: {
                        const uint32_t s = in.imm_u32;
                        const bool is_captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                        if (is_captured) {
                            vname[vid] = emit_stack_helper("jit_load_var", {}, ", i32 " + std::to_string(s), true, in.type);
                            break;
                        }
                        if (s < orig_slots && (slot_unboxed_arr[s] || flat2d_adj_map.count(s) || flat2d_row_map.count(s) || flat2d_view_map.count(s))) {
                            vname[vid] = "0";
                            break;
                        }
                        if (s < num_slots && slot_wt_alloca[s]) {
                            auto uit = block_ua_raw.find(s);
                            if (uit != block_ua_raw.end()) {
                                ua_raw_i64[vid] = uit->second;
                            }
                            std::string raw = tmp("ls");
                            line("  " + raw + " = load i64, ptr %slot_" + std::to_string(s));
                            vname[vid] = convert_from_boxed(raw, in.type);
                        } else if (s < orig_slots && slot_in_alloca[s]) {
                            std::string r = tmp("ls");
                            line("  " + r + " = load " + std::string(llvm_ty_for(slot_alloca_ty[s])) + ", ptr %slot_" + std::to_string(s));
                            if (slot_alloca_ty[s] == Ty::Unknown) {
                                auto uit = block_ua_raw.find(s);
                                if (uit != block_ua_raw.end()) {
                                    ua_raw_i64[vid] = uit->second;
                                }
                            }
                            if (slot_alloca_ty[s] == in.type) {
                                vname[vid] = r;
                            } else {
                                // convert if the slot type differs
                                std::string boxed = r;
                                if (slot_alloca_ty[s] == Ty::Int48) {
                                    boxed = tmp("lsb");
                                    line("  " + boxed + " = call i64 @nb_box_int(i64 " + r + ")");
                                } else if (slot_alloca_ty[s] == Ty::Float) {
                                    boxed = tmp("lsb");
                                    line("  " + boxed + " = call i64 @nb_box_float(double " + r + ")");
                                } else if (slot_alloca_ty[s] == Ty::Bool) {
                                    boxed = tmp("lsb");
                                    line("  " + boxed + " = call i64 @nb_box_bool(i1 " + r + ")");
                                }
                                vname[vid] = convert_from_boxed(boxed, in.type);
                            }
                        } else {
                            std::string p = tmp("sp");
                            std::string raw = tmp("sr");
                            line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                            line("  " + raw + " = load i64, ptr " + p);
                            vname[vid] = convert_from_boxed(raw, in.type);
                        }
                        break;
                    }
                    case Op::StoreSlot: {
                        if (skipped_json_store_slot.count(vid)) {
                            vname[vid] = "0";
                            break;
                        }
                        const uint32_t s = in.imm_u32;
                        const ValueId src = in.operands[0];
                        const bool is_captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                        if (is_captured) {
                            emit_stack_helper("jit_store_var", {src}, ", i32 " + std::to_string(s), false, Ty::Unknown);
                            break;
                        }
                        if (s < orig_slots && (slot_unboxed_arr[s] || flat2d_adj_map.count(s) || flat2d_row_map.count(s) || flat2d_view_map.count(s))) {
                            break;
                        }
                        if (s < orig_slots && slot_in_alloca[s]) {
                            if (slot_alloca_ty[s] == Ty::Unknown && !ua_raw_i64[src].empty()) {
                                block_ua_raw[s] = ua_raw_i64[src];
                            } else {
                                block_ua_raw.erase(s);
                            }
                            std::string v;
                            if (slot_alloca_ty[s] == Ty::Int48) {
                                v = as_i64(src);
                            } else if (slot_alloca_ty[s] == Ty::Float) {
                                v = as_f64(src);
                            } else if (slot_alloca_ty[s] == Ty::Bool) {
                                v = as_i1(src);
                            } else {
                                v = as_boxed(src);
                            }
                            line("  store " + std::string(llvm_ty_for(slot_alloca_ty[s])) + " " + v + ", ptr %slot_" + std::to_string(s));
                        } else {
                            if (!ua_raw_i64[src].empty()) {
                                block_ua_raw[s] = ua_raw_i64[src];
                            } else {
                                block_ua_raw.erase(s);
                            }
                            std::string bv = as_boxed(src);
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + bv + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + bv + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreImmSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        const bool is_captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                        if (is_captured) {
                            std::string base = tmp("hsp");
                            line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  store i64 " + std::to_string(Value::make_int(in.imm_int).raw_bits()) + ", ptr " + base);
                            std::string ne = tmp("hne"), epp = tmp("hepp");
                            line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 1");
                            line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  store ptr " + ne + ", ptr " + epp);
                            line("  call void @jit_store_var(ptr %vm, i32 " + std::to_string(s) + ")");
                            emit_check_bail();
                            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            break;
                        }
                        if (s < orig_slots && slot_in_alloca[s]) {
                            if (slot_alloca_ty[s] == Ty::Int48) {
                                line("  store i64 " + std::to_string(in.imm_int) + ", ptr %slot_" + std::to_string(s));
                            } else if (slot_alloca_ty[s] == Ty::Float) {
                                line("  store double " + fmt_double_hex(static_cast<double>(in.imm_int)) + ", ptr %slot_" + std::to_string(s));
                            } else if (slot_alloca_ty[s] == Ty::Bool) {
                                line("  store i1 " + std::string(in.imm_int ? "true" : "false") + ", ptr %slot_" + std::to_string(s));
                            } else {
                                line("  store i64 " + std::to_string(Value::make_int(in.imm_int).raw_bits()) + ", ptr %slot_" + std::to_string(s));
                            }
                        } else {
                            std::string bits = std::to_string(Value::make_int(in.imm_int).raw_bits());
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + bits + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + bits + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreBImmSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        if (s < orig_slots && slot_in_alloca[s] && slot_alloca_ty[s] == Ty::Bool) {
                            line("  store i1 " + std::string(in.imm_int ? "true" : "false") + ", ptr %slot_" + std::to_string(s));
                        } else if (s < orig_slots && slot_in_alloca[s] && slot_alloca_ty[s] == Ty::Unknown) {
                            line("  store i64 " + std::to_string(Value::make_bool(in.imm_int != 0).raw_bits()) + ", ptr %slot_" + std::to_string(s));
                        } else {
                            std::string bits = std::to_string(Value::make_bool(in.imm_int != 0).raw_bits());
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + bits + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + bits + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreNSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        if (s < orig_slots && slot_in_alloca[s] && slot_alloca_ty[s] == Ty::Unknown) {
                            line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
                        } else if (s < num_slots && !slot_in_alloca[s]) {
                            if (slot_wt_alloca[s]) {
                                line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreCSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        const uint32_t cidx = static_cast<uint32_t>(in.imm_int);
                        std::string boxed;
                        if (cidx < fm.constants.size() && fm.constants[cidx].type == Constant::Type::STRING) {
                            const uint32_t sidx = fm.constants[cidx].string_idx;
                            runtime_string_consts_.insert(sidx);
                            if (minimal_entry_ && debug_codegen_) {
                                std::string lit_ptr = tmp("dmlitp");
                                boxed = tmp("dmlitv");
                                line("  " + lit_ptr + " = getelementptr inbounds i8, ptr @.mlit_" + std::to_string(sidx) + ", i64 8");
                                line("  " + boxed + " = ptrtoint ptr " + lit_ptr + " to i64");
                            } else {
                                std::string tbl_ptr = tmp("stblp");
                                std::string tbl = tmp("stbl");
                                std::string ep = tmp("sep");
                                boxed = tmp("sval");
                                line("  " + tbl_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMAotStringConstsOff));
                                line("  " + tbl + " = load ptr, ptr " + tbl_ptr);
                                line("  " + ep + " = getelementptr i64, ptr " + tbl + ", i64 " + std::to_string(sidx));
                                line("  " + boxed + " = load i64, ptr " + ep);
                                if (debug_codegen_) {
                                    line("  store volatile ptr @.dstr_" + std::to_string(sidx) + ", ptr @nari_aot_debug_literal_sink");
                                }
                            }
                        } else {
                            boxed = emit_stack_helper("jit_load_const", {}, ", i32 " + std::to_string(cidx), true, Ty::Unknown);
                        }
                        if (s < orig_slots && slot_in_alloca[s]) {
                            std::string cv = convert_from_boxed(boxed, slot_alloca_ty[s]);
                            line("  store " + std::string(llvm_ty_for(slot_alloca_ty[s])) + " " + cv + ", ptr %slot_" + std::to_string(s));
                        } else {
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + boxed + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + boxed + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::CopySlot: {
                        const uint32_t src_s = static_cast<uint32_t>(in.imm_int);
                        const uint32_t dst_s = in.imm_u32;
                        block_ua_raw.erase(dst_s);
                        if (src_s < orig_slots && dst_s < orig_slots && slot_in_alloca[src_s] && slot_in_alloca[dst_s] &&
                            slot_alloca_ty[src_s] == slot_alloca_ty[dst_s]) {
                            std::string v = tmp("cs");
                            const char *ty = llvm_ty_for(slot_alloca_ty[src_s]);
                            line("  " + v + " = load " + ty + ", ptr %slot_" + std::to_string(src_s));
                            line("  store " + std::string(ty) + " " + v + ", ptr %slot_" + std::to_string(dst_s));
                        } else {
                            std::string boxed;
                            if (src_s < orig_slots && slot_in_alloca[src_s]) {
                                std::string v = tmp("cs");
                                const char *ty = llvm_ty_for(slot_alloca_ty[src_s]);
                                line("  " + v + " = load " + ty + ", ptr %slot_" + std::to_string(src_s));
                                if (slot_alloca_ty[src_s] == Ty::Int48) {
                                    boxed = tmp("csb");
                                    line("  " + boxed + " = call i64 @nb_box_int(i64 " + v + ")");
                                } else if (slot_alloca_ty[src_s] == Ty::Float) {
                                    boxed = tmp("csb");
                                    line("  " + boxed + " = call i64 @nb_box_float(double " + v + ")");
                                } else if (slot_alloca_ty[src_s] == Ty::Bool) {
                                    boxed = tmp("csb");
                                    line("  " + boxed + " = call i64 @nb_box_bool(i1 " + v + ")");
                                } else {
                                    boxed = v;
                                }
                            } else if (src_s < num_slots && slot_wt_alloca[src_s]) {
                                boxed = tmp("csr");
                                line("  " + boxed + " = load i64, ptr %slot_" + std::to_string(src_s));
                            } else {
                                std::string p = tmp("csp");
                                boxed = tmp("csr");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(src_s) + ")");
                                line("  " + boxed + " = load i64, ptr " + p);
                            }
                            if (dst_s < orig_slots && slot_in_alloca[dst_s]) {
                                std::string cv = convert_from_boxed(boxed, slot_alloca_ty[dst_s]);
                                line("  store " + std::string(llvm_ty_for(slot_alloca_ty[dst_s])) + " " + cv + ", ptr %slot_" + std::to_string(dst_s));
                            } else {
                                if (dst_s < num_slots && slot_wt_alloca[dst_s]) {
                                    line("  store i64 " + boxed + ", ptr %slot_" + std::to_string(dst_s));
                                }
                                if (!fast_no_stack) {
                                    std::string p = tmp("cdp");
                                    line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(dst_s) + ")");
                                    line("  store i64 " + boxed + ", ptr " + p);
                                }
                            }
                        }
                        break;
                    }
                    case Op::LoadGlobal: {
                        if (skip_load_global[vid]) {
                            vname[vid] = std::to_string(nb.none_tag);
                            break;
                        }
                        auto git = global_const_ints.find(in.imm_u32);
                        if (git != global_const_ints.end()) {
                            vname[vid] = (in.type == Ty::Int48) ? std::to_string(git->second) : std::to_string(Value::make_int(git->second).raw_bits());
                            break;
                        }
                        std::string final_raw = tmp("lgr");
                        line("  " + final_raw + " = call i64 @aot_load_global(ptr %vm, i32 " + std::to_string(in.imm_u32) + ")");
                        emit_check_bail();
                        vname[vid] = convert_from_boxed(final_raw, in.type);
                        break;
                    }
                    case Op::StoreGlobal:
                        emit_stack_helper("jit_store_global", in.operands, ", i32 " + std::to_string(in.imm_u32), false, Ty::Unknown);
                        break;
                    case Op::IAdd:
                    case Op::ISub:
                    case Op::IMul: {
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        if (in.type == Ty::Int48 && in.proven_int48) {
                            std::string r = tmp("ia");
                            const char *opname = (in.op == Op::IAdd) ? "add nsw" : (in.op == Op::ISub ? "sub nsw" : "mul nsw");
                            line("  " + r + " = " + std::string(opname) + " i64 " + a + ", " + b_op);
                            vname[vid] = r;
                        } else {
                            // promote checked Int48 to boxed Float on overflow
                            std::string res_raw = tmp("ci_res");
                            std::string ovf;
                            std::string iv = tmp("ci_v");
                            if (in.op == Op::IMul) {
                                std::string pair = tmp("mp");
                                std::string ov64 = tmp("mov");
                                line("  " + pair + " = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 " + a + ", i64 " + b_op + ")");
                                line("  " + iv + " = extractvalue { i64, i1 } " + pair + ", 0");
                                line("  " + ov64 + " = extractvalue { i64, i1 } " + pair + ", 1");
                                std::string sh = tmp("sh"), as = tmp("as"), ov48 = tmp("ov48");
                                line("  " + sh + " = shl i64 " + iv + ", 16");
                                line("  " + as + " = ashr i64 " + sh + ", 16");
                                line("  " + ov48 + " = icmp ne i64 " + as + ", " + iv);
                                ovf = tmp("ov");
                                line("  " + ovf + " = or i1 " + ov64 + ", " + ov48);
                            } else {
                                const char *opname = (in.op == Op::IAdd) ? "add" : "sub";
                                line("  " + iv + " = " + std::string(opname) + " i64 " + a + ", " + b_op);
                                std::string sh = tmp("sh"), as = tmp("as");
                                line("  " + sh + " = shl i64 " + iv + ", 16");
                                line("  " + as + " = ashr i64 " + sh + ", 16");
                                ovf = tmp("ov");
                                line("  " + ovf + " = icmp ne i64 " + as + ", " + iv);
                            }
                            std::string l_ov = "ovf_" + std::to_string(tmp_id_++);
                            std::string l_ok = "ovok_" + std::to_string(tmp_id_++);
                            std::string l_dn = "ovdn_" + std::to_string(tmp_id_++);
                            const std::string slot = "%tmp_i64";
                            line("  br i1 " + ovf + ", label %" + l_ov + ", label %" + l_ok);
                            line(l_ok + ":");
                            std::string bx = tmp("obx");
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + iv + ")");
                            line("  store i64 " + bx + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_ov + ":");
                            std::string fa = tmp("fa"), fb = tmp("fb"), fr = tmp("fr"), fbx = tmp("fbx");
                            const char *fop = (in.op == Op::IAdd) ? "fadd" : (in.op == Op::ISub ? "fsub" : "fmul");
                            line("  " + fa + " = sitofp i64 " + a + " to double");
                            line("  " + fb + " = sitofp i64 " + b_op + " to double");
                            line("  " + fr + " = " + std::string(fop) + " double " + fa + ", " + fb);
                            line("  " + fbx + " = call i64 @nb_box_float(double " + fr + ")");
                            line("  store i64 " + fbx + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_dn + ":");
                            line("  " + res_raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(res_raw, in.type);
                        }
                        break;
                    }
                    case Op::IMod: {
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        if (in.type == Ty::Int48) {
                            // fast non-negative modulo for 2147483647
                            int64_t mod_c = 0;
                            const Inst &bi = f.inst(in.operands[1]);
                            if (bi.op == Op::IConst) {
                                mod_c = bi.imm_int;
                            } else if (bi.op == Op::LoadGlobal && global_const_ints.count(bi.imm_u32)) {
                                mod_c = global_const_ints.at(bi.imm_u32);
                            }
                            if (mod_c == 2147483647LL) {
                                std::string nn = tmp("mnn");
                                std::string l_pos = "mpos_" + std::to_string(tmp_id_++);
                                std::string l_neg = "mneg_" + std::to_string(tmp_id_++);
                                std::string l_dn = "mdn_" + std::to_string(tmp_id_++);
                                line("  " + nn + " = icmp sge i64 " + a + ", 0");
                                line("  br i1 " + nn + ", label %" + l_pos + ", label %" + l_neg + ", !prof !7");
                                line(l_pos + ":");
                                std::string lo1 = tmp("mlo1"), hi1 = tmp("mhi1"), t1 = tmp("mt1");
                                std::string lo2 = tmp("mlo2"), hi2 = tmp("mhi2"), t2 = tmp("mt2");
                                std::string is_m = tmp("mism"), rp = tmp("mrp");
                                line("  " + lo1 + " = and i64 " + a + ", 2147483647");
                                line("  " + hi1 + " = lshr i64 " + a + ", 31");
                                line("  " + t1 + " = add nuw nsw i64 " + lo1 + ", " + hi1);
                                line("  " + lo2 + " = and i64 " + t1 + ", 2147483647");
                                line("  " + hi2 + " = lshr i64 " + t1 + ", 31");
                                line("  " + t2 + " = add nuw nsw i64 " + lo2 + ", " + hi2);
                                line("  " + is_m + " = icmp eq i64 " + t2 + ", 2147483647");
                                line("  " + rp + " = select i1 " + is_m + ", i64 0, i64 " + t2);
                                line("  br label %" + l_dn);
                                line(l_neg + ":");
                                std::string rn = tmp("mrn");
                                line("  " + rn + " = srem i64 " + a + ", 2147483647");
                                line("  br label %" + l_dn);
                                line(l_dn + ":");
                                std::string r = tmp("im");
                                line("  " + r + " = phi i64 [ " + rp + ", %" + l_pos + " ], [ " + rn + ", %" + l_neg + " ]");
                                vname[vid] = r;
                                break;
                            }
                            std::string r = tmp("im");
                            line("  " + r + " = srem i64 " + a + ", " + b_op);
                            vname[vid] = r;
                        } else {
                            const std::string slot = "%tmp_i64";
                            std::string z = tmp("mz");
                            std::string l_z = "mz_" + std::to_string(tmp_id_++);
                            std::string l_nz = "mnz_" + std::to_string(tmp_id_++);
                            std::string l_dn = "mdn_" + std::to_string(tmp_id_++);
                            line("  " + z + " = icmp eq i64 " + b_op + ", 0");
                            line("  br i1 " + z + ", label %" + l_z + ", label %" + l_nz);
                            line(l_z + ":");
                            line("  store i64 9221120237041090560, ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_nz + ":");
                            std::string rem = tmp("rem"), bx = tmp("mbx");
                            line("  " + rem + " = srem i64 " + a + ", " + b_op);
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + rem + ")");
                            line("  store i64 " + bx + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_dn + ":");
                            std::string res = tmp("mr");
                            line("  " + res + " = load i64, ptr " + slot);
                            vname[vid] = res;
                        }
                        break;
                    }
                    case Op::INeg: {
                        if (in.type == Ty::Float) {
                            std::string a = as_f64(in.operands[0]);
                            std::string r = tmp("fneg");
                            line("  " + r + " = fneg double " + a);
                            vname[vid] = r;
                        } else if (in.type == Ty::Int48) {
                            std::string a = as_i64(in.operands[0]);
                            std::string r = tmp("neg");
                            line("  " + r + " = sub i64 0, " + a);
                            vname[vid] = r;
                        } else {
                            vname[vid] = emit_stack_helper("jit_neg_op", in.operands, "", true, in.type);
                        }
                        break;
                    }
                    case Op::IAnd:
                    case Op::IOr:
                    case Op::IXor:
                    case Op::IShl:
                    case Op::IShr: {
                        if (f.inst(in.operands[0]).type != Ty::Int48 || f.inst(in.operands[1]).type != Ty::Int48) {
                            const char *helper = (in.op == Op::IAnd)   ? "jit_bit_and"
                                                 : (in.op == Op::IOr)  ? "jit_bit_or"
                                                 : (in.op == Op::IXor) ? "jit_bit_xor"
                                                 : (in.op == Op::IShl) ? "jit_lshift"
                                                                       : "jit_rshift";
                            vname[vid] = emit_stack_helper(helper, in.operands, "", true, in.type);
                            break;
                        }
                        // bitwise ops use signed 32-bit integers
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        std::string a32 = tmp("a32"), b32 = tmp("b32"), r32 = tmp("r32"), r64 = tmp("r64");
                        line("  " + a32 + " = trunc i64 " + a + " to i32");
                        line("  " + b32 + " = trunc i64 " + b_op + " to i32");
                        if (in.op == Op::IAnd) {
                            line("  " + r32 + " = and i32 " + a32 + ", " + b32);
                        } else if (in.op == Op::IOr) {
                            line("  " + r32 + " = or i32 " + a32 + ", " + b32);
                        } else if (in.op == Op::IXor) {
                            line("  " + r32 + " = xor i32 " + a32 + ", " + b32);
                        } else if (in.op == Op::IShl) {
                            std::string sh = tmp("sh");
                            line("  " + sh + " = and i32 " + b32 + ", 31");
                            line("  " + r32 + " = shl i32 " + a32 + ", " + sh);
                        } else {
                            std::string sh = tmp("sh");
                            line("  " + sh + " = and i32 " + b32 + ", 31");
                            line("  " + r32 + " = ashr i32 " + a32 + ", " + sh);
                        }
                        line("  " + r64 + " = sext i32 " + r32 + " to i64");
                        vname[vid] = r64;
                        break;
                    }
                    case Op::INot: {
                        if (f.inst(in.operands[0]).type != Ty::Int48) {
                            vname[vid] = emit_stack_helper("jit_bit_not", in.operands, "", true, in.type);
                            break;
                        }
                        std::string a = as_i64(in.operands[0]);
                        std::string a32 = tmp("a32"), r32 = tmp("r32"), r64 = tmp("r64");
                        line("  " + a32 + " = trunc i64 " + a + " to i32");
                        line("  " + r32 + " = xor i32 " + a32 + ", -1");
                        line("  " + r64 + " = sext i32 " + r32 + " to i64");
                        vname[vid] = r64;
                        break;
                    }
                    case Op::FAdd:
                    case Op::FSub:
                    case Op::FMul:
                    case Op::FDiv: {
                        std::string a = as_f64(in.operands[0]);
                        std::string b_op = as_f64(in.operands[1]);
                        std::string r = tmp("f");
                        const char *fop =
                            (in.op == Op::FAdd) ? "fadd contract" : (in.op == Op::FSub ? "fsub contract" : (in.op == Op::FMul ? "fmul contract" : "fdiv"));
                        line("  " + r + " = " + std::string(fop) + " double " + a + ", " + b_op);
                        if (in.type == Ty::Float) {
                            vname[vid] = r;
                        } else {
                            std::string bx = tmp("fb");
                            line("  " + bx + " = call i64 @nb_box_float(double " + r + ")");
                            vname[vid] = bx;
                        }
                        break;
                    }
                    case Op::ICmpLt:
                    case Op::ICmpLe:
                    case Op::ICmpGt:
                    case Op::ICmpGe:
                    case Op::ICmpEq:
                    case Op::ICmpNe: {
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        const char *pred = (in.op == Op::ICmpLt)   ? "slt"
                                           : (in.op == Op::ICmpLe) ? "sle"
                                           : (in.op == Op::ICmpGt) ? "sgt"
                                           : (in.op == Op::ICmpGe) ? "sge"
                                           : (in.op == Op::ICmpEq) ? "eq"
                                                                   : "ne";
                        std::string r = tmp("ic");
                        line("  " + r + " = icmp " + std::string(pred) + " i64 " + a + ", " + b_op);
                        vname[vid] = r;
                        break;
                    }
                    case Op::FCmpLt:
                    case Op::FCmpLe:
                    case Op::FCmpGt:
                    case Op::FCmpGe:
                    case Op::FCmpEq:
                    case Op::FCmpNe: {
                        std::string a = as_f64(in.operands[0]);
                        std::string b_op = as_f64(in.operands[1]);
                        const char *pred = (in.op == Op::FCmpLt)   ? "olt"
                                           : (in.op == Op::FCmpLe) ? "ole"
                                           : (in.op == Op::FCmpGt) ? "ogt"
                                           : (in.op == Op::FCmpGe) ? "oge"
                                           : (in.op == Op::FCmpEq) ? "oeq"
                                                                   : "une";
                        std::string r = tmp("fc");
                        line("  " + r + " = fcmp " + std::string(pred) + " double " + a + ", " + b_op);
                        vname[vid] = r;
                        break;
                    }
                    case Op::Not: {
                        std::string c = as_i1(in.operands[0]);
                        std::string r = tmp("not");
                        line("  " + r + " = xor i1 " + c + ", true");
                        vname[vid] = r;
                        break;
                    }
                    case Op::IsNone: {
                        const Ty ot = f.inst(in.operands[0]).type;
                        if (ot == Ty::None) {
                            vname[vid] = "true";
                        } else if (ot == Ty::Int48 || ot == Ty::Float || ot == Ty::Bool) {
                            vname[vid] = "false";
                        } else {
                            std::string v = as_boxed(in.operands[0]);
                            std::string t = tmp("nt"), r = tmp("isn");
                            line("  " + t + " = lshr i64 " + v + ", 48");
                            line("  " + r + " = icmp eq i64 " + t + ", " + std::to_string(tag._none));
                            vname[vid] = r;
                        }
                        break;
                    }
                    case Op::DynAdd:
                    case Op::DynSub:
                    case Op::DynMul:
                    case Op::DynMod:
                    case Op::DynDiv: {
                        auto is_scalar_numeric = [&](ValueId v) {
                            const Ty t = f.inst(v).type;
                            return (t == Ty::Int48 || t == Ty::Float || t == Ty::Number) && is_provably_scalar(v, 0);
                        };
                        if (in.type == Ty::Float && in.operands.size() == 2 && is_scalar_numeric(in.operands[0]) && is_scalar_numeric(in.operands[1])) {
                            const std::string a = as_f64(in.operands[0]);
                            const std::string b_op = as_f64(in.operands[1]);
                            const std::string r = tmp("f");
                            if (in.op == Op::DynDiv) {
                                const std::string nz = tmp("fdnz"), q = tmp("fdq"), nanv = tmp("fdnan");
                                line("  " + nz + " = fcmp une double " + b_op + ", 0.000000e+00");
                                line("  " + q + " = fdiv double " + a + ", " + b_op);
                                line("  " + nanv + " = bitcast i64 9221120237041090560 to double");
                                line("  " + r + " = select i1 " + nz + ", double " + q + ", double " + nanv);
                            } else if (in.op == Op::DynMod) {
                                line("  " + r + " = frem double " + a + ", " + b_op);
                            } else {
                                const char *fop = (in.op == Op::DynAdd) ? "fadd contract" : (in.op == Op::DynSub ? "fsub contract" : "fmul contract");
                                line("  " + r + " = " + std::string(fop) + " double " + a + ", " + b_op);
                            }
                            vname[vid] = r;
                            break;
                        }
                        if (in.op == Op::DynDiv) {
                            vname[vid] = emit_stack_helper("jit_div_op", in.operands, "", true, in.type);
                            break;
                        }
                        // skip DynAdd when its only real use is a fused modulo 2147483647
                        if (in.op == Op::DynAdd && in.operands.size() == 2) {
                            int uses = 0;
                            bool fused_to_m31 = false;
                            for (const Block &ub : f.blocks) {
                                for (ValueId uvid : ub.insts) {
                                    const Inst &ui = f.inst(uvid);
                                    if (ui.op == Op::Pop) {
                                        continue;
                                    }
                                    for (size_t oi = 0; oi < ui.operands.size(); ++oi) {
                                        if (ui.operands[oi] == vid) {
                                            uses++;
                                            if (oi == 0 && ui.op == Op::DynMod && ui.operands.size() == 2) {
                                                const Inst &mbi = f.inst(ui.operands[1]);
                                                int64_t mc = 0;
                                                if (mbi.op == Op::IConst) {
                                                    mc = mbi.imm_int;
                                                } else if (mbi.op == Op::LoadGlobal && global_const_ints.count(mbi.imm_u32)) {
                                                    mc = global_const_ints.at(mbi.imm_u32);
                                                }
                                                if (mc == 2147483647LL) {
                                                    fused_to_m31 = true;
                                                }
                                            }
                                        }
                                    }
                                }
                                if (ub.terminator != InvalidValue) {
                                    const Inst &ti = f.inst(ub.terminator);
                                    for (ValueId opv : ti.operands) {
                                        if (opv == vid) {
                                            uses++;
                                        }
                                    }
                                }
                            }
                            if (uses == 1 && fused_to_m31) {
                                break;
                            }
                        }
                        const bool both_scalar = is_provably_scalar(in.operands[0], 0) && is_provably_scalar(in.operands[1], 0);
                        std::string raw = tmp("dar");
                        if (in.op == Op::DynMod) {
                            int64_t mod_c = 0;
                            const Inst &bi = f.inst(in.operands[1]);
                            if (bi.op == Op::IConst) {
                                mod_c = bi.imm_int;
                            } else if (bi.op == Op::LoadGlobal && global_const_ints.count(bi.imm_u32)) {
                                mod_c = global_const_ints.at(bi.imm_u32);
                            }
                            if (mod_c == 2147483647LL) {
                                // fused Int48 add, sub or small mul with mod M31 always fits in Int48
                                const Inst &ai = f.inst(in.operands[0]);
                                bool fused = false;
                                if ((ai.op == Op::IAdd || ai.op == Op::ISub || ai.op == Op::IMul) && ai.operands.size() == 2 &&
                                    f.inst(ai.operands[0]).type == Ty::Int48 && f.inst(ai.operands[1]).type == Ty::Int48) {
                                    bool safe_i64 = (ai.op != Op::IMul);
                                    if (ai.op == Op::IMul) {
                                        const Inst &mc0 = f.inst(ai.operands[0]);
                                        const Inst &mc1 = f.inst(ai.operands[1]);
                                        if (mc1.op == Op::IConst && mc1.imm_int >= -65535 && mc1.imm_int <= 65535) {
                                            safe_i64 = true;
                                        } else if (mc0.op == Op::IConst && mc0.imm_int >= -65535 && mc0.imm_int <= 65535) {
                                            safe_i64 = true;
                                        }
                                    }
                                    if (safe_i64) {
                                        std::string x = as_i64(ai.operands[0]);
                                        std::string y = as_i64(ai.operands[1]);
                                        std::string av = tmp("mfa");
                                        const char *aop = (ai.op == Op::IAdd) ? "add nsw" : (ai.op == Op::ISub) ? "sub nsw" : "mul nsw";
                                        line("  " + av + " = " + std::string(aop) + " i64 " + x + ", " + y);
                                        std::string nn = tmp("mfnn"), l_p = "mfp_" + std::to_string(tmp_id_++);
                                        std::string l_n = "mfn_" + std::to_string(tmp_id_++), l_d = "mfd_" + std::to_string(tmp_id_++);
                                        std::string lo1 = tmp("mfl1"), hi1 = tmp("mfh1"), t1 = tmp("mft1");
                                        std::string lo2 = tmp("mfl2"), hi2 = tmp("mfh2"), t2 = tmp("mft2");
                                        std::string ism = tmp("mfi"), rp = tmp("mfrp"), rn = tmp("mfrn"), res = tmp("mfr");
                                        line("  " + nn + " = icmp sge i64 " + av + ", 0");
                                        line("  br i1 " + nn + ", label %" + l_p + ", label %" + l_n + ", !prof !7");
                                        line(l_p + ":");
                                        line("  " + lo1 + " = and i64 " + av + ", 2147483647");
                                        line("  " + hi1 + " = lshr i64 " + av + ", 31");
                                        line("  " + t1 + " = add nuw nsw i64 " + lo1 + ", " + hi1);
                                        line("  " + lo2 + " = and i64 " + t1 + ", 2147483647");
                                        line("  " + hi2 + " = lshr i64 " + t1 + ", 31");
                                        line("  " + t2 + " = add nuw nsw i64 " + lo2 + ", " + hi2);
                                        line("  " + ism + " = icmp eq i64 " + t2 + ", 2147483647");
                                        line("  " + rp + " = select i1 " + ism + ", i64 0, i64 " + t2);
                                        line("  br label %" + l_d);
                                        line(l_n + ":");
                                        line("  " + rn + " = srem i64 " + av + ", 2147483647");
                                        line("  br label %" + l_d);
                                        line(l_d + ":");
                                        line("  " + res + " = phi i64 [ " + rp + ", %" + l_p + " ], [ " + rn + ", %" + l_n + " ]");
                                        if (in.type == Ty::Int48) {
                                            vname[vid] = res;
                                        } else {
                                            std::string bx = tmp("mfbx");
                                            line("  " + bx + " = call i64 @nb_box_int(i64 " + res + ")");
                                            vname[vid] = convert_from_boxed(bx, in.type);
                                        }
                                        fused = true;
                                    }
                                }
                                if (fused) {
                                    break;
                                }
                                if (ai.op == Op::DynAdd && ai.operands.size() == 2) {
                                    std::string da = as_boxed(ai.operands[0]);
                                    std::string db = as_boxed(ai.operands[1]);
                                    line("  " + raw + " = call i64 @aot_dyn_add_mod_m31(ptr %vm, i64 " + da + ", i64 " + db + ")");
                                    if (!both_scalar) {
                                        emit_check_bail();
                                    }
                                    vname[vid] = convert_from_boxed(raw, in.type);
                                    break;
                                }
                                std::string ab = as_boxed(in.operands[0]);
                                line("  " + raw + " = call i64 @aot_dyn_mod_m31(ptr %vm, i64 " + ab + ")");
                            } else {
                                std::string ab = as_boxed(in.operands[0]);
                                std::string bb = as_boxed(in.operands[1]);
                                line("  " + raw + " = call i64 @aot_dyn_mod(ptr %vm, i64 " + ab + ", i64 " + bb + ")");
                            }
                        } else {
                            const char *dfn = (in.op == Op::DynAdd) ? "@aot_dyn_add" : (in.op == Op::DynSub) ? "@aot_dyn_sub" : "@aot_dyn_mul";
                            std::string ab = as_boxed(in.operands[0]);
                            std::string bb = as_boxed(in.operands[1]);
                            line("  " + raw + " = call i64 " + std::string(dfn) + "(ptr %vm, i64 " + ab + ", i64 " + bb + ")");
                        }
                        if (!both_scalar) {
                            emit_check_bail();
                        }
                        vname[vid] = convert_from_boxed(raw, in.type);
                        break;
                    }
                    case Op::DynCmpLt:
                    case Op::DynCmpLe:
                    case Op::DynCmpGt:
                    case Op::DynCmpGe:
                    case Op::DynCmpEq:
                    case Op::DynCmpNe:
                    case Op::DynStrictCmpEq:
                    case Op::DynStrictCmpNe: {
                        const bool is_eq_op = (in.op == Op::DynCmpEq || in.op == Op::DynCmpNe || in.op == Op::DynStrictCmpEq || in.op == Op::DynStrictCmpNe);
                        const bool eq_true = (in.op == Op::DynCmpEq || in.op == Op::DynStrictCmpEq);
                        // unboxed int array element never equals Int48 for a hole or out of bounds value
                        if (is_eq_op) {
                            const ValueId op0 = in.operands[0];
                            const ValueId op1 = in.operands[1];
                            const bool l_ua_r_i48 = !ua_raw_i64[op0].empty() && f.inst(op1).type == Ty::Int48;
                            const bool l_i48_r_ua = !ua_raw_i64[op1].empty() && f.inst(op0).type == Ty::Int48;
                            if (l_ua_r_i48 || l_i48_r_ua) {
                                const std::string lhs = l_ua_r_i48 ? ua_raw_i64[op0] : as_i64(op0);
                                const std::string rhs = l_ua_r_i48 ? as_i64(op1) : ua_raw_i64[op1];
                                std::string r = tmp("uaeq");
                                line("  " + r + " = icmp " + std::string(eq_true ? "eq" : "ne") + " i64 " + lhs + ", " + rhs);
                                vname[vid] = r;
                                break;
                            }
                        }
                        std::string ab = as_boxed(in.operands[0]);
                        std::string bb = as_boxed(in.operands[1]);
                        const char *pred = (in.op == Op::DynCmpLt)                                  ? "slt"
                                           : (in.op == Op::DynCmpLe)                                ? "sle"
                                           : (in.op == Op::DynCmpGt)                                ? "sgt"
                                           : (in.op == Op::DynCmpGe)                                ? "sge"
                                           : (in.op == Op::DynCmpEq || in.op == Op::DynStrictCmpEq) ? "eq"
                                                                                                    : "ne";
                        const char *helper = (in.op == Op::DynCmpLt)         ? "jit_lt"
                                             : (in.op == Op::DynCmpLe)       ? "jit_le"
                                             : (in.op == Op::DynCmpGt)       ? "jit_gt"
                                             : (in.op == Op::DynCmpGe)       ? "jit_ge"
                                             : (in.op == Op::DynCmpEq)       ? "jit_eq"
                                             : (in.op == Op::DynCmpNe)       ? "jit_ne"
                                             : (in.op == Op::DynStrictCmpEq) ? "jit_strict_eq"
                                                                             : "jit_strict_ne";
                        const std::string slot = "%tmp_i1";
                        std::string l_fast = "dcf_" + std::to_string(tmp_id_++);
                        std::string l_slow = "dcs_" + std::to_string(tmp_id_++);
                        std::string l_done = "dcd_" + std::to_string(tmp_id_++);
                        if (is_eq_op) {
                            // fast equality for equal non-float values
                            std::string er = tmp("dcer"), nf = tmp("dcnf"), eok = tmp("dceok");
                            std::string l_eq_hit = "dceh_" + std::to_string(tmp_id_++);
                            std::string l_chk_int = "dcci_" + std::to_string(tmp_id_++);
                            line("  " + er + " = icmp eq i64 " + ab + ", " + bb);
                            line("  " + nf + " = icmp uge i64 " + ab + ", 18445336698825998336");
                            line("  " + eok + " = and i1 " + er + ", " + nf);
                            line("  br i1 " + eok + ", label %" + l_eq_hit + ", label %" + l_chk_int);
                            line(l_eq_hit + ":");
                            line("  store i1 " + std::string(eq_true ? "true" : "false") + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_chk_int + ":");
                            // fast unequal check for string literals
                            const Inst &in0 = f.inst(in.operands[0]);
                            const Inst &in1 = f.inst(in.operands[1]);
                            const bool a_cstr =
                                (in0.op == Op::LoadConst && in0.imm_u32 < fm.constants.size() && fm.constants[in0.imm_u32].type == Constant::Type::STRING &&
                                 fm.constants[in0.imm_u32].string_idx < chunk.strings.size());
                            const bool b_cstr =
                                (in1.op == Op::LoadConst && in1.imm_u32 < fm.constants.size() && fm.constants[in1.imm_u32].type == Constant::Type::STRING &&
                                 fm.constants[in1.imm_u32].string_idx < chunk.strings.size());
                            if (a_cstr != b_cstr) {
                                const std::string &other = a_cstr ? bb : ab;
                                const uint32_t lit_len = static_cast<uint32_t>(chunk.strings[fm.constants[(a_cstr ? in0 : in1).imm_u32].string_idx].size());
                                std::string oih = tmp("dsoh"), ohp = tmp("dshp"), ottp = tmp("dstp"), ott = tmp("dstt"), ois = tmp("dsis");
                                std::string oslp = tmp("dslp"), osl = tmp("dsll"), dlen = tmp("dsdl");
                                std::string l_chk_str = "dcschk_" + std::to_string(tmp_id_++);
                                std::string l_chk_len = "dcslen_" + std::to_string(tmp_id_++);
                                std::string l_ne_str = "dcsne_" + std::to_string(tmp_id_++);
                                line("  " + oih + " = call i1 @nb_is_heap(i64 " + other + ")");
                                line("  br i1 " + oih + ", label %" + l_chk_str + ", label %" + l_slow + ", !prof !7");
                                line(l_chk_str + ":");
                                line("  " + ohp + " = call ptr @nb_heap_ptr(i64 " + other + ")");
                                line("  " + ottp + " = getelementptr inbounds i8, ptr " + ohp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                                line("  " + ott + " = load i8, ptr " + ottp + ", !tbaa !5");
                                line("  " + ois + " = icmp eq i8 " + ott + ", " + std::to_string(tag._string));
                                line("  br i1 " + ois + ", label %" + l_chk_len + ", label %" + l_slow + ", !prof !7");
                                line(l_chk_len + ":");
                                line("  " + oslp + " = getelementptr inbounds i8, ptr " + ohp + ", i64 " + std::to_string(StringObjLenOff));
                                line("  " + osl + " = load i64, ptr " + oslp + ", !tbaa !5");
                                line("  " + dlen + " = icmp ne i64 " + osl + ", " + std::to_string(lit_len));
                                line("  br i1 " + dlen + ", label %" + l_ne_str + ", label %" + l_slow + ", !prof !7");
                                line(l_ne_str + ":");
                                line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
                                line("  store i1 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string r = tmp("dcr");
                                line("  " + r + " = load i1, ptr " + slot);
                                vname[vid] = r;
                                break;
                            }
                            // fast check against None for Int48 and Bool values
                            const bool a_none = (f.inst(in.operands[0]).type == Ty::None);
                            const bool b_none = (f.inst(in.operands[1]).type == Ty::None);
                            if (a_none || b_none) {
                                std::string other = a_none ? bb : ab;
                                std::string oii = tmp("dcoi");
                                std::string l_ne_hit = "dcnh_" + std::to_string(tmp_id_++);
                                line("  " + oii + " = call i1 @nb_is_int(i64 " + other + ")");
                                line("  br i1 " + oii + ", label %" + l_ne_hit + ", label %" + l_slow);
                                line(l_ne_hit + ":");
                                line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
                                line("  store i1 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string r = tmp("dcr");
                                line("  " + r + " = load i1, ptr " + slot);
                                vname[vid] = r;
                                break;
                            }
                        }
                        std::string ia = tmp("dc_ia"), ib = tmp("dc_ib"), both = tmp("dc_b");
                        line("  " + ia + " = call i1 @nb_is_int(i64 " + ab + ")");
                        line("  " + ib + " = call i1 @nb_is_int(i64 " + bb + ")");
                        line("  " + both + " = and i1 " + ia + ", " + ib);
                        line("  br i1 " + both + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                        line(l_fast + ":");
                        if (is_eq_op) {
                            // unequal Int48 values are guaranteed not equal
                            line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
                            line("  br label %" + l_done);
                        } else {
                            std::string ua = tmp("ua"), ub = tmp("ub"), cr = tmp("cr");
                            line("  " + ua + " = call i64 @nb_unbox_int(i64 " + ab + ")");
                            line("  " + ub + " = call i64 @nb_unbox_int(i64 " + bb + ")");
                            line("  " + cr + " = icmp " + std::string(pred) + " i64 " + ua + ", " + ub);
                            line("  store i1 " + cr + ", ptr " + slot);
                            line("  br label %" + l_done);
                        }
                        line(l_slow + ":");
                        std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
                        line("  store i1 " + sv + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_done + ":");
                        std::string r = tmp("dcr");
                        line("  " + r + " = load i1, ptr " + slot);
                        vname[vid] = r;
                        break;
                    }
                    case Op::LoadIndex: {
                        lowering.emit_load_index_case(b, vid, in);
                        break;
                    }
                    case Op::StoreIndex: {
                        lowering.emit_store_index_case(b, vid, in);
                        break;
                    }
                    case Op::CallMethod: {
                        lowering.emit_call_method_case(b, vid, in);
                        break;
                    }
                    case Op::Call: {
                        lowering.emit_call_case(b, vid, in);
                        break;
                    }
                    case Op::CallSpread:
                        vname[vid] = emit_stack_helper("jit_call_spread", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::MakeArray: {
                        if (skipped_json_make_arr.count(vid)) {
                            vname[vid] = "0";
                            break;
                        }
                        if (auto f2a = flat2d_ma_adj.find(vid); f2a != flat2d_ma_adj.end()) {
                            const auto &fi = flat2d_infos[f2a->second];
                            std::string id = std::to_string(fi.adj_slot);
                            std::string cp = tmp("f2cp");
                            line("  " + cp + " = load ptr, ptr %f2p_" + id);
                            line("  call void @free(ptr " + cp + ")");
                            line("  store ptr null, ptr %f2p_" + id);
                            line("  store i64 0, ptr %f2r_" + id);
                            line("  store i64 0, ptr %f2c_" + id);
                            vname[vid] = "0";
                            break;
                        }
                        if (auto f2r = flat2d_ma_row.find(vid); f2r != flat2d_ma_row.end()) {
                            const auto &fi = flat2d_infos[f2r->second];
                            line("  store i64 0, ptr %f2rl_" + std::to_string(fi.adj_slot));
                            vname[vid] = "0";
                            break;
                        }
                        auto mit = make_array_ua_slot.find(vid);
                        if (mit != make_array_ua_slot.end()) {
                            if (const_int_arr_global.count(mit->second)) {
                                vname[vid] = "0";
                                break;
                            }
                            std::string ss_id = std::to_string(mit->second);
                            std::string curp = tmp("uacp");
                            line("  " + curp + " = load ptr, ptr %uap_" + ss_id);
                            line("  call void @aot_ua_free(ptr " + curp + ", ptr %uas_" + ss_id + ")");
                            line("  store ptr %uas_" + ss_id + ", ptr %uap_" + ss_id);
                            line("  store i64 64, ptr %uac_" + ss_id);
                            const bool is_i32_ua = slot_ua_is_i32[mit->second];
                            const size_t n = in.operands.size();
                            if (n > 64) {
                                std::string gr = tmp("uagr"), np = tmp("uanp"), nc = tmp("uanc");
                                line(
                                    "  " + gr + " = call { ptr, i64 } " + std::string(is_i32_ua ? "@aot_ua_grow32" : "@aot_ua_grow") + "(ptr %uas_" + ss_id +
                                    ", ptr %uas_" + ss_id + ", i64 0, i64 64, i64 " + std::to_string(n) + ") #0"
                                );
                                line("  " + np + " = extractvalue { ptr, i64 } " + gr + ", 0");
                                line("  " + nc + " = extractvalue { ptr, i64 } " + gr + ", 1");
                                line("  store ptr " + np + ", ptr %uap_" + ss_id);
                                line("  store i64 " + nc + ", ptr %uac_" + ss_id);
                            }
                            if (n > 0) {
                                std::string wp = tmp("uawp");
                                line("  " + wp + " = load ptr, ptr %uap_" + ss_id);
                                for (size_t i = 0; i < n; ++i) {
                                    std::string v = slot_ua_is_boxed[mit->second] ? as_boxed(in.operands[i]) : as_i64(in.operands[i]);
                                    std::string ep = tmp("uaep");
                                    if (is_i32_ua) {
                                        std::string v32 = tmp("uav32");
                                        line("  " + v32 + " = trunc i64 " + v + " to i32");
                                        line("  " + ep + " = getelementptr inbounds i32, ptr " + wp + ", i64 " + std::to_string(i));
                                        line("  store i32 " + v32 + ", ptr " + ep);
                                    } else {
                                        line("  " + ep + " = getelementptr inbounds i64, ptr " + wp + ", i64 " + std::to_string(i));
                                        line("  store i64 " + v + ", ptr " + ep);
                                    }
                                }
                            }
                            line("  store i64 " + std::to_string(n) + ", ptr %ual_" + ss_id);
                            vname[vid] = "0";
                            break;
                        }
                        if ((in.imm_u32 == 0 && in.operands.empty() && !fast_no_stack) || (in.imm_u32 == 3 && in.operands.size() == 3 && !fast_no_stack)) {
                            std::string av = tmp("arrv");
                            if (in.imm_u32 == 0) {
                                line("  " + av + " = call i64 @jit_make_array_reserved_raw(i32 4)");
                            } else {
                                std::string a0 = as_boxed(in.operands[0]);
                                std::string a1 = as_boxed(in.operands[1]);
                                std::string a2 = as_boxed(in.operands[2]);
                                line("  " + av + " = call i64 @aot_make_array_3_raw(i64 " + a0 + ", i64 " + a1 + ", i64 " + a2 + ")");
                            }
                            std::string gtp = tmp("agtp"), gt = tmp("agt"), gtv = tmp("agtv"), gtc = tmp("agtc");
                            std::string l_gc = "agc_" + std::to_string(tmp_id_++);
                            std::string l_ok = "agok_" + std::to_string(tmp_id_++);
                            line("  " + gtp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMAotGcTriggerOff));
                            line("  " + gt + " = load ptr, ptr " + gtp);
                            line("  " + gtv + " = load i8, ptr " + gt);
                            line("  " + gtc + " = icmp ne i8 " + gtv + ", 0");
                            line("  br i1 " + gtc + ", label %" + l_gc + ", label %" + l_ok + ", !prof !8");
                            line(l_gc + ":");
                            std::string gbase = tmp("agsp"), gep = tmp("agep"), gne = tmp("agne"), gepp = tmp("agepp");
                            line("  " + gbase + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  " + gep + " = getelementptr i64, ptr " + gbase + ", i64 0");
                            line("  store i64 " + av + ", ptr " + gep);
                            line("  " + gne + " = getelementptr i64, ptr " + gbase + ", i64 1");
                            line("  " + gepp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  store ptr " + gne + ", ptr " + gepp);
                            line("  call void @jit_safepoint_keep(ptr %vm) #0");
                            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  br label %" + l_ok);
                            line(l_ok + ":");
                            vname[vid] = convert_from_boxed(av, in.type);
                            break;
                        }
                        vname[vid] = emit_stack_helper("jit_make_array", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    }
                    case Op::ArrayPush:
                        vname[vid] = emit_stack_helper("jit_array_push", in.operands, "", true, in.type);
                        break;
                    case Op::ArraySpread:
                        vname[vid] = emit_stack_helper("jit_array_spread", in.operands, "", true, in.type);
                        break;
                    case Op::MakeObject: {
                        if (skipped_json_make_obj.count(vid)) {
                            vname[vid] = "0";
                            break;
                        }
                        const uint32_t n_pairs = in.imm_u32;
                        bool can_shape_inline = (n_pairs >= 1 && n_pairs <= 6 && in.operands.size() == n_pairs * 2);
                        uint32_t sidx[6] = {0, 0, 0, 0, 0, 0};
                        if (can_shape_inline) {
                            for (uint32_t p = 0; p < n_pairs; ++p) {
                                const Inst &kin = f.inst(in.operands[p * 2]);
                                if (kin.op != Op::LoadConst || kin.imm_u32 >= fm.constants.size() || fm.constants[kin.imm_u32].type != Constant::Type::STRING) {
                                    can_shape_inline = false;
                                    break;
                                }
                                sidx[p] = fm.constants[kin.imm_u32].string_idx;
                                for (uint32_t q = 0; q < p; ++q) {
                                    if (sidx[q] == sidx[p]) {
                                        can_shape_inline = false;
                                        break;
                                    }
                                }
                                if (!can_shape_inline) {
                                    break;
                                }
                            }
                        }
                        if (can_shape_inline) {
                            std::string v[6] = {"0", "0", "0", "0", "0", "0"};
                            for (uint32_t p = 0; p < n_pairs; ++p) {
                                v[p] = as_boxed(in.operands[p * 2 + 1]);
                            }
                            uint64_t site_id = obj_site_id_++;
                            std::string gname = "@aot_obj_shape_" + std::to_string(site_id);
                            module_globals_.push_back(gname + " = internal global ptr null, align 8");
                            uint64_t s01 = static_cast<uint64_t>(sidx[0]) | (static_cast<uint64_t>(sidx[1]) << 32);
                            uint64_t s23 = static_cast<uint64_t>(sidx[2]) | (static_cast<uint64_t>(sidx[3]) << 32);
                            uint64_t s45 = static_cast<uint64_t>(sidx[4]) | (static_cast<uint64_t>(sidx[5]) << 32);
                            std::string sh0 = tmp("osh0"), isnull = tmp("oshn"), sh1 = tmp("osh1"), sh = tmp("osh");
                            std::string l_init = "oshi_" + std::to_string(tmp_id_++);
                            std::string l_alloc = "osha_" + std::to_string(tmp_id_++);
                            line("  " + sh0 + " = load ptr, ptr " + gname);
                            line("  " + isnull + " = icmp eq ptr " + sh0 + ", null");
                            line("  br i1 " + isnull + ", label %" + l_init + ", label %" + l_alloc + ", !prof !8");
                            line(l_init + ":");
                            if (n_pairs <= 4) {
                                line(
                                    "  " + sh1 + " = call ptr @aot_object_shape_for_site(ptr %vm, ptr " + gname + ", i32 " + std::to_string(n_pairs) +
                                    ", i64 " + std::to_string(s01) + ", i64 " + std::to_string(s23) + ") #0"
                                );
                            } else {
                                line(
                                    "  " + sh1 + " = call ptr @aot_object_shape_for_site6(ptr %vm, ptr " + gname + ", i32 " + std::to_string(n_pairs) +
                                    ", i64 " + std::to_string(s01) + ", i64 " + std::to_string(s23) + ", i64 " + std::to_string(s45) + ") #0"
                                );
                            }
                            line("  store ptr " + sh1 + ", ptr " + gname);
                            line("  br label %" + l_alloc);
                            line(l_alloc + ":");
                            line("  " + sh + " = load ptr, ptr " + gname);
                            std::string objv = tmp("objv");
                            if (n_pairs <= 4) {
                                line(
                                    "  " + objv + " = call i64 @aot_make_object_shaped_direct(ptr " + sh + ", i32 " + std::to_string(n_pairs) + ", i64 " +
                                    v[0] + ", i64 " + v[1] + ", i64 " + v[2] + ", i64 " + v[3] + ")"
                                );
                            } else {
                                line(
                                    "  " + objv + " = call i64 @jit_make_object_shaped_raw6(ptr " + sh + ", i32 " + std::to_string(n_pairs) + ", i64 " + v[0] +
                                    ", i64 " + v[1] + ", i64 " + v[2] + ", i64 " + v[3] + ", i64 " + v[4] + ", i64 " + v[5] + ")"
                                );
                            }
                            // check GC trigger byte after allocation
                            std::string gtp = tmp("gtp"), gt = tmp("gt"), gtv = tmp("gtv"), gtc = tmp("gtc");
                            std::string l_gc = "ogc_" + std::to_string(tmp_id_++);
                            std::string l_ok = "ogok_" + std::to_string(tmp_id_++);
                            line("  " + gtp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMAotGcTriggerOff));
                            line("  " + gt + " = load ptr, ptr " + gtp);
                            line("  " + gtv + " = load i8, ptr " + gt);
                            line("  " + gtc + " = icmp ne i8 " + gtv + ", 0");
                            line("  br i1 " + gtc + ", label %" + l_gc + ", label %" + l_ok + ", !prof !8");
                            line(l_gc + ":");
                            if (lazy_1slot_gc) {
                                std::string edp = tmp("ogedp"), ed = tmp("oged"), gne = tmp("ogne");
                                line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                line("  " + ed + " = load ptr, ptr " + edp);
                                line("  store i64 " + objv + ", ptr " + ed);
                                line("  " + gne + " = getelementptr i64, ptr " + ed + ", i64 1");
                                line("  store ptr " + gne + ", ptr " + edp);
                                line("  call void @jit_safepoint_keep(ptr %vm) #0");
                                std::string ed2 = tmp("oged2"), edr = tmp("ogedr");
                                line("  " + ed2 + " = load ptr, ptr " + edp);
                                line("  " + edr + " = getelementptr i64, ptr " + ed2 + ", i64 -1");
                                line("  store ptr " + edr + ", ptr " + edp);
                            } else {
                                std::string gbase = tmp("gsp"), gep = tmp("gep"), gne = tmp("gne"), gepp = tmp("gepp");
                                line("  " + gbase + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                line("  store i64 " + objv + ", ptr " + gbase);
                                line("  " + gne + " = getelementptr inbounds i64, ptr " + gbase + ", i64 1");
                                line("  " + gepp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                line("  store ptr " + gne + ", ptr " + gepp);
                                line("  call void @jit_safepoint_keep(ptr %vm) #0");
                                line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            }
                            line("  br label %" + l_ok);
                            line(l_ok + ":");
                            vname[vid] = convert_from_boxed(objv, in.type);
                            break;
                        }
                        std::string site_name = "@aot_obj_site_" + std::to_string(obj_site_id_++);
                        module_globals_.push_back(site_name + " = internal global i8 0, align 1");
                        vname[vid] =
                            emit_stack_helper("aot_make_object_site", in.operands, ", i32 " + std::to_string(in.imm_u32) + ", ptr " + site_name, true, in.type);
                        break;
                    }
                    case Op::ObjectSpread:
                        vname[vid] = emit_stack_helper("jit_object_spread", in.operands, "", true, in.type);
                        break;
                    case Op::ObjectSet:
                        vname[vid] = emit_stack_helper("jit_object_set", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::MakeClosure: {
                        const uint32_t pc = static_cast<uint32_t>(in.bytecode_pc);
                        if (pc + 5 > fm.code.size()) {
                            return false;
                        }
                        const uint16_t cap_count = static_cast<uint16_t>((fm.code[pc + 3] << 8) | fm.code[pc + 4]);
                        const size_t desc_len = 5 + static_cast<size_t>(cap_count) * 3;
                        if (pc + desc_len > fm.code.size()) {
                            return false;
                        }
                        std::string desc_name = "@aot_closure_site_" + std::to_string(obj_site_id_++);
                        emit_private_bytes_global(desc_name, fm.code.data() + pc, desc_len, 1);
                        vname[vid] = emit_stack_helper("jit_make_closure", in.operands, ", ptr " + desc_name, true, in.type);
                        break;
                    }
                    case Op::StrConcat: {
                        if (in.imm_u32 == 0 && in.operands.size() == 2 && f.inst(in.operands[1]).type == Ty::Int48) {
                            std::string sb = as_boxed(in.operands[0]);
                            std::string iv = as_i64(in.operands[1]);
                            // per-site cache for short constant string plus small int concatenation
                            const Inst &lhs_in = f.inst(in.operands[0]);
                            bool has_site_cache = false;
                            std::string sc_gname;
                            if (lhs_in.op == Op::LoadConst && lhs_in.imm_u32 < fm.constants.size() &&
                                fm.constants[lhs_in.imm_u32].type == Constant::Type::STRING) {
                                const uint32_t sidx = fm.constants[lhs_in.imm_u32].string_idx;
                                if (sidx < chunk.strings.size() && chunk.strings[sidx].size() >= 1 && chunk.strings[sidx].size() <= 4) {
                                    has_site_cache = true;
                                    sc_gname = "@aot_sc_" + std::to_string(obj_site_id_++);
                                    module_globals_.push_back(sc_gname + " = internal global [16 x i64] zeroinitializer, align 8");
                                }
                            }
                            if (has_site_cache) {
                                std::string rng = tmp("scrng"), sc_ep = tmp("scep"), sc_v = tmp("scv"), sc_ok = tmp("scok");
                                std::string l_chk = "scck_" + std::to_string(tmp_id_++);
                                std::string l_hit = "scht_" + std::to_string(tmp_id_++);
                                std::string l_miss = "scms_" + std::to_string(tmp_id_++);
                                std::string l_mfill = "scmf_" + std::to_string(tmp_id_++);
                                std::string l_mslow = "scml_" + std::to_string(tmp_id_++);
                                std::string l_msjoin = "scmj_" + std::to_string(tmp_id_++);
                                std::string l_done = "scdn_" + std::to_string(tmp_id_++);
                                line("  " + rng + " = icmp ult i64 " + iv + ", 16");
                                line("  br i1 " + rng + ", label %" + l_chk + ", label %" + l_miss + ", !prof !7");
                                line(l_chk + ":");
                                line("  " + sc_ep + " = getelementptr inbounds [16 x i64], ptr " + sc_gname + ", i64 0, i64 " + iv);
                                line("  " + sc_v + " = load i64, ptr " + sc_ep + ", !tbaa !4");
                                line("  " + sc_ok + " = icmp ne i64 " + sc_v + ", 0");
                                line("  br i1 " + sc_ok + ", label %" + l_hit + ", label %" + l_miss + ", !prof !7");
                                line(l_hit + ":");
                                line("  br label %" + l_done);
                                line(l_miss + ":");
                                std::string cv = tmp("scsi"), cok = tmp("scsok");
                                line("  " + cv + " = call i64 @aot_str_concat_str_int_raw(i64 " + sb + ", i64 " + iv + ")");
                                line("  " + cok + " = icmp ne i64 " + cv + ", -1");
                                line("  br i1 " + cok + ", label %" + l_mfill + ", label %" + l_mslow + ", !prof !7");
                                line(l_mfill + ":");
                                std::string l_st = "scst_" + std::to_string(tmp_id_++), l_nost = "scns_" + std::to_string(tmp_id_++);
                                line("  br i1 " + rng + ", label %" + l_st + ", label %" + l_nost + ", !prof !7");
                                line(l_st + ":");
                                std::string st_ep = tmp("scsep");
                                line("  " + st_ep + " = getelementptr inbounds [16 x i64], ptr " + sc_gname + ", i64 0, i64 " + iv);
                                line("  store i64 " + cv + ", ptr " + st_ep + ", !tbaa !4");
                                line("  br label %" + l_done);
                                line(l_nost + ":");
                                line("  br label %" + l_done);
                                line(l_mslow + ":");
                                std::string sv = emit_stack_helper("jit_str_concat", in.operands, "", true, Ty::Unknown, true);
                                line("  br label %" + l_msjoin);
                                line(l_msjoin + ":");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("scsir");
                                line(
                                    "  " + raw + " = phi i64 [ " + sc_v + ", %" + l_hit + " ], [ " + cv + ", %" + l_st + " ], [ " + cv + ", %" + l_nost +
                                    " ], [ " + sv + ", %" + l_msjoin + " ]"
                                );
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                            std::string cv = tmp("scsi"), cok = tmp("scsok");
                            std::string l_fast = "scsif_" + std::to_string(tmp_id_++);
                            std::string l_slow = "scsis_" + std::to_string(tmp_id_++);
                            std::string l_sjoin = "scsij_" + std::to_string(tmp_id_++);
                            std::string l_done = "scsid_" + std::to_string(tmp_id_++);
                            line("  " + cv + " = call i64 @aot_str_concat_str_int_raw(i64 " + sb + ", i64 " + iv + ")");
                            line("  " + cok + " = icmp ne i64 " + cv + ", -1");
                            line("  br i1 " + cok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_str_concat", in.operands, "", true, Ty::Unknown, true);
                            line("  br label %" + l_sjoin);
                            line(l_sjoin + ":");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("scsir");
                            line("  " + raw + " = phi i64 [ " + cv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // choose the concat mode for in-place or chain heads
                        const char *fn = (in.imm_u32 == 1) ? "jit_str_concat_inplace" : (in.imm_u32 == 2) ? "jit_str_concat_chain_head" : "jit_str_concat";
                        vname[vid] = emit_stack_helper(fn, in.operands, "", true, in.type);
                        break;
                    }
                    case Op::StrConcatN: {
                        auto sit = strconcat_stack_slot.find(vid);
                        if (sit != strconcat_stack_slot.end()) {
                            std::string ss_id = std::to_string(sit->second);
                            for (size_t i = 0; i < in.operands.size(); ++i) {
                                std::string bv = as_boxed(in.operands[i]);
                                std::string ap = tmp("ssap");
                                line("  " + ap + " = getelementptr inbounds i64, ptr %ssa_" + ss_id + ", i64 " + std::to_string(i));
                                line("  store i64 " + bv + ", ptr " + ap);
                            }
                            std::string rlen = tmp("ssrl"), ok = tmp("ssrok");
                            std::string l_slow = "scns_" + std::to_string(tmp_id_++);
                            std::string l_done = "scnd_" + std::to_string(tmp_id_++);
                            line(
                                "  " + rlen + " = call i64 @aot_str_concat_to_buf(ptr %ssa_" + ss_id + ", i32 " + std::to_string(in.imm_u32) + ", ptr %ssb_" +
                                ss_id + ", i64 512)"
                            );
                            line("  store i64 " + rlen + ", ptr %ssl_" + ss_id);
                            line("  " + ok + " = icmp sge i64 " + rlen + ", 0");
                            line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %tmp_i64");
                            line("  br i1 " + ok + ", label %" + l_done + ", label %" + l_slow + ", !prof !7");
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_str_concat_n", in.operands, ", i32 " + std::to_string(in.imm_u32), true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr %tmp_i64");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("scnr");
                            line("  " + raw + " = load i64, ptr %tmp_i64");
                            vname[vid] = raw;
                            break;
                        }
                        vname[vid] = emit_stack_helper("jit_str_concat_n", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    }
                    case Op::SubstrToNumber: {
                        if (in.operands.size() == 2 && f.inst(in.operands[1]).type == Ty::Int48) {
                            int sl_s = sslice_slot_of(in.operands[0]);
                            if (sl_s >= 0) {
                                std::string sl_id = std::to_string(sl_s);
                                std::string pos = as_i64(in.operands[1]);
                                const std::string slot = "%tmp_i64";
                                std::string ln = tmp("stsln"), okb = tmp("stsok");
                                std::string l_buf = "stsb_" + std::to_string(tmp_id_++);
                                std::string l_fast = "stsf_" + std::to_string(tmp_id_++);
                                std::string l_slow = "stss_" + std::to_string(tmp_id_++);
                                std::string l_done = "stsd_" + std::to_string(tmp_id_++);
                                line("  " + ln + " = load i64, ptr %sll_" + sl_id);
                                line("  " + okb + " = icmp sge i64 " + ln + ", 0");
                                line("  br i1 " + okb + ", label %" + l_buf + ", label %" + l_slow + ", !prof !7");
                                line(l_buf + ":");
                                std::string sp = tmp("stsp"), rv = tmp("stsrv"), ok = tmp("stsrok");
                                line("  " + sp + " = load ptr, ptr %slp_" + sl_id);
                                line("  " + rv + " = call i64 @aot_slice_substr_to_number_raw(ptr " + sp + ", i64 " + ln + ", i64 " + pos + ")");
                                line("  " + ok + " = icmp ne i64 " + rv + ", -1");
                                line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                                line(l_fast + ":");
                                line("  store i64 " + rv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = emit_stack_helper("jit_substr_to_number", in.operands, "", true, Ty::Unknown, true);
                                line("  store i64 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("stsrw");
                                line("  " + raw + " = load i64, ptr " + slot);
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                            std::string sb = as_boxed(in.operands[0]);
                            std::string pos = as_i64(in.operands[1]);
                            const std::string slot = "%tmp_i64";
                            std::string rv = tmp("stnr"), ok = tmp("stnok");
                            std::string l_fast = "stnf_" + std::to_string(tmp_id_++);
                            std::string l_slow = "stns_" + std::to_string(tmp_id_++);
                            std::string l_done = "stnd_" + std::to_string(tmp_id_++);
                            line("  " + rv + " = call i64 @aot_substr_to_number_raw(i64 " + sb + ", i64 " + pos + ")");
                            line("  " + ok + " = icmp ne i64 " + rv + ", -1");
                            line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            line("  store i64 " + rv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_substr_to_number", in.operands, "", true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("stnrw");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        vname[vid] = emit_stack_helper("jit_substr_to_number", in.operands, "", true, in.type);
                        break;
                    }
                    case Op::StrAppendSlot: {
                        block_ua_raw.erase(in.imm_u32);
                        vname[vid] = emit_stack_helper("jit_str_append_slot", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        if (in.imm_u32 < num_slots && slot_wt_alloca[in.imm_u32]) {
                            std::string p = tmp("sap"), rv = tmp("sar");
                            line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(in.imm_u32) + ")");
                            line("  " + rv + " = load i64, ptr " + p);
                            line("  store i64 " + rv + ", ptr %slot_" + std::to_string(in.imm_u32));
                        }
                        break;
                    }
                    case Op::StrAppendGlobal:
                        vname[vid] = emit_stack_helper("jit_str_append_global", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::FormatValue:
                        vname[vid] = emit_stack_helper("jit_format_value", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::IterArray: {
                        // skip allocation when IterArray receives an ArrayObj
                        std::string xb = as_boxed(in.operands[0]);
                        const std::string slot = "%tmp_i64";
                        std::string ih = tmp("iah");
                        std::string l_hp = "iahp_" + std::to_string(tmp_id_++);
                        std::string l_fast = "iaf_" + std::to_string(tmp_id_++);
                        std::string l_slow = "ias_" + std::to_string(tmp_id_++);
                        std::string l_done = "iad_" + std::to_string(tmp_id_++);
                        line("  " + ih + " = call i1 @nb_is_heap(i64 " + xb + ")");
                        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
                        line(l_hp + ":");
                        std::string hp = tmp("iahp"), ttp = tmp("iattp"), tt = tmp("iatt"), isa = tmp("iaisa");
                        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + xb + ")");
                        line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                        line("  " + isa + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                        line("  br i1 " + isa + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                        line(l_fast + ":");
                        line("  store i64 " + xb + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_slow + ":");
                        std::string sv = emit_stack_helper("jit_iter_array", in.operands, "", true, Ty::Unknown, true);
                        line("  store i64 " + sv + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_done + ":");
                        std::string raw = tmp("iar");
                        line("  " + raw + " = load i64, ptr " + slot);
                        if (auto ias = iter_arr_def_slot.find(vid); ias != iter_arr_def_slot.end()) {
                            const std::string sid = std::to_string(ias->second);
                            std::string ahp = tmp("iahdr"), bp = tmp("iabp"), ep = tmp("iaep");
                            std::string bg = tmp("iabg"), ed = tmp("iaed"), bi = tmp("iabi"), ei = tmp("iaei"), df = tmp("iadf"), ln = tmp("ialn");
                            line("  " + ahp + " = call ptr @nb_heap_ptr(i64 " + raw + ")");
                            line("  " + bp + " = getelementptr inbounds i8, ptr " + ahp + ", i64 " + std::to_string(ArrayVecStartOff));
                            line("  " + ep + " = getelementptr inbounds i8, ptr " + ahp + ", i64 " + std::to_string(ArrayVecFinishOff));
                            line("  " + bg + " = load ptr, ptr " + bp + ", !tbaa !5");
                            line("  " + ed + " = load ptr, ptr " + ep + ", !tbaa !5");
                            line("  " + bi + " = ptrtoint ptr " + bg + " to i64");
                            line("  " + ei + " = ptrtoint ptr " + ed + " to i64");
                            line("  " + df + " = sub i64 " + ei + ", " + bi);
                            line("  " + ln + " = lshr i64 " + df + ", 3");
                            line("  store ptr " + bg + ", ptr %ia_beg_" + sid);
                            line("  store i64 " + ln + ", ptr %ia_len_" + sid);
                        }
                        vname[vid] = convert_from_boxed(raw, in.type);
                        break;
                    }
                    case Op::LoadProperty: {
                        lowering.emit_load_property_case(b, vid, in);
                        break;
                    }
                    case Op::StoreProperty:
                        vname[vid] = emit_stack_helper("jit_set_property", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::LoadCapture:
                        vname[vid] = emit_stack_helper("jit_load_capture", {}, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::StoreCapture:
                        emit_stack_helper("jit_store_capture", in.operands, ", i32 " + std::to_string(in.imm_u32), false, Ty::Unknown);
                        break;
                    case Op::LoadBuiltin:
                        vname[vid] = emit_stack_helper("jit_load_builtin", {}, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::LoadThis:
                        vname[vid] = emit_stack_helper("jit_load_this", {}, "", true, in.type);
                        break;
                    case Op::NewInstance:
                        vname[vid] = emit_stack_helper(
                            "jit_new_instance",
                            in.operands,
                            ", i32 " + std::to_string(in.imm_u32) + ", i32 " + std::to_string(static_cast<uint32_t>(in.imm_int)),
                            true,
                            in.type
                        );
                        break;
                    case Op::VariantTag:
                        vname[vid] = emit_stack_helper("jit_variant_tag", in.operands, "", true, in.type);
                        break;
                    case Op::VariantEnum:
                        vname[vid] = emit_stack_helper("jit_variant_enum", in.operands, "", true, in.type);
                        break;
                    case Op::VariantData:
                        vname[vid] = emit_stack_helper("jit_variant_data", in.operands, "", true, in.type);
                        break;
                    case Op::MakeRegex:
                        vname[vid] = emit_stack_helper(
                            "jit_make_regex",
                            {},
                            ", i32 " + std::to_string(in.imm_u32) + ", i32 " + std::to_string(static_cast<uint32_t>(in.imm_int)),
                            true,
                            in.type
                        );
                        break;
                    case Op::Spawn:
                        vname[vid] = emit_stack_helper("jit_spawn", in.operands, "", true, in.type);
                        break;
                    case Op::MakeKvPairs:
                        vname[vid] = emit_stack_helper("jit_make_kv_pairs", in.operands, "", true, in.type);
                        break;
                    case Op::CheckType: {
                        if (skipped_json_transparent.count(vid)) {
                            const ValueId src = in.operands[0];
                            if (in.type == f.inst(src).type) {
                                vname[vid] = get_val(src);
                            } else if (in.type == Ty::Int48) {
                                vname[vid] = as_i64(src);
                            } else if (in.type == Ty::Float) {
                                vname[vid] = as_f64(src);
                            } else if (in.type == Ty::Bool) {
                                vname[vid] = as_i1(src);
                            } else {
                                vname[vid] = as_boxed(src);
                            }
                            break;
                        }
                        const std::string tn = (in.imm_u32 < chunk.strings.size()) ? chunk.strings[in.imm_u32] : "";
                        if (!in.operands.empty()) {
                            const Inst &src = f.inst(in.operands[0]);
                            if (src.op == Op::LoadSlot && src.imm_u32 < orig_slots && slot_unboxed_arr[src.imm_u32] &&
                                ua_check_type_satisfied(in.imm_u32, !slot_ua_is_boxed[src.imm_u32])) {
                                vname[vid] = "0";
                                break;
                            }
                        }
                        if (tn == "any" || tn == "unknown") {
                            // top types are always satisfied
                            if (in.type == f.inst(in.operands[0]).type) {
                                vname[vid] = vname[in.operands[0]];
                            } else {
                                vname[vid] = convert_from_boxed(as_boxed(in.operands[0]), in.type);
                            }
                            break;
                        }
                        Ty expected_ty = Ty::Unknown;
                        if (tn == "int") {
                            expected_ty = Ty::Int48;
                        } else if (tn == "float") {
                            expected_ty = Ty::Float;
                        } else if (tn == "number") {
                            expected_ty = Ty::Number;
                        } else if (tn == "bool") {
                            expected_ty = Ty::Bool;
                        } else if (tn == "null") {
                            expected_ty = Ty::None;
                        }

                        const Ty src_ty = f.inst(in.operands[0]).type;
                        const bool satisfied =
                            (expected_ty != Ty::Unknown && src_ty == expected_ty) ||
                            ((expected_ty == Ty::Float || expected_ty == Ty::Number) && (src_ty == Ty::Int48 || src_ty == Ty::Float || src_ty == Ty::Number));
                        if (satisfied) {
                            // type check is known at compile time
                            if (in.type == src_ty) {
                                vname[vid] = vname[in.operands[0]];
                            } else {
                                vname[vid] = convert_from_boxed(as_boxed(in.operands[0]), in.type);
                            }
                            break;
                        }
                        auto emit_check_fail_slow = [&](const std::string &bx, const std::string &l_ok, const std::string &l_fail) {
                            line(l_fail + ":");
                            const uint64_t ctx_pc = (static_cast<uint64_t>(static_cast<uint32_t>(in.imm_int)) << 32) | static_cast<uint32_t>(in.bytecode_pc);
                            emit_stack_helper(
                                "jit_check_type_aot",
                                in.operands,
                                ", i32 " + std::to_string(in.imm_u32) + ", i64 " + std::to_string(ctx_pc),
                                true,
                                Ty::Unknown,
                                true
                            );
                            line("  br label %" + l_ok);
                            line(l_ok + ":");
                            vname[vid] = convert_from_boxed(bx, in.type);
                        };
                        if (tn == "string" || tn == "array" || tn == "Array" || tn == "any[]") {
                            const auto expected_tag = (tn == "string") ? tag._string : tag._array;
                            std::string bx = as_boxed(in.operands[0]);
                            std::string ih = tmp("cts_h"), hp = tmp("cts_p"), ttp = tmp("cts_tp"), tt = tmp("cts_t"), iss = tmp("cts_ok");
                            std::string l_hp = "ctsh_" + std::to_string(tmp_id_++);
                            std::string l_ok = "ctok_" + std::to_string(tmp_id_++);
                            std::string l_fail = "ctfl_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + bx + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_fail + ", !prof !7");
                            line(l_hp + ":");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + bx + ")");
                            line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                            line("  " + iss + " = icmp eq i8 " + tt + ", " + std::to_string(expected_tag));
                            line("  br i1 " + iss + ", label %" + l_ok + ", label %" + l_fail + ", !prof !7");
                            emit_check_fail_slow(bx, l_ok, l_fail);
                            break;
                        }
                        if (expected_ty != Ty::Unknown) {
                            // inline tag check with cold helper fallback
                            std::string bx = as_boxed(in.operands[0]);
                            std::string ok_c;
                            if (expected_ty == Ty::Int48) {
                                ok_c = tmp("cti");
                                line("  " + ok_c + " = call i1 @nb_is_int(i64 " + bx + ")");
                            } else if (expected_ty == Ty::Bool) {
                                std::string sh = tmp("ctsh");
                                ok_c = tmp("ctb");
                                line("  " + sh + " = lshr i64 " + bx + ", 48");
                                line("  " + ok_c + " = icmp eq i64 " + sh + ", " + std::to_string(tag._bool));
                            } else if (expected_ty == Ty::None) {
                                std::string sh = tmp("ctsh");
                                ok_c = tmp("ctn");
                                line("  " + sh + " = lshr i64 " + bx + ", 48");
                                line("  " + ok_c + " = icmp eq i64 " + sh + ", " + std::to_string(tag._none));
                            } else if (expected_ty == Ty::Number || expected_ty == Ty::Float) {
                                std::string sh = tmp("ctsh"), isf = tmp("ctfl"), isi = tmp("ctin");
                                ok_c = tmp("ctnm");
                                line("  " + sh + " = lshr i64 " + bx + ", 48");
                                line("  " + isf + " = icmp ult i64 " + sh + ", " + std::to_string(tag._heap));
                                line("  " + isi + " = call i1 @nb_is_int(i64 " + bx + ")");
                                line("  " + ok_c + " = or i1 " + isf + ", " + isi);
                            }
                            std::string l_ok = "ctok_" + std::to_string(tmp_id_++);
                            std::string l_fail = "ctfl_" + std::to_string(tmp_id_++);
                            line("  br i1 " + ok_c + ", label %" + l_ok + ", label %" + l_fail + ", !prof !7");
                            emit_check_fail_slow(bx, l_ok, l_fail);
                            break;
                        }
                        const uint64_t ctx_pc = (static_cast<uint64_t>(static_cast<uint32_t>(in.imm_int)) << 32) | static_cast<uint32_t>(in.bytecode_pc);
                        const char *chk_helper = aot_type_check_is_simple(tn) ? "jit_check_type_aot" : "jit_check_type";
                        vname[vid] = emit_stack_helper(
                            chk_helper, in.operands, ", i32 " + std::to_string(in.imm_u32) + ", i64 " + std::to_string(ctx_pc), true, in.type
                        );
                        break;
                    }
                    case Op::CloseUpvalues:
                        emit_stack_helper("jit_close_upvalues", {}, ", i32 " + std::to_string(in.imm_u32), false, Ty::Unknown);
                        break;
                    case Op::Pow:
                        vname[vid] = emit_stack_helper("jit_pow", in.operands, "", true, in.type);
                        break;
                    default:
                        return false;
                }
                if (delegate_prepare_vids.count(vid)) {
                    std::string dvprep = as_boxed(vid);
                    line("  call void @aot_delegate_prepare(ptr %vm, i64 " + dvprep + ")");
                }
                if (lazy_1slot_gc && gc_root_slot[vid] == 0 && !vname[vid].empty()) {
                    std::string edp = tmp("lgredp"), capp = tmp("lgrcap"), ed = tmp("lgred"), cap = tmp("lgrc");
                    std::string need = tmp("lgrn"), ok = tmp("lgrok");
                    std::string l_res = "lgrres_" + std::to_string(tmp_id_++);
                    std::string l_psh = "lgrpsh_" + std::to_string(tmp_id_++);
                    line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                    line("  " + capp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackCapacityOff));
                    line("  " + ed + " = load ptr, ptr " + edp);
                    line("  " + cap + " = load ptr, ptr " + capp);
                    line("  " + need + " = getelementptr i64, ptr " + ed + ", i64 64");
                    line("  " + ok + " = icmp ult ptr " + need + ", " + cap);
                    line("  br i1 " + ok + ", label %" + l_psh + ", label %" + l_res + ", !prof !7");
                    line(l_res + ":");
                    line("  call void @jit_reserve(ptr %vm, i32 64) #0");
                    emit_check_bail();
                    line("  br label %" + l_psh);
                    line(l_psh + ":");
                    std::string ed2 = tmp("lgred2"), ed3 = tmp("lgred3");
                    line("  " + ed2 + " = load ptr, ptr " + edp);
                    line("  store i64 " + vname[vid] + ", ptr " + ed2);
                    line("  " + ed3 + " = getelementptr i64, ptr " + ed2 + ", i64 1");
                    line("  store ptr " + ed3 + ", ptr " + edp);
                    line("  store i1 true, ptr %lazy_gc_pushed");
                } else if (!fast_no_stack && !lazy_1slot_gc && gc_root_slot[vid] != UINT32_MAX && !vname[vid].empty()) {
                    std::string gp = tmp("gcr");
                    line("  " + gp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(gc_root_slot[vid]) + ")");
                    line("  store i64 " + vname[vid] + ", ptr " + gp);
                }
                if (lazy_1slot_gc) {
                    for (uint32_t clr_slot : clear_gc_roots_after[vid]) {
                        if (clr_slot == 0) {
                            std::string edp = tmp("lgcedp"), ed = tmp("lgced"), ed1 = tmp("lgced1");
                            line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  " + ed + " = load ptr, ptr " + edp);
                            line("  " + ed1 + " = getelementptr i64, ptr " + ed + ", i64 -1");
                            line("  store ptr " + ed1 + ", ptr " + edp);
                            line("  store i1 false, ptr %lazy_gc_pushed");
                        }
                    }
                } else if (!fast_no_stack) {
                    for (uint32_t clr_slot : clear_gc_roots_after[vid]) {
                        std::string cp = tmp("gclr");
                        line("  " + cp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(clr_slot) + ")");
                        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + cp);
                    }
                }
            }

            // Emit terminator
            if (b.terminator == InvalidValue) {
                if (!is_fast_call) {
                    line("  call void @vm_inline_return(ptr %vm, i64 " + std::to_string(nb.none_tag) + ")");
                    line("  ret void");
                } else if (fast_no_stack) {
                    line("  ret i64 " + std::to_string(nb.none_tag));
                } else {
                    line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
                    line("  ret i64 " + std::to_string(nb.none_tag));
                }
                continue;
            }
            const Inst &term = f.inst(b.terminator);
            switch (term.op) {
                case Op::Jump:
                    emit_phi_stores(b.id, term.target0);
                    if (term.target0 <= b.id && !aot_short_loop[term.target0]) {
                        emit_backedge_poll();
                    }
                    if (term.target0 <= b.id && aot_unroll_loop[term.target0]) {
                        line("  br label %latch_b" + std::to_string(term.target0));
                    } else {
                        line("  br label %b" + std::to_string(term.target0));
                    }
                    break;
                case Op::Branch: {
                    std::string cond = as_i1(term.operands[0]);
                    const bool t_has_phi = !f.blocks[term.target0].phis.empty();
                    const bool f_has_phi = !f.blocks[term.target1].phis.empty();
                    const bool t_back = term.target0 <= b.id && !aot_short_loop[term.target0];
                    const bool f_back = term.target1 <= b.id && !aot_short_loop[term.target1];
                    const bool t_unroll = term.target0 <= b.id && aot_unroll_loop[term.target0];
                    const bool f_unroll = term.target1 <= b.id && aot_unroll_loop[term.target1];
                    if (!t_has_phi && !f_has_phi && !t_back && !f_back && !t_unroll && !f_unroll) {
                        // branchless merge diamond for sorted array merges
                        const BlockId t0 = term.target0, t1 = term.target1;
                        if (t0 > b.id && t1 > b.id && t0 != t1 && f.blocks[t0].preds.size() == 1 && f.blocks[t1].preds.size() == 1 &&
                            f.blocks[t0].phis.empty() && f.blocks[t1].phis.empty() && f.blocks[t0].terminator != InvalidValue &&
                            f.blocks[t1].terminator != InvalidValue) {
                            const Inst &tm0 = f.inst(f.blocks[t0].terminator);
                            const Inst &tm1 = f.inst(f.blocks[t1].terminator);
                            if (tm0.op == Op::Jump && tm1.op == Op::Jump && tm0.target0 == tm1.target0 && tm0.target0 >= 0 &&
                                static_cast<size_t>(tm0.target0) < f.blocks.size() && f.blocks[tm0.target0].phis.empty() && tm0.target0 > b.id) {
                                const Inst &cmp = f.inst(term.operands[0]);
                                if ((cmp.op == Op::ICmpLe || cmp.op == Op::ICmpLt || cmp.op == Op::ICmpGe || cmp.op == Op::ICmpGt) &&
                                    cmp.operands.size() == 2) {
                                    const Inst &li0 = f.inst(cmp.operands[0]);
                                    const Inst &li1 = f.inst(cmp.operands[1]);
                                    if (li0.op == Op::LoadIndex && li1.op == Op::LoadIndex && li0.operands.size() == 2 && li1.operands.size() == 2 &&
                                        li0.type == Ty::Int48 && li1.type == Ty::Int48 && f.inst(li0.operands[0]).op == Op::LoadSlot &&
                                        f.inst(li1.operands[0]).op == Op::LoadSlot && f.inst(li0.operands[0]).imm_u32 == f.inst(li1.operands[0]).imm_u32 &&
                                        f.inst(li0.operands[1]).op == Op::LoadSlot && f.inst(li1.operands[1]).op == Op::LoadSlot) {
                                        const uint32_t src_s = f.inst(li0.operands[0]).imm_u32;
                                        const uint32_t i_s = f.inst(li0.operands[1]).imm_u32;
                                        const uint32_t j_s = f.inst(li1.operands[1]).imm_u32;
                                        if (src_s < orig_slots && slot_unboxed_arr[src_s] && !slot_ua_is_boxed[src_s] && i_s != j_s && i_s < orig_slots &&
                                            j_s < orig_slots && slot_in_alloca[i_s] && slot_in_alloca[j_s] && slot_alloca_ty[i_s] == Ty::Int48 &&
                                            slot_alloca_ty[j_s] == Ty::Int48) {
                                            auto match_arm = [&](const Block &ab, uint32_t idx_s, uint32_t &out_dst, uint32_t &out_k) -> bool {
                                                int stores = 0, incs = 0;
                                                for (ValueId avid : ab.insts) {
                                                    const Inst &ai = f.inst(avid);
                                                    if (ai.op == Op::LoadSlot || ai.op == Op::Pop || ai.op == Op::IConst) {
                                                        continue;
                                                    }
                                                    if (ai.op == Op::LoadIndex && ai.operands.size() == 2 && f.inst(ai.operands[0]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[0]).imm_u32 == src_s && f.inst(ai.operands[1]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[1]).imm_u32 == idx_s) {
                                                        continue;
                                                    }
                                                    if (ai.op == Op::StoreIndex && ai.operands.size() == 3 && f.inst(ai.operands[0]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[1]).op == Op::LoadSlot && f.inst(ai.operands[2]).op == Op::LoadIndex) {
                                                        const Inst &rli = f.inst(ai.operands[2]);
                                                        if (f.inst(rli.operands[0]).op == Op::LoadSlot && f.inst(rli.operands[0]).imm_u32 == src_s &&
                                                            f.inst(rli.operands[1]).op == Op::LoadSlot && f.inst(rli.operands[1]).imm_u32 == idx_s) {
                                                            out_dst = f.inst(ai.operands[0]).imm_u32;
                                                            out_k = f.inst(ai.operands[1]).imm_u32;
                                                            stores++;
                                                            continue;
                                                        }
                                                    }
                                                    if (ai.op == Op::IAdd && ai.operands.size() == 2 && f.inst(ai.operands[0]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[0]).imm_u32 == idx_s && f.inst(ai.operands[1]).op == Op::IConst &&
                                                        f.inst(ai.operands[1]).imm_int == 1) {
                                                        continue;
                                                    }
                                                    if (ai.op == Op::StoreSlot && ai.imm_u32 == idx_s && ai.operands.size() == 1 &&
                                                        f.inst(ai.operands[0]).op == Op::IAdd) {
                                                        incs++;
                                                        continue;
                                                    }
                                                    return false;
                                                }
                                                return stores == 1 && incs == 1;
                                            };
                                            uint32_t d0 = UINT32_MAX, k0 = UINT32_MAX, d1 = UINT32_MAX, k1 = UINT32_MAX;
                                            if (match_arm(f.blocks[t0], i_s, d0, k0) && match_arm(f.blocks[t1], j_s, d1, k1) && d0 == d1 && k0 == k1 &&
                                                d0 != src_s && d0 < orig_slots && slot_unboxed_arr[d0] && !slot_ua_is_boxed[d0] && k0 != i_s && k0 != j_s &&
                                                k0 < orig_slots && slot_in_alloca[k0] && slot_alloca_ty[k0] == Ty::Int48) {
                                                std::string av = as_i64(cmp.operands[0]);
                                                std::string bv = as_i64(cmp.operands[1]);
                                                std::string sv = tmp("mdv");
                                                std::string iv = tmp("mdi"), jv = tmp("mdj"), iv1 = tmp("mdi1"), jv1 = tmp("mdj1");
                                                std::string ni = tmp("mdni"), nj = tmp("mdnj"), kv = tmp("mdk");
                                                line("  " + sv + " = select i1 " + cond + ", i64 " + av + ", i64 " + bv);
                                                line("  " + iv + " = load i64, ptr %slot_" + std::to_string(i_s));
                                                line("  " + jv + " = load i64, ptr %slot_" + std::to_string(j_s));
                                                line("  " + iv1 + " = add nsw i64 " + iv + ", 1");
                                                line("  " + jv1 + " = add nsw i64 " + jv + ", 1");
                                                line("  " + ni + " = select i1 " + cond + ", i64 " + iv1 + ", i64 " + iv);
                                                line("  " + nj + " = select i1 " + cond + ", i64 " + jv + ", i64 " + jv1);
                                                line("  store i64 " + ni + ", ptr %slot_" + std::to_string(i_s));
                                                line("  store i64 " + nj + ", ptr %slot_" + std::to_string(j_s));
                                                line("  " + kv + " = load i64, ptr %slot_" + std::to_string(k0));
                                                const std::string ds_id = std::to_string(d0);
                                                const bool is_i32_ua = slot_ua_is_i32[d0];
                                                std::string dp = tmp("mdp"), dln = tmp("mdl"), dinb = tmp("mdb");
                                                std::string l_f = "mdf_" + std::to_string(tmp_id_++);
                                                std::string l_s = "mds_" + std::to_string(tmp_id_++);
                                                std::string l_d = "mdd_" + std::to_string(tmp_id_++);
                                                line("  " + dp + " = load ptr, ptr %uap_" + ds_id);
                                                line("  " + dln + " = load i64, ptr %ual_" + ds_id);
                                                line("  " + dinb + " = icmp ult i64 " + kv + ", " + dln);
                                                line("  br i1 " + dinb + ", label %" + l_f + ", label %" + l_s + ", !prof !7");
                                                line(l_f + ":");
                                                std::string ep = tmp("mdep");
                                                if (is_i32_ua) {
                                                    std::string v32 = tmp("mdv32");
                                                    line("  " + v32 + " = trunc i64 " + sv + " to i32");
                                                    line("  " + ep + " = getelementptr inbounds i32, ptr " + dp + ", i64 " + kv);
                                                    line("  store i32 " + v32 + ", ptr " + ep);
                                                } else {
                                                    line("  " + ep + " = getelementptr inbounds i64, ptr " + dp + ", i64 " + kv);
                                                    line("  store i64 " + sv + ", ptr " + ep);
                                                }
                                                line("  br label %" + l_d);
                                                line(l_s + ":");
                                                std::string cap = tmp("mdc"), sr = tmp("mdsr"), np = tmp("mdnp"), nl = tmp("mdnl"), nc = tmp("mdnc");
                                                line("  " + cap + " = load i64, ptr %uac_" + ds_id);
                                                if (is_i32_ua) {
                                                    std::string v32 = tmp("mdv32");
                                                    line("  " + v32 + " = trunc i64 " + sv + " to i32");
                                                    line(
                                                        "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow32(ptr " + dp + ", ptr %uas_" + ds_id +
                                                        ", i64 " + dln + ", i64 " + cap + ", i64 " + kv + ", i32 " + v32 + ") #0"
                                                    );
                                                } else {
                                                    line(
                                                        "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow(ptr " + dp + ", ptr %uas_" + ds_id +
                                                        ", i64 " + dln + ", i64 " + cap + ", i64 " + kv + ", i64 " + sv + ", i64 -9223372036854775808) #0"
                                                    );
                                                }
                                                line("  " + np + " = extractvalue { ptr, i64, i64 } " + sr + ", 0");
                                                line("  " + nl + " = extractvalue { ptr, i64, i64 } " + sr + ", 1");
                                                line("  " + nc + " = extractvalue { ptr, i64, i64 } " + sr + ", 2");
                                                line("  store ptr " + np + ", ptr %uap_" + ds_id);
                                                line("  store i64 " + nl + ", ptr %ual_" + ds_id);
                                                line("  store i64 " + nc + ", ptr %uac_" + ds_id);
                                                line("  br label %" + l_d);
                                                line(l_d + ":");
                                                line("  br label %b" + std::to_string(tm0.target0));
                                                skip_blocks.insert(t0);
                                                skip_blocks.insert(t1);
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        line("  br i1 " + cond + ", label %b" + std::to_string(term.target0) + ", label %b" + std::to_string(term.target1));
                    } else {
                        std::string lt = "bt_" + std::to_string(tmp_id_++);
                        std::string lf = "bf_" + std::to_string(tmp_id_++);
                        line("  br i1 " + cond + ", label %" + lt + ", label %" + lf);
                        line(lt + ":");
                        emit_phi_stores(b.id, term.target0);
                        if (t_back) {
                            emit_backedge_poll();
                        }
                        line("  br label %" + std::string(t_unroll ? "latch_b" : "b") + std::to_string(term.target0));
                        line(lf + ":");
                        emit_phi_stores(b.id, term.target1);
                        if (f_back) {
                            emit_backedge_poll();
                        }
                        line("  br label %" + std::string(f_unroll ? "latch_b" : "b") + std::to_string(term.target1));
                    }
                    break;
                }
                case Op::SelfTailCall: {
                    // evaluate new arguments before overwriting parameter slots
                    std::vector<std::string> new_args;
                    new_args.reserve(term.operands.size());
                    for (ValueId arg : term.operands) {
                        new_args.push_back(as_boxed(arg));
                    }
                    for (size_t i = 0; i < new_args.size(); ++i) {
                        if (i < num_slots && slot_wt_alloca[i]) {
                            line("  store i64 " + new_args[i] + ", ptr %slot_" + std::to_string(i));
                        }
                        std::string p = tmp("tcp");
                        line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(i) + ")");
                        line("  store i64 " + new_args[i] + ", ptr " + p);
                    }
                    const uint64_t fill_bits = nb.none_tag;
                    for (uint32_t s = static_cast<uint32_t>(new_args.size()); s < num_slots; ++s) {
                        if (!slot_in_alloca[s]) {
                            if (slot_wt_alloca[s]) {
                                line("  store i64 " + std::to_string(fill_bits) + ", ptr %slot_" + std::to_string(s));
                            }
                            std::string p = tmp("tcp");
                            line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                            line("  store i64 " + std::to_string(fill_bits) + ", ptr " + p);
                        }
                    }
                    line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                    emit_backedge_poll();
                    line("  br label %b" + std::to_string(term.target0));
                    break;
                }
                case Op::Throw:
                    emit_stack_helper("jit_throw", term.operands, "", false, Ty::Unknown);
                    emit_ua_cleanup();
                    if (!is_fast_call) {
                        line("  ret void");
                    } else {
                        line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
                        line("  ret i64 0");
                    }
                    break;
                case Op::Return: {
                    std::string ret_v = term.operands.empty() ? std::to_string(nb.none_tag) : as_boxed(term.operands[0]);
                    emit_ua_cleanup();
                    if (!is_fast_call) {
                        line("  call void @vm_inline_return(ptr %vm, i64 " + ret_v + ")");
                        line("  ret void");
                    } else if (fast_no_stack || lazy_1slot_gc) {
                        line("  ret i64 " + ret_v);
                    } else {
                        line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
                        line("  ret i64 " + ret_v);
                    }
                    break;
                }
                default:
                    return false;
            }
        }

        line("}\n");
        return true;
    }; // end emit_variant

    const bool has_fast = fast_call_funcs.count(chunk_idx) > 0;
    const bool raw_i48 = has_fast && int48_param_fast_funcs.count(chunk_idx) > 0 && fast_ir_override && fast_slot_types_override;

    if (has_fast && !raw_i48) {
        // emit the fast entry and small VM and C ABI thunks
        if (!emit_variant(f_main, slot_types_main, true, false)) {
            return false;
        }
        const bool prevent_inline = f_main.insts.size() > 32;
        const std::string call_attr = prevent_inline ? " noinline" : "";
        defined_fn_funcs_.insert(chunk_idx);
        line("define void @" + symbol + "(ptr nonnull noundef %vm) optsize {");
        line("  %ffp = getelementptr i8, ptr %vm, i64 " + std::to_string(FramesFinishOff));
        line("  %ff = load ptr, ptr %ffp");
        line("  %topf = getelementptr i8, ptr %ff, i64 " + std::to_string(-FrameSize));
        line("  %sbp = getelementptr i8, ptr %topf, i64 " + std::to_string(SlotBaseOff));
        line("  %sb = load i64, ptr %sbp");
        std::string fargs;
        for (uint32_t pi = 0; pi < f_main.num_params; ++pi) {
            std::string pp = "%pp" + std::to_string(pi);
            std::string pv = "%pv" + std::to_string(pi);
            line("  " + pp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb, i64 " + std::to_string(pi) + ")");
            line("  " + pv + " = load i64, ptr " + pp);
            fargs += ", i64 " + pv;
        }
        line("  %r = call fastcc i64 @nari_aot_fast_" + std::to_string(chunk_idx) + "(ptr %vm" + fargs + ")" + call_attr);
        line("  %bp = getelementptr i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
        line("  %bv = load i8, ptr %bp");
        line("  %bc = icmp ne i8 %bv, 0");
        line("  br i1 %bc, label %bail, label %ok, !prof !8");
        line("ok:");
        line("  call void @vm_inline_return(ptr %vm, i64 %r)");
        line("  ret void");
        line("bail:");
        line("  ret void");
        line("}\n");

        if (f_main.num_params <= 3) {
            std::string args;
            for (uint32_t pi = 0; pi < f_main.num_params; ++pi) {
                args += ", i64 %a" + std::to_string(pi);
            }
            const char *cvis = sharded_ ? "hidden" : "internal";
            line(
                std::string("define ") + cvis + " i64 @nari_aot_cfast_" + std::to_string(chunk_idx) + "(ptr nonnull noundef %vm, i64 %a0, i64 %a1, i64 %a2) {"
            );
            line(
                "  %r = tail call fastcc i64 @nari_aot_fast_" + std::to_string(chunk_idx) + "(ptr %vm" + args + ")" +
                (f_main.insts.size() <= 96 ? " alwaysinline" : call_attr)
            );
            line("  ret i64 %r");
            line("}\n");
        }
        return true;
    }

    if (!emit_variant(f_main, slot_types_main, false, false)) {
        return false;
    }
    if (has_fast) {
        if (!emit_variant(*fast_ir_override, *fast_slot_types_override, true, true)) {
            return false;
        }
    }
    return true;
}

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
