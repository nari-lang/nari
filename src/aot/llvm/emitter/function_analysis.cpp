#ifndef DISABLE_JIT
#include "aot/llvm/emitter/internal.h"
#include <algorithm>
#include <functional>
#include <unordered_map>
using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;
namespace nari {
namespace aot {
namespace detail {
FunctionPrep analyze_function_variant(
    const Chunk &chunk,
    const FunctionMeta &fm,
    const Func &f,
    const std::vector<Ty> &slot_types,
    const GlobalIntMap &global_const_ints,
    const ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_set<uint32_t> &fast_call_funcs,
    const AotMethodIndices &methods,
    const std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> &leaf_methods_by_name,
    uint32_t orig_slots,
    bool raw_int48_params,
    uint64_t &obj_site_id,
    std::vector<std::string> &module_globals
) {
    FunctionPrep prep;
    PreparedDelegateInfo delegate_info = find_prepared_delegates(chunk, fm, f, orig_slots, immutable_global_funcs, fast_call_funcs);

    GcRootInfo gc_info = assign_gc_roots(f, orig_slots);
    auto gc_root_slot = std::move(gc_info.gc_root_slot);
    auto def_blk = std::move(gc_info.def_blk);
    auto clear_gc_roots_after = std::move(gc_info.clear_gc_roots_after);
    uint32_t num_slots = gc_info.num_slots;

    LocalSlotAllocas slot_alloc = classify_local_slots(f, slot_types, orig_slots, num_slots, raw_int48_params);
    auto slot_in_alloca = std::move(slot_alloc.in_alloca);
    auto slot_wt_alloca = std::move(slot_alloc.wt_alloca);
    auto slot_alloca_ty = std::move(slot_alloc.alloca_ty);
    // Find non-escaping local int and scalar arrays. They use raw stack or
    // malloc buffers and skip ArrayObj allocation, tag checks, and alias barriers.
    std::vector<bool> slot_unboxed_arr(orig_slots, false);
    std::vector<bool> slot_ua_is_boxed(orig_slots, false);
    std::vector<bool> slot_ua_is_i32(orig_slots, false);
    std::unordered_map<ValueId, uint32_t> make_array_ua_slot;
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
        auto accepts_int = [](const std::string &base) { return base == "int" || base == "number" || base == "float" || base == "any" || base == "unknown"; };
        if (tn.size() > 2 && tn.compare(tn.size() - 2, 2, "[]") == 0) {
            return accepts_int(tn.substr(0, tn.size() - 2));
        }
        if (tn.size() > 7 && tn.compare(0, 6, "Array<") == 0 && tn.back() == '>') {
            return accepts_int(tn.substr(6, tn.size() - 7));
        }
        return false;
    };
    {
        ir::IntArraySlots cand = ir::analyze_int_array_slots(f, methods.push_idx, methods.length_method_idx);
        // Build user lists for MakeArray instructions so we can verify every use.
        std::unordered_map<ValueId, std::vector<ValueId>> ma_users;
        for (const Block &b : f.blocks) {
            auto record_uses = [&](ValueId uid) {
                const Inst &uin = f.inst(uid);
                for (ValueId op : uin.operands) {
                    if (op != InvalidValue && f.inst(op).op == Op::MakeArray) {
                        ma_users[op].push_back(uid);
                    }
                }
            };
            for (ValueId p : b.phis) {
                record_uses(p);
            }
            for (ValueId vid : b.insts) {
                record_uses(vid);
            }
            if (b.terminator != InvalidValue) {
                record_uses(b.terminator);
            }
        }
        auto unwrap_dup = [&](ValueId v) -> ValueId {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            return v;
        };
        auto check_non_escaping_arr_slot = [&](uint32_t s, bool require_i48_vals, std::vector<ValueId> &my_mas) -> bool {
            if (s < f.num_params || s >= orig_slots) {
                return false;
            }
            bool captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
            if (captured) {
                return false;
            }
            my_mas.clear();
            auto is_my_load = [&](ValueId v) -> bool {
                ValueId u = unwrap_dup(v);
                return u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s;
            };
            std::function<bool(ValueId, int)> is_scalar_val = [&](ValueId v, int depth) -> bool {
                if (v == InvalidValue || depth > 8) {
                    return false;
                }
                v = unwrap_dup(v);
                const Inst &in = f.inst(v);
                if (in.type == Ty::Int48 || in.type == Ty::Float || in.type == Ty::Bool || in.type == Ty::None || in.type == Ty::Number) {
                    return true;
                }
                if (in.op == Op::LoadIndex && in.operands.size() >= 2 && is_my_load(in.operands[0])) {
                    return true;
                }
                if ((in.op == Op::DynAdd || in.op == Op::DynSub || in.op == Op::DynMul || in.op == Op::DynMod || in.op == Op::DynDiv) &&
                    in.operands.size() == 2) {
                    return is_scalar_val(in.operands[0], depth + 1) && is_scalar_val(in.operands[1], depth + 1);
                }
                return false;
            };
            for (const Block &b : f.blocks) {
                for (ValueId p : b.phis) {
                    for (ValueId op : f.inst(p).operands) {
                        if (is_my_load(op)) {
                            return false;
                        }
                    }
                }
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                         in.op == Op::StrAppendSlot) &&
                        in.imm_u32 == s) {
                        return false;
                    }
                    if (in.op == Op::CopySlot && (in.imm_u32 == s || static_cast<uint32_t>(in.imm_int) == s)) {
                        return false;
                    }
                    if (in.op == Op::StoreSlot && in.imm_u32 == s) {
                        ValueId rhs = unwrap_dup(in.operands[0]);
                        const Inst &ri = f.inst(rhs);
                        if (ri.op == Op::MakeArray) {
                            if (!require_i48_vals) {
                                for (ValueId ev : ri.operands) {
                                    if (!is_scalar_val(ev, 0)) {
                                        return false;
                                    }
                                }
                            }
                            my_mas.push_back(rhs);
                        } else if (ri.op == Op::LoadSlot && ri.imm_u32 == s) {
                            // self copy
                        } else {
                            return false;
                        }
                        continue;
                    }
                    if (in.op == Op::Pop || in.op == Op::Dup) {
                        continue;
                    }
                    if (in.op == Op::CheckType && in.operands.size() == 1 && is_my_load(in.operands[0])) {
                        // ignore a dead type check on a non-escaping local array
                        bool only_pop = true;
                        for (const Block &ub : f.blocks) {
                            for (ValueId uvid : ub.insts) {
                                const Inst &uin = f.inst(uvid);
                                if (uin.op == Op::Pop) {
                                    continue;
                                }
                                for (ValueId op : uin.operands) {
                                    if (op == vid) {
                                        only_pop = false;
                                        break;
                                    }
                                }
                                if (!only_pop) {
                                    break;
                                }
                            }
                            if (!only_pop) {
                                break;
                            }
                        }
                        if (only_pop && ua_check_type_satisfied(in.imm_u32, require_i48_vals)) {
                            continue;
                        }
                        return false;
                    }
                    if (in.op == Op::LoadIndex && in.operands.size() >= 2) {
                        if (is_my_load(in.operands[1])) {
                            return false;
                        }
                        continue;
                    }
                    if (in.op == Op::StoreIndex && in.operands.size() >= 3) {
                        if (is_my_load(in.operands[1]) || is_my_load(in.operands[2])) {
                            return false;
                        }
                        if (is_my_load(in.operands[0])) {
                            if (require_i48_vals) {
                                if (f.inst(in.operands[2]).type != Ty::Int48) {
                                    return false;
                                }
                            } else {
                                if (!is_scalar_val(in.operands[2], 0)) {
                                    return false;
                                }
                            }
                        }
                        continue;
                    }
                    if (in.op == Op::CallMethod && !in.operands.empty()) {
                        for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                            if (is_my_load(in.operands[oi])) {
                                return false;
                            }
                        }
                        if (is_my_load(in.operands[0])) {
                            const bool is_len = (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1);
                            const bool is_push = (in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2);
                            if (is_len) {
                                continue;
                            }
                            if (is_push) {
                                if (require_i48_vals) {
                                    if (f.inst(in.operands[1]).type != Ty::Int48) {
                                        return false;
                                    }
                                } else {
                                    if (!is_scalar_val(in.operands[1], 0)) {
                                        return false;
                                    }
                                }
                                continue;
                            }
                            return false;
                        }
                        continue;
                    }
                    if (in.op == Op::LoadProperty && !in.operands.empty()) {
                        if (is_my_load(in.operands[0]) && in.imm_u32 != methods.length_method_idx) {
                            return false;
                        }
                        continue;
                    }
                    for (ValueId op : in.operands) {
                        if (is_my_load(op)) {
                            return false;
                        }
                    }
                }
                if (b.terminator != InvalidValue) {
                    const Inst &tm = f.inst(b.terminator);
                    if (tm.op == Op::SelfTailCall) {
                        return false;
                    }
                    for (ValueId op : tm.operands) {
                        if (is_my_load(op)) {
                            return false;
                        }
                    }
                }
            }
            if (my_mas.empty()) {
                return false;
            }
            for (ValueId mv : my_mas) {
                if (make_array_ua_slot.count(mv)) {
                    return false;
                }
                auto uit = ma_users.find(mv);
                if (uit != ma_users.end()) {
                    for (ValueId uid : uit->second) {
                        const Inst &uin = f.inst(uid);
                        if (uin.op == Op::Pop) {
                            continue;
                        }
                        if (uin.op == Op::StoreSlot && uin.imm_u32 == s) {
                            continue;
                        }
                        if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == mv && uin.imm_u32 == methods.length_method_idx &&
                            uin.imm_int == 0) {
                            continue;
                        }
                        if (uin.op == Op::LoadProperty && !uin.operands.empty() && uin.operands[0] == mv && uin.imm_u32 == methods.length_method_idx) {
                            continue;
                        }
                        return false;
                    }
                }
            }
            return true;
        };
        for (uint32_t s : cand) {
            std::vector<ValueId> my_mas;
            if (!check_non_escaping_arr_slot(s, true, my_mas)) {
                continue;
            }
            slot_unboxed_arr[s] = true;
            slot_ua_is_boxed[s] = false;
            slot_in_alloca[s] = false;
            slot_wt_alloca[s] = false;
            for (ValueId mv : my_mas) {
                make_array_ua_slot[mv] = s;
                gc_root_slot[mv] = UINT32_MAX;
            }
        }
        // also promote non-escaping scalar arrays to stack storage
        for (uint32_t s = f.num_params; s < orig_slots; ++s) {
            if (slot_unboxed_arr[s] || slot_in_alloca[s]) {
                continue;
            }
            std::vector<ValueId> my_mas;
            if (!check_non_escaping_arr_slot(s, false, my_mas)) {
                continue;
            }
            slot_unboxed_arr[s] = true;
            slot_ua_is_boxed[s] = true;
            slot_in_alloca[s] = false;
            slot_wt_alloca[s] = false;
            for (ValueId mv : my_mas) {
                make_array_ua_slot[mv] = s;
                gc_root_slot[mv] = UINT32_MAX;
            }
        }
    }
    // detect read-only constant int arrays
    std::unordered_map<uint32_t, std::pair<std::string, size_t>> const_int_arr_global;
    for (uint32_t s = 0; s < orig_slots; ++s) {
        if (!slot_unboxed_arr[s] || slot_ua_is_boxed[s]) {
            continue;
        }
        ValueId single_ma = InvalidValue;
        int ma_count = 0;
        bool has_mut = false;
        auto unwrap_d = [&](ValueId v) -> ValueId {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            return v;
        };
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::MakeArray) {
                    auto mit = make_array_ua_slot.find(vid);
                    if (mit != make_array_ua_slot.end() && mit->second == s) {
                        single_ma = vid;
                        ma_count++;
                    }
                } else if (in.op == Op::StoreIndex && !in.operands.empty()) {
                    ValueId u = unwrap_d(in.operands[0]);
                    if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s) {
                        has_mut = true;
                    }
                } else if (in.op == Op::CallMethod && !in.operands.empty() && in.imm_u32 == methods.push_idx) {
                    ValueId u = unwrap_d(in.operands[0]);
                    if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s) {
                        has_mut = true;
                    }
                }
            }
        }
        if (has_mut || ma_count != 1 || single_ma == InvalidValue) {
            continue;
        }
        const Inst &ma = f.inst(single_ma);
        if (ma.operands.empty() || ma.operands.size() > 256) {
            continue;
        }
        std::vector<int64_t> cvals;
        bool all_const = true;
        for (ValueId ev : ma.operands) {
            ValueId u = unwrap_d(ev);
            const Inst &ei = f.inst(u);
            if (ei.op == Op::IConst) {
                cvals.push_back(ei.imm_int);
            } else if (ei.op == Op::LoadGlobal && global_const_ints.count(ei.imm_u32)) {
                cvals.push_back(global_const_ints.at(ei.imm_u32));
            } else {
                all_const = false;
                break;
            }
        }
        if (!all_const) {
            continue;
        }
        std::string gname = "@aot_carr_" + std::to_string(obj_site_id++);
        TextBuilder gdef;
        gdef.append(gname).append(" = private unnamed_addr constant [").append(cvals.size()).append(" x i64] [");
        for (size_t i = 0; i < cvals.size(); ++i) {
            if (i) {
                gdef.append(", ");
            }
            gdef.append("i64 ").append(cvals[i]);
        }
        gdef.append("], align 16");
        module_globals.push_back(gdef.str());
        const_int_arr_global[s] = {gname, cvals.size()};
    }
    bool has_unboxed_arr = false;
    for (uint32_t s = 0; s < orig_slots; ++s) {
        if (slot_unboxed_arr[s] && !const_int_arr_global.count(s)) {
            has_unboxed_arr = true;
            break;
        }
    }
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
    // identify non-escaping flat 2D fixed-degree int arrays
    std::vector<Flat2DInfo> flat2d_infos;
    std::unordered_map<uint32_t, size_t> flat2d_adj_map;  // adj_slot -> info idx
    std::unordered_map<uint32_t, size_t> flat2d_row_map;  // row_slot -> info idx
    std::unordered_map<uint32_t, size_t> flat2d_view_map; // view_slot -> info idx
    std::unordered_map<ValueId, size_t> flat2d_ma_adj;    // MakeArray vid -> info idx
    std::unordered_map<ValueId, size_t> flat2d_ma_row;    // MakeArray vid -> info idx
    std::unordered_map<ValueId, uint32_t> flat2d_li_view; // LoadIndex(adj, u) vid -> view_slot
    {
        auto unwrap_dup = [&](ValueId v) -> ValueId {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            return v;
        };
        auto is_slot_load = [&](ValueId v, uint32_t s) -> bool {
            ValueId u = unwrap_dup(v);
            return u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s;
        };
        std::unordered_map<ValueId, std::vector<ValueId>> users_of;
        for (const Block &b : f.blocks) {
            for (ValueId p : b.phis) {
                for (ValueId op : f.inst(p).operands) {
                    if (op != InvalidValue) {
                        users_of[op].push_back(p);
                    }
                }
            }
            for (ValueId vid : b.insts) {
                for (ValueId op : f.inst(vid).operands) {
                    if (op != InvalidValue) {
                        users_of[op].push_back(vid);
                    }
                }
            }
            if (b.terminator != InvalidValue) {
                for (ValueId op : f.inst(b.terminator).operands) {
                    if (op != InvalidValue) {
                        users_of[op].push_back(b.terminator);
                    }
                }
            }
        }
        auto slot_ok_base = [&](uint32_t s) -> bool {
            if (s < f.num_params || s >= orig_slots) {
                return false;
            }
            if (s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0) {
                return false;
            }
            if (slot_unboxed_arr[s] || flat2d_adj_map.count(s) || flat2d_row_map.count(s) || flat2d_view_map.count(s)) {
                return false;
            }
            return true;
        };
        // find row degree from the counted push loop
        auto find_row_degree = [&](uint32_t adj_s, uint32_t row_s, ValueId &out_row_ma, int64_t &out_k) -> bool {
            if (!slot_ok_base(row_s) || row_s == adj_s) {
                return false;
            }
            out_row_ma = InvalidValue;
            BlockId row_ma_blk = InvalidBlock;
            std::vector<std::pair<BlockId, ValueId>> row_pushes;
            std::vector<std::pair<BlockId, ValueId>> adj_pushes;
            for (const Block &b : f.blocks) {
                for (ValueId p : b.phis) {
                    for (ValueId op : f.inst(p).operands) {
                        if (is_slot_load(op, row_s)) {
                            return false;
                        }
                    }
                }
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                         in.op == Op::StrAppendSlot) &&
                        in.imm_u32 == row_s) {
                        return false;
                    }
                    if (in.op == Op::CopySlot && (in.imm_u32 == row_s || static_cast<uint32_t>(in.imm_int) == row_s)) {
                        return false;
                    }
                    if (in.op == Op::StoreSlot && in.imm_u32 == row_s) {
                        ValueId rhs = unwrap_dup(in.operands[0]);
                        const Inst &ri = f.inst(rhs);
                        if (ri.op == Op::MakeArray && ri.operands.empty()) {
                            if (out_row_ma != InvalidValue && out_row_ma != rhs) {
                                return false;
                            }
                            out_row_ma = rhs;
                            row_ma_blk = b.id;
                            continue;
                        }
                        if (ri.op == Op::LoadSlot && ri.imm_u32 == row_s) {
                            continue;
                        }
                        return false;
                    }
                    if (in.op == Op::Pop || in.op == Op::Dup) {
                        continue;
                    }
                    if (in.op == Op::CallMethod && !in.operands.empty()) {
                        if (is_slot_load(in.operands[0], row_s)) {
                            if (in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2 && f.inst(in.operands[1]).type == Ty::Int48 &&
                                !is_slot_load(in.operands[1], row_s)) {
                                row_pushes.emplace_back(b.id, vid);
                                continue;
                            }
                            return false;
                        }
                        for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                            if (is_slot_load(in.operands[oi], row_s)) {
                                if (oi == 1 && in.operands.size() == 2 && in.imm_u32 == methods.push_idx && in.imm_int == 1 &&
                                    is_slot_load(in.operands[0], adj_s)) {
                                    adj_pushes.emplace_back(b.id, vid);
                                } else {
                                    return false;
                                }
                            }
                        }
                        continue;
                    }
                    for (ValueId op : in.operands) {
                        if (is_slot_load(op, row_s)) {
                            return false;
                        }
                    }
                }
                if (b.terminator != InvalidValue) {
                    for (ValueId op : f.inst(b.terminator).operands) {
                        if (is_slot_load(op, row_s)) {
                            return false;
                        }
                    }
                }
            }
            if (out_row_ma == InvalidValue || row_pushes.empty() || adj_pushes.size() != 1) {
                return false;
            }
            auto uit = users_of.find(out_row_ma);
            if (uit != users_of.end()) {
                for (ValueId uid : uit->second) {
                    const Inst &uin = f.inst(uid);
                    if (uin.op == Op::Pop || (uin.op == Op::StoreSlot && uin.imm_u32 == row_s)) {
                        continue;
                    }
                    return false;
                }
            }
            // validate the counted loop that fills each row
            if (row_pushes.size() == 1) {
                const BlockId body_id = row_pushes[0].first;
                const BlockId exit_id = adj_pushes[0].first;
                const Block &pre = f.blocks[row_ma_blk];
                if (pre.succs.size() != 1) {
                    return false;
                }
                const BlockId hdr_id = pre.succs[0];
                const Block &hdr = f.blocks[hdr_id];
                if (hdr.succs.size() != 2 || hdr.succs[0] != body_id || hdr.succs[1] != exit_id) {
                    return false;
                }
                if (hdr.terminator == InvalidValue) {
                    return false;
                }
                const Inst &tm = f.inst(hdr.terminator);
                if (tm.op != Op::Branch || tm.operands.size() != 1) {
                    return false;
                }
                const Inst &cmp = f.inst(tm.operands[0]);
                if (cmp.op != Op::ICmpLt || cmp.operands.size() != 2) {
                    return false;
                }
                const Inst &cl = f.inst(cmp.operands[0]);
                const Inst &cr = f.inst(cmp.operands[1]);
                if (cl.op != Op::LoadSlot || cr.op != Op::IConst) {
                    return false;
                }
                if (cr.imm_int < 1 || cr.imm_int > 16) {
                    return false;
                }
                const uint32_t ctr = cl.imm_u32;
                if (ctr == adj_s || ctr == row_s) {
                    return false;
                }
                const Block &body = f.blocks[body_id];
                if (body.succs.size() != 1 || body.succs[0] != hdr_id) {
                    return false;
                }
                // counter starts at 0 and increments by 1
                bool init_zero = false;
                for (ValueId vid : pre.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op == Op::StoreImmSlot && in.imm_u32 == ctr && in.imm_int == 0) {
                        init_zero = true;
                    }
                }
                if (!init_zero) {
                    return false;
                }
                int ctr_writes_body = 0;
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        bool writes_ctr =
                            ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                              in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                             in.imm_u32 == ctr);
                        if (!writes_ctr) {
                            continue;
                        }
                        if (b.id == row_ma_blk && in.op == Op::StoreImmSlot && in.imm_int == 0) {
                            continue;
                        }
                        if (b.id == body_id && in.op == Op::StoreSlot) {
                            const Inst &add = f.inst(unwrap_dup(in.operands[0]));
                            if (add.op == Op::IAdd && add.operands.size() == 2 && is_slot_load(add.operands[0], ctr) &&
                                f.inst(add.operands[1]).op == Op::IConst && f.inst(add.operands[1]).imm_int == 1) {
                                ctr_writes_body++;
                                continue;
                            }
                        }
                        return false;
                    }
                }
                if (ctr_writes_body != 1) {
                    return false;
                }
                out_k = cr.imm_int;
                return true;
            }
            return false;
        };

        for (uint32_t adj_s = f.num_params; adj_s < orig_slots; ++adj_s) {
            if (!slot_ok_base(adj_s)) {
                continue;
            }
            ValueId adj_ma = InvalidValue;
            uint32_t row_s = UINT32_MAX;
            std::vector<ValueId> adj_load_idxs;
            std::unordered_set<uint32_t> view_set;
            bool ok = true;
            for (const Block &b : f.blocks) {
                for (ValueId p : b.phis) {
                    for (ValueId op : f.inst(p).operands) {
                        if (is_slot_load(op, adj_s)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                         in.op == Op::StrAppendSlot) &&
                        in.imm_u32 == adj_s) {
                        ok = false;
                        break;
                    }
                    if (in.op == Op::CopySlot && (in.imm_u32 == adj_s || static_cast<uint32_t>(in.imm_int) == adj_s)) {
                        ok = false;
                        break;
                    }
                    if (in.op == Op::StoreSlot && in.imm_u32 == adj_s) {
                        ValueId rhs = unwrap_dup(in.operands[0]);
                        const Inst &ri = f.inst(rhs);
                        if (ri.op == Op::MakeArray && ri.operands.empty()) {
                            if (adj_ma != InvalidValue && adj_ma != rhs) {
                                ok = false;
                                break;
                            }
                            adj_ma = rhs;
                            continue;
                        }
                        if (ri.op == Op::LoadSlot && ri.imm_u32 == adj_s) {
                            continue;
                        }
                        ok = false;
                        break;
                    }
                    if (in.op == Op::Pop || in.op == Op::Dup) {
                        continue;
                    }
                    if (in.op == Op::CallMethod && !in.operands.empty()) {
                        for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                            if (is_slot_load(in.operands[oi], adj_s)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                        if (is_slot_load(in.operands[0], adj_s)) {
                            if (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) {
                                continue;
                            }
                            if (in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2) {
                                ValueId arg = unwrap_dup(in.operands[1]);
                                if (f.inst(arg).op != Op::LoadSlot) {
                                    ok = false;
                                    break;
                                }
                                uint32_t rs = f.inst(arg).imm_u32;
                                if (row_s == UINT32_MAX) {
                                    row_s = rs;
                                } else if (row_s != rs) {
                                    ok = false;
                                    break;
                                }
                                continue;
                            }
                            ok = false;
                            break;
                        }
                        continue;
                    }
                    if (in.op == Op::LoadProperty && !in.operands.empty() && is_slot_load(in.operands[0], adj_s)) {
                        if (in.imm_u32 != methods.length_method_idx) {
                            ok = false;
                            break;
                        }
                        continue;
                    }
                    if (in.op == Op::LoadIndex && in.operands.size() >= 2) {
                        if (is_slot_load(in.operands[1], adj_s)) {
                            ok = false;
                            break;
                        }
                        if (is_slot_load(in.operands[0], adj_s)) {
                            adj_load_idxs.push_back(vid);
                            continue;
                        }
                        continue;
                    }
                    for (ValueId op : in.operands) {
                        if (is_slot_load(op, adj_s)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
                if (b.terminator != InvalidValue) {
                    for (ValueId op : f.inst(b.terminator).operands) {
                        if (is_slot_load(op, adj_s)) {
                            ok = false;
                            break;
                        }
                    }
                }
                if (!ok) {
                    break;
                }
            }
            if (!ok || adj_ma == InvalidValue || row_s == UINT32_MAX || adj_load_idxs.empty()) {
                continue;
            }
            auto uit = users_of.find(adj_ma);
            if (uit != users_of.end()) {
                for (ValueId uid : uit->second) {
                    const Inst &uin = f.inst(uid);
                    if (uin.op == Op::Pop || (uin.op == Op::StoreSlot && uin.imm_u32 == adj_s)) {
                        continue;
                    }
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                continue;
            }
            // every row load must flow into the view slot
            std::unordered_map<ValueId, uint32_t> local_li_view;
            for (ValueId lid : adj_load_idxs) {
                uint32_t vs = UINT32_MAX;
                auto lit = users_of.find(lid);
                if (lit == users_of.end()) {
                    ok = false;
                    break;
                }
                for (ValueId uid : lit->second) {
                    const Inst &uin = f.inst(uid);
                    if (uin.op == Op::Pop) {
                        continue;
                    }
                    if (uin.op == Op::CallMethod && uin.operands.size() == 1 && uin.operands[0] == lid && uin.imm_u32 == methods.length_method_idx &&
                        uin.imm_int == 0) {
                        continue;
                    }
                    if (uin.op == Op::LoadProperty && uin.operands.size() == 1 && uin.operands[0] == lid && uin.imm_u32 == methods.length_method_idx) {
                        continue;
                    }
                    if (uin.op == Op::StoreSlot && uin.operands.size() == 1 && unwrap_dup(uin.operands[0]) == lid) {
                        if (vs == UINT32_MAX) {
                            vs = uin.imm_u32;
                        } else if (vs != uin.imm_u32) {
                            ok = false;
                            break;
                        }
                        continue;
                    }
                    ok = false;
                    break;
                }
                if (!ok || vs == UINT32_MAX || !slot_ok_base(vs) || vs == adj_s || vs == row_s) {
                    ok = false;
                    break;
                }
                local_li_view[lid] = vs;
                view_set.insert(vs);
            }
            if (!ok) {
                continue;
            }
            ValueId row_ma = InvalidValue;
            int64_t degree = 0;
            if (!find_row_degree(adj_s, row_s, row_ma, degree)) {
                continue;
            }
            // validate view slots read only length or indexed values
            for (uint32_t vs : view_set) {
                for (const Block &b : f.blocks) {
                    for (ValueId p : b.phis) {
                        for (ValueId op : f.inst(p).operands) {
                            if (is_slot_load(op, vs)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                             in.op == Op::StrAppendSlot) &&
                            in.imm_u32 == vs) {
                            ok = false;
                            break;
                        }
                        if (in.op == Op::CopySlot && (in.imm_u32 == vs || static_cast<uint32_t>(in.imm_int) == vs)) {
                            ok = false;
                            break;
                        }
                        if (in.op == Op::StoreSlot && in.imm_u32 == vs) {
                            ValueId rhs = unwrap_dup(in.operands[0]);
                            auto mit = local_li_view.find(rhs);
                            if (mit != local_li_view.end() && mit->second == vs) {
                                continue;
                            }
                            if (f.inst(rhs).op == Op::LoadSlot && f.inst(rhs).imm_u32 == vs) {
                                continue;
                            }
                            ok = false;
                            break;
                        }
                        if (in.op == Op::Pop || in.op == Op::Dup) {
                            continue;
                        }
                        if (in.op == Op::CallMethod && !in.operands.empty()) {
                            for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                                if (is_slot_load(in.operands[oi], vs)) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (!ok) {
                                break;
                            }
                            if (is_slot_load(in.operands[0], vs)) {
                                if (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) {
                                    continue;
                                }
                                ok = false;
                                break;
                            }
                            continue;
                        }
                        if (in.op == Op::LoadProperty && !in.operands.empty() && is_slot_load(in.operands[0], vs)) {
                            if (in.imm_u32 != methods.length_method_idx) {
                                ok = false;
                                break;
                            }
                            continue;
                        }
                        if (in.op == Op::LoadIndex && in.operands.size() >= 2) {
                            if (is_slot_load(in.operands[1], vs)) {
                                ok = false;
                                break;
                            }
                            continue;
                        }
                        for (ValueId op : in.operands) {
                            if (is_slot_load(op, vs)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                    if (b.terminator != InvalidValue) {
                        for (ValueId op : f.inst(b.terminator).operands) {
                            if (is_slot_load(op, vs)) {
                                ok = false;
                                break;
                            }
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
            }
            if (!ok) {
                continue;
            }

            const size_t idx = flat2d_infos.size();
            Flat2DInfo info;
            info.adj_slot = adj_s;
            info.row_slot = row_s;
            info.degree = degree;
            info.use_i32 = true;
            int64_t max_nonneg_lt = 0;
            bool all_nonneg_bounded = true;
            auto is_slot_nonneg = [&](uint32_t ns) -> bool {
                if (ns >= orig_slots) {
                    return false;
                }
                bool saw_w = false;
                for (const Block &nb : f.blocks) {
                    for (ValueId nvid : nb.insts) {
                        const Inst &ni = f.inst(nvid);
                        if ((ni.op == Op::StoreSlot || ni.op == Op::StoreImmSlot || ni.op == Op::CopySlot || ni.op == Op::StoreNSlot ||
                             ni.op == Op::StoreBImmSlot || ni.op == Op::StoreCSlot) &&
                            ni.imm_u32 == ns) {
                            saw_w = true;
                            if (ni.op == Op::StoreImmSlot && ni.imm_int >= 0) {
                                continue;
                            }
                            if (ni.op == Op::StoreSlot && ni.operands.size() == 1) {
                                const Inst &rv = f.inst(unwrap_dup(ni.operands[0]));
                                if (rv.op == Op::IConst && rv.imm_int >= 0) {
                                    continue;
                                }
                                // match an LCG multiply and modulo with safe bounds
                                if (rv.op == Op::IMod && rv.operands.size() == 2) {
                                    int64_t mv = 0;
                                    const Inst &mi = f.inst(rv.operands[1]);
                                    if (mi.op == Op::IConst) {
                                        mv = mi.imm_int;
                                    } else if (mi.op == Op::LoadGlobal && global_const_ints.count(mi.imm_u32)) {
                                        mv = global_const_ints.at(mi.imm_u32);
                                    }
                                    const Inst &li = f.inst(rv.operands[0]);
                                    if (mv > 0 && mv <= 2147483647LL && li.op == Op::IMul && li.operands.size() == 2 && is_slot_load(li.operands[0], ns) &&
                                        f.inst(li.operands[1]).op == Op::IConst && f.inst(li.operands[1]).imm_int > 0 &&
                                        f.inst(li.operands[1]).imm_int <= 1000000LL) {
                                        continue;
                                    }
                                }
                            }
                            return false;
                        }
                    }
                }
                return saw_w;
            };
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op == Op::CallMethod && in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2 &&
                        is_slot_load(in.operands[0], row_s)) {
                        const Inst &val_i = f.inst(unwrap_dup(in.operands[1]));
                        const bool ok_i32 = (val_i.op == Op::IConst && val_i.imm_int >= -2147483647LL && val_i.imm_int <= 2147483647LL) ||
                                            (val_i.op == Op::IMod && val_i.operands.size() == 2 && f.inst(val_i.operands[1]).op == Op::IConst &&
                                             f.inst(val_i.operands[1]).imm_int >= 1 && f.inst(val_i.operands[1]).imm_int <= 2147483647LL);
                        if (!ok_i32) {
                            info.use_i32 = false;
                        }
                        if (val_i.op == Op::IConst && val_i.imm_int >= 0 && val_i.imm_int < 2147483647LL) {
                            max_nonneg_lt = std::max(max_nonneg_lt, val_i.imm_int + 1);
                        } else if (val_i.op == Op::IMod && val_i.operands.size() == 2 && f.inst(val_i.operands[1]).op == Op::IConst &&
                                   f.inst(val_i.operands[1]).imm_int >= 1 && f.inst(val_i.operands[1]).imm_int <= 2147483647LL &&
                                   f.inst(unwrap_dup(val_i.operands[0])).op == Op::LoadSlot && is_slot_nonneg(f.inst(unwrap_dup(val_i.operands[0])).imm_u32)) {
                            max_nonneg_lt = std::max(max_nonneg_lt, f.inst(val_i.operands[1]).imm_int);
                        } else {
                            all_nonneg_bounded = false;
                        }
                    }
                }
            }
            if (all_nonneg_bounded && max_nonneg_lt > 0) {
                info.elem_nonneg_lt = max_nonneg_lt;
            }
            info.view_slots.assign(view_set.begin(), view_set.end());
            flat2d_infos.push_back(std::move(info));
            flat2d_adj_map[adj_s] = idx;
            flat2d_row_map[row_s] = idx;
            flat2d_ma_adj[adj_ma] = idx;
            flat2d_ma_row[row_ma] = idx;
            gc_root_slot[adj_ma] = UINT32_MAX;
            gc_root_slot[row_ma] = UINT32_MAX;
            slot_in_alloca[adj_s] = false;
            slot_wt_alloca[adj_s] = false;
            slot_in_alloca[row_s] = false;
            slot_wt_alloca[row_s] = false;
            for (uint32_t vs : view_set) {
                flat2d_view_map[vs] = idx;
                slot_in_alloca[vs] = false;
                slot_wt_alloca[vs] = false;
            }
            for (const auto &kv : local_li_view) {
                flat2d_li_view[kv.first] = kv.second;
            }
        }
    }
    // compact unboxed int arrays to i32 when all writes fit in i32
    std::vector<int64_t> ua_filled_min_len(orig_slots, 0);
    std::vector<int64_t> slot_from_f2d_lt(orig_slots, 0);
    {
        // detect unboxed arrays filled by a counted push loop
        for (const Block &hb : f.blocks) {
            if (hb.terminator == InvalidValue) {
                continue;
            }
            const Inst &tm = f.inst(hb.terminator);
            if (tm.op != Op::Branch || tm.operands.empty()) {
                continue;
            }
            const Inst &cmp = f.inst(tm.operands[0]);
            if (cmp.op != Op::ICmpLt || cmp.operands.size() != 2) {
                continue;
            }
            const Inst &cl = f.inst(cmp.operands[0]);
            const Inst &cr = f.inst(cmp.operands[1]);
            if (cl.op != Op::LoadSlot || cr.op != Op::IConst || cr.imm_int <= 0 || cr.imm_int > 100000000LL) {
                continue;
            }
            const uint32_t cs = cl.imm_u32;
            const int64_t N = cr.imm_int;
            const BlockId body_id = tm.target0;
            if (body_id < 0 || static_cast<size_t>(body_id) >= f.blocks.size()) {
                continue;
            }
            const Block &body = f.blocks[body_id];
            bool init_zero = false;
            bool inc_one = false;
            for (const Block &pb : f.blocks) {
                if (pb.id == body_id || pb.id == hb.id) {
                    continue;
                }
                for (ValueId pvid : pb.insts) {
                    const Inst &pi = f.inst(pvid);
                    if (pi.op == Op::StoreImmSlot && pi.imm_u32 == cs && pi.imm_int == 0) {
                        init_zero = true;
                    }
                }
            }
            for (ValueId bvid : body.insts) {
                const Inst &bi = f.inst(bvid);
                if (bi.op == Op::StoreSlot && bi.imm_u32 == cs && bi.operands.size() == 1) {
                    const Inst &rhs = f.inst(bi.operands[0]);
                    if (rhs.op == Op::IAdd && rhs.operands.size() == 2 && f.inst(rhs.operands[1]).op == Op::IConst && f.inst(rhs.operands[1]).imm_int == 1) {
                        inc_one = true;
                    }
                }
            }
            if (!init_zero || !inc_one) {
                continue;
            }
            for (ValueId bvid : body.insts) {
                const Inst &bi = f.inst(bvid);
                if (bi.op == Op::CallMethod && bi.imm_u32 == methods.push_idx && bi.imm_int == 1 && bi.operands.size() == 2 &&
                    f.inst(bi.operands[0]).op == Op::LoadSlot) {
                    const uint32_t arr_s = f.inst(bi.operands[0]).imm_u32;
                    if (arr_s < orig_slots && slot_unboxed_arr[arr_s] && !slot_ua_is_boxed[arr_s]) {
                        // require a single MakeArray and no later reallocation
                        int ma_cnt = 0;
                        for (const Block &ab : f.blocks) {
                            for (ValueId avid : ab.insts) {
                                const Inst &ai = f.inst(avid);
                                if (ai.op == Op::MakeArray && make_array_ua_slot.count(avid) && make_array_ua_slot[avid] == arr_s) {
                                    ma_cnt++;
                                }
                            }
                        }
                        if (ma_cnt == 1 && N > ua_filled_min_len[arr_s]) {
                            ua_filled_min_len[arr_s] = N;
                        }
                    }
                }
            }
        }
        // track slots assigned only from flat2d views with known non-negative bounds
        for (uint32_t s = 0; s < orig_slots; ++s) {
            int64_t bound = 0;
            bool ok = true;
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    const bool w =
                        ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                          in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                         in.imm_u32 == s);
                    if (!w) {
                        continue;
                    }
                    if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                        const Inst &rhs = f.inst(in.operands[0]);
                        if (rhs.op == Op::LoadIndex && rhs.operands.size() == 2 && f.inst(rhs.operands[0]).op == Op::LoadSlot &&
                            flat2d_view_map.count(f.inst(rhs.operands[0]).imm_u32)) {
                            const auto &fi = flat2d_infos[flat2d_view_map[f.inst(rhs.operands[0]).imm_u32]];
                            if (fi.elem_nonneg_lt > 0) {
                                bound = std::max(bound, fi.elem_nonneg_lt);
                                continue;
                            }
                        }
                    }
                    ok = false;
                    break;
                }
                if (!ok) {
                    break;
                }
            }
            if (ok && bound > 0) {
                slot_from_f2d_lt[s] = bound;
            }
        }
    }
    std::vector<bool> slot_nonneg(orig_slots, false);
    for (uint32_t s = 0; s < orig_slots; ++s) {
        if (s < f.num_params) {
            continue;
        }
        bool has_write = false;
        bool ok = true;
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                const bool w =
                    ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                      in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                     in.imm_u32 == s);
                if (!w) {
                    continue;
                }
                has_write = true;
                if (in.op == Op::StoreImmSlot && in.imm_int >= 0) {
                    continue;
                }
                if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                    const Inst &rhs = f.inst(in.operands[0]);
                    if (rhs.op == Op::IConst && rhs.imm_int >= 0) {
                        continue;
                    }
                    if (rhs.op == Op::IAdd && rhs.operands.size() == 2 && f.inst(rhs.operands[0]).op == Op::LoadSlot && f.inst(rhs.operands[0]).imm_u32 == s &&
                        f.inst(rhs.operands[1]).op == Op::IConst && f.inst(rhs.operands[1]).imm_int >= 0) {
                        continue;
                    }
                }
                ok = false;
                break;
            }
            if (!ok) {
                break;
            }
        }
        if (ok && has_write) {
            slot_nonneg[s] = true;
        }
    }
    {
        std::vector<bool> slot_fits_i32(orig_slots, false);
        for (const Block &hb : f.blocks) {
            if (hb.terminator == InvalidValue) {
                continue;
            }
            const Inst &tm = f.inst(hb.terminator);
            if (tm.op != Op::Branch || tm.operands.empty()) {
                continue;
            }
            const Inst &cmp = f.inst(tm.operands[0]);
            if ((cmp.op != Op::ICmpLt && cmp.op != Op::ICmpLe) || cmp.operands.size() != 2) {
                continue;
            }
            const Inst &cl = f.inst(cmp.operands[0]);
            const Inst &cr = f.inst(cmp.operands[1]);
            if (cl.op != Op::LoadSlot || cr.op != Op::IConst || cr.imm_int < 0 || cr.imm_int > 1000000000LL) {
                continue;
            }
            const uint32_t cs = cl.imm_u32;
            if (cs >= orig_slots) {
                continue;
            }
            bool ok = true;
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    const bool w =
                        ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                          in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                         in.imm_u32 == cs);
                    if (!w) {
                        continue;
                    }
                    if (in.op == Op::StoreImmSlot && in.imm_int >= 0 && in.imm_int <= cr.imm_int) {
                        continue;
                    }
                    if (b.id != hb.id && in.op == Op::StoreSlot && in.operands.size() == 1) {
                        const Inst &rhs = f.inst(in.operands[0]);
                        const Inst *addp = (rhs.op == Op::Dup && !rhs.operands.empty()) ? &f.inst(rhs.operands[0]) : &rhs;
                        if (addp->op == Op::IAdd && addp->operands.size() == 2) {
                            const Inst &a0 = f.inst(addp->operands[0]);
                            const Inst &a1 = f.inst(addp->operands[1]);
                            const bool is_iv =
                                (a0.op == Op::LoadSlot && a0.imm_u32 == cs) ||
                                (a0.op == Op::Dup && !a0.operands.empty() && f.inst(a0.operands[0]).op == Op::LoadSlot && f.inst(a0.operands[0]).imm_u32 == cs);
                            if (is_iv && a1.op == Op::IConst && a1.imm_int == 1) {
                                continue;
                            }
                        }
                    }
                    ok = false;
                    break;
                }
                if (!ok) {
                    break;
                }
            }
            if (ok) {
                slot_fits_i32[cs] = true;
            }
        }
        auto val_fits_i32 = [&](ValueId v, int depth) -> bool {
            if (v == InvalidValue || depth > 4) {
                return false;
            }
            const Inst &vi = f.inst(v);
            if (vi.op == Op::Dup && !vi.operands.empty()) {
                const Inst &inner = f.inst(vi.operands[0]);
                if (inner.op == Op::IConst) {
                    return inner.imm_int >= -2147483647LL && inner.imm_int <= 2147483647LL;
                }
                if (inner.op == Op::IMod && inner.operands.size() == 2) {
                    const Inst &m = f.inst(inner.operands[1]);
                    if (m.op == Op::IConst && m.imm_int >= 1 && m.imm_int <= 2147483647LL) {
                        return true;
                    }
                }
            }
            if (vi.op == Op::IConst) {
                return vi.imm_int >= -2147483647LL && vi.imm_int <= 2147483647LL;
            }
            if (vi.op == Op::IMod && vi.operands.size() == 2) {
                const Inst &m = f.inst(vi.operands[1]);
                if (m.op == Op::IConst && m.imm_int >= 1 && m.imm_int <= 2147483647LL) {
                    return true;
                }
                if (m.op == Op::LoadGlobal) {
                    auto git = global_const_ints.find(m.imm_u32);
                    if (git != global_const_ints.end() && git->second >= 1 && git->second <= 2147483647LL) {
                        return true;
                    }
                }
            }
            if (vi.op == Op::LoadIndex && vi.operands.size() >= 1) {
                const Inst &obj = f.inst(vi.operands[0]);
                if (obj.op == Op::LoadSlot && obj.imm_u32 < orig_slots && slot_ua_is_i32[obj.imm_u32]) {
                    return true;
                }
                if (obj.op == Op::LoadSlot && flat2d_view_map.count(obj.imm_u32) && flat2d_infos[flat2d_view_map[obj.imm_u32]].use_i32) {
                    return true;
                }
            }
            if (vi.op == Op::LoadSlot && vi.imm_u32 < orig_slots && slot_fits_i32[vi.imm_u32]) {
                return true;
            }
            return false;
        };
        // propagate i32 bounds for local scalar slots
        for (bool chg = true; chg;) {
            chg = false;
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (slot_fits_i32[s]) {
                    continue;
                }
                int wcount = 0;
                bool ok = true;
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        const bool w =
                            ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                              in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                             in.imm_u32 == s);
                        if (!w) {
                            continue;
                        }
                        wcount++;
                        if (in.op == Op::StoreSlot && in.operands.size() == 1 && val_fits_i32(in.operands[0], 0)) {
                            continue;
                        }
                        if (in.op == Op::StoreImmSlot && in.imm_int >= -2147483647LL && in.imm_int <= 2147483647LL) {
                            continue;
                        }
                        ok = false;
                        break;
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (ok && wcount > 0) {
                    slot_fits_i32[s] = true;
                    chg = true;
                }
            }
        }
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (slot_unboxed_arr[s] && !slot_ua_is_boxed[s] && !const_int_arr_global.count(s)) {
                slot_ua_is_i32[s] = true;
            }
        }
        for (bool chg = true; chg;) {
            chg = false;
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (!slot_ua_is_i32[s]) {
                    continue;
                }
                bool ok = true;
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if (in.op == Op::MakeArray && make_array_ua_slot.count(vid) && make_array_ua_slot[vid] == s) {
                            for (ValueId ev : in.operands) {
                                if (!val_fits_i32(ev, 0)) {
                                    ok = false;
                                    break;
                                }
                            }
                        } else if (in.op == Op::CallMethod && in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2 &&
                                   f.inst(in.operands[0]).op == Op::LoadSlot && f.inst(in.operands[0]).imm_u32 == s) {
                            if (!val_fits_i32(in.operands[1], 0)) {
                                ok = false;
                            }
                        } else if (in.op == Op::StoreIndex && in.operands.size() == 3 && f.inst(in.operands[0]).op == Op::LoadSlot &&
                                   f.inst(in.operands[0]).imm_u32 == s) {
                            if (!val_fits_i32(in.operands[2], 0)) {
                                ok = false;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (!ok) {
                    slot_ua_is_i32[s] = false;
                    chg = true;
                }
            }
        }
    }
    // find non-escaping local StrConcatN string slots
    std::vector<bool> slot_stack_str(orig_slots, false);
    std::unordered_map<ValueId, uint32_t> strconcat_stack_slot;
    std::vector<bool> slot_stack_split(orig_slots, false);
    std::unordered_map<ValueId, uint32_t> split_stack_slot; // CallMethod(split) vid -> split slot
    std::vector<bool> slot_str_slice(orig_slots, false);
    std::unordered_map<ValueId, uint32_t> loadidx_slice_slot; // LoadIndex vid -> slice slot
    {
        auto unwrap_dup = [&](ValueId v) -> ValueId {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            return v;
        };
        auto is_const_str_len = [&](ValueId v, size_t min_l, size_t max_l) -> bool {
            const Inst &ci = f.inst(v);
            if (ci.op != Op::LoadConst || ci.imm_u32 >= fm.constants.size() || fm.constants[ci.imm_u32].type != Constant::Type::STRING) {
                return false;
            }
            uint32_t sidx = fm.constants[ci.imm_u32].string_idx;
            return sidx < chunk.strings.size() && chunk.strings[sidx].size() >= min_l && chunk.strings[sidx].size() <= max_l;
        };
        // find candidate split and slice slots
        std::vector<std::vector<ValueId>> split_defs(orig_slots);
        std::vector<bool> split_bad(orig_slots, false);
        std::vector<std::vector<ValueId>> slice_defs(orig_slots);
        std::vector<bool> slice_bad(orig_slots, false);
        for (uint32_t s = 0; s < orig_slots; ++s) {
            bool base_bad =
                (s < f.num_params || (s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0) || slot_unboxed_arr[s] || slot_in_alloca[s]);
            split_bad[s] = base_bad;
            slice_bad[s] = base_bad;
        }
        // record split call and index users
        std::unordered_map<ValueId, std::vector<ValueId>> val_users;
        for (const Block &b : f.blocks) {
            auto rec = [&](ValueId uid) {
                const Inst &uin = f.inst(uid);
                for (ValueId op : uin.operands) {
                    if (op != InvalidValue) {
                        val_users[op].push_back(uid);
                    }
                }
            };
            for (ValueId p : b.phis) {
                rec(p);
            }
            for (ValueId vid : b.insts) {
                rec(vid);
            }
            if (b.terminator != InvalidValue) {
                rec(b.terminator);
            }
        }
        for (const Block &b : f.blocks) {
            for (ValueId p : b.phis) {
                for (ValueId op : f.inst(p).operands) {
                    ValueId u = unwrap_dup(op);
                    if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                        split_bad[f.inst(u).imm_u32] = true;
                        slice_bad[f.inst(u).imm_u32] = true;
                    }
                }
            }
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::StrAppendSlot
                    ) &&
                    in.imm_u32 < orig_slots) {
                    split_bad[in.imm_u32] = true;
                    slice_bad[in.imm_u32] = true;
                } else if (in.op == Op::CopySlot) {
                    if (in.imm_u32 < orig_slots) {
                        split_bad[in.imm_u32] = true;
                        slice_bad[in.imm_u32] = true;
                    }
                    if (static_cast<uint32_t>(in.imm_int) < orig_slots) {
                        split_bad[static_cast<uint32_t>(in.imm_int)] = true;
                        slice_bad[static_cast<uint32_t>(in.imm_int)] = true;
                    }
                } else if (in.op == Op::StoreSlot && in.imm_u32 < orig_slots) {
                    ValueId rhs = unwrap_dup(in.operands[0]);
                    const Inst &ri = f.inst(rhs);
                    if (ri.op == Op::CallMethod && ri.imm_u32 == methods.split_idx && ri.imm_int == 1 && ri.operands.size() == 2 &&
                        is_const_str_len(ri.operands[1], 1, 1)) {
                        split_defs[in.imm_u32].push_back(rhs);
                    } else if (!(ri.op == Op::LoadSlot && ri.imm_u32 == in.imm_u32)) {
                        split_bad[in.imm_u32] = true;
                    }
                    if (ri.op == Op::LoadIndex && ri.operands.size() == 2) {
                        slice_defs[in.imm_u32].push_back(rhs);
                    } else if (!(ri.op == Op::LoadSlot && ri.imm_u32 == in.imm_u32)) {
                        slice_bad[in.imm_u32] = true;
                    }
                } else if (in.op == Op::Pop || in.op == Op::Dup) {
                    // benign
                } else if (in.op == Op::LoadIndex && in.operands.size() == 2) {
                    ValueId u0 = unwrap_dup(in.operands[0]);
                    if (u0 != InvalidValue && f.inst(u0).op == Op::LoadSlot && f.inst(u0).imm_u32 < orig_slots) {
                        slice_bad[f.inst(u0).imm_u32] = true;
                    }
                    ValueId u1 = unwrap_dup(in.operands[1]);
                    if (u1 != InvalidValue && f.inst(u1).op == Op::LoadSlot && f.inst(u1).imm_u32 < orig_slots) {
                        split_bad[f.inst(u1).imm_u32] = true;
                        slice_bad[f.inst(u1).imm_u32] = true;
                    }
                } else if (in.op == Op::CallMethod && !in.operands.empty()) {
                    const bool ok_split_m = (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1);
                    const bool ok_slice_m =
                        (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) ||
                        (in.imm_u32 == methods.starts_with_idx && in.imm_int == 1 && in.operands.size() == 2 && is_const_str_len(in.operands[1], 1, 8));
                    for (size_t oi = 0; oi < in.operands.size(); ++oi) {
                        ValueId u = unwrap_dup(in.operands[oi]);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            if (!(oi == 0 && ok_split_m)) {
                                split_bad[f.inst(u).imm_u32] = true;
                            }
                            if (!(oi == 0 && ok_slice_m)) {
                                slice_bad[f.inst(u).imm_u32] = true;
                            }
                        }
                    }
                } else if (in.op == Op::SubstrToNumber && in.operands.size() == 2) {
                    ValueId u0 = unwrap_dup(in.operands[0]);
                    if (u0 != InvalidValue && f.inst(u0).op == Op::LoadSlot && f.inst(u0).imm_u32 < orig_slots) {
                        split_bad[f.inst(u0).imm_u32] = true;
                    }
                    ValueId u1 = unwrap_dup(in.operands[1]);
                    if (u1 != InvalidValue && f.inst(u1).op == Op::LoadSlot && f.inst(u1).imm_u32 < orig_slots) {
                        split_bad[f.inst(u1).imm_u32] = true;
                        slice_bad[f.inst(u1).imm_u32] = true;
                    }
                } else {
                    for (ValueId op : in.operands) {
                        ValueId u = unwrap_dup(op);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            split_bad[f.inst(u).imm_u32] = true;
                            slice_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                }
            }
            if (b.terminator != InvalidValue) {
                for (ValueId op : f.inst(b.terminator).operands) {
                    ValueId u = unwrap_dup(op);
                    if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                        split_bad[f.inst(u).imm_u32] = true;
                        slice_bad[f.inst(u).imm_u32] = true;
                    }
                }
            }
        }
        // validate slice slots
        std::unordered_map<ValueId, uint32_t> cand_loadidx_to_slice;
        std::unordered_set<uint32_t> valid_slice_slots;
        for (uint32_t kv = 0; kv < orig_slots; ++kv) {
            if (slice_bad[kv] || slice_defs[kv].empty()) {
                continue;
            }
            bool ok = true;
            for (ValueId lv : slice_defs[kv]) {
                auto uit = val_users.find(lv);
                if (uit != val_users.end()) {
                    for (ValueId uid : uit->second) {
                        const Inst &uin = f.inst(uid);
                        if (uin.op == Op::Pop) {
                            continue;
                        }
                        if (uin.op == Op::StoreSlot && uin.imm_u32 == kv) {
                            continue;
                        }
                        if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == lv &&
                            ((uin.imm_u32 == methods.length_method_idx && uin.imm_int == 0) ||
                             (uin.imm_u32 == methods.starts_with_idx && uin.imm_int == 1 && is_const_str_len(uin.operands[1], 1, 8)))) {
                            continue;
                        }
                        if (uin.op == Op::SubstrToNumber && uin.operands.size() == 2 && uin.operands[0] == lv) {
                            continue;
                        }
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
            }
            if (ok) {
                valid_slice_slots.insert(kv);
                for (ValueId lv : slice_defs[kv]) {
                    cand_loadidx_to_slice[lv] = kv;
                }
            }
        }
        // validate split slots
        std::unordered_map<ValueId, uint32_t> cand_split_to_slot;
        std::unordered_map<uint32_t, uint32_t> split_slot_src_str;
        for (uint32_t p = 0; p < orig_slots; ++p) {
            if (split_bad[p] || split_defs[p].size() != 1) {
                continue;
            }
            ValueId sv = split_defs[p][0];
            ValueId src_u = unwrap_dup(f.inst(sv).operands[0]);
            if (src_u == InvalidValue || f.inst(src_u).op != Op::LoadSlot || f.inst(src_u).imm_u32 >= orig_slots) {
                continue;
            }
            uint32_t src_s = f.inst(src_u).imm_u32;
            bool ok = true;
            auto uit = val_users.find(sv);
            if (uit != val_users.end()) {
                for (ValueId uid : uit->second) {
                    const Inst &uin = f.inst(uid);
                    if (uin.op == Op::Pop) {
                        continue;
                    }
                    if (uin.op == Op::StoreSlot && uin.imm_u32 == p) {
                        continue;
                    }
                    if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == sv && uin.imm_u32 == methods.length_method_idx &&
                        uin.imm_int == 0) {
                        continue;
                    }
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                continue;
            }
            // Every LoadIndex(p, idx) must be in cand_loadidx_to_slice.
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op == Op::LoadIndex && in.operands.size() == 2) {
                        ValueId r = unwrap_dup(in.operands[0]);
                        if (r != InvalidValue && f.inst(r).op == Op::LoadSlot && f.inst(r).imm_u32 == p) {
                            if (!cand_loadidx_to_slice.count(vid)) {
                                ok = false;
                                break;
                            }
                        }
                    }
                }
                if (!ok) {
                    break;
                }
            }
            if (ok) {
                cand_split_to_slot[sv] = p;
                split_slot_src_str[p] = src_s;
            }
        }

        std::vector<std::vector<ValueId>> slot_scns(orig_slots);
        std::vector<bool> slot_bad(orig_slots, false);
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (s < f.num_params || (s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0) || slot_unboxed_arr[s] || slot_in_alloca[s]) {
                slot_bad[s] = true;
            }
        }
        for (const Block &b : f.blocks) {
            for (ValueId p : b.phis) {
                for (ValueId op : f.inst(p).operands) {
                    ValueId u = unwrap_dup(op);
                    if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                        slot_bad[f.inst(u).imm_u32] = true;
                    }
                }
            }
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::StrAppendSlot
                    ) &&
                    in.imm_u32 < orig_slots) {
                    slot_bad[in.imm_u32] = true;
                } else if (in.op == Op::CopySlot) {
                    if (in.imm_u32 < orig_slots) {
                        slot_bad[in.imm_u32] = true;
                    }
                    if (static_cast<uint32_t>(in.imm_int) < orig_slots) {
                        slot_bad[static_cast<uint32_t>(in.imm_int)] = true;
                    }
                } else if (in.op == Op::StoreSlot && in.imm_u32 < orig_slots) {
                    ValueId rhs = unwrap_dup(in.operands[0]);
                    if (rhs != InvalidValue && f.inst(rhs).op == Op::StrConcatN && f.inst(rhs).operands.size() <= 16) {
                        slot_scns[in.imm_u32].push_back(rhs);
                    } else if (!(rhs != InvalidValue && f.inst(rhs).op == Op::LoadSlot && f.inst(rhs).imm_u32 == in.imm_u32)) {
                        slot_bad[in.imm_u32] = true;
                    }
                } else if (in.op == Op::Pop || in.op == Op::Dup) {
                    // benign
                } else if (in.op == Op::CallMethod && !in.operands.empty()) {
                    const bool ok_m =
                        (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) ||
                        (in.imm_u32 == methods.char_code_at_idx && in.imm_int == 1 && in.operands.size() == 2) ||
                        (in.imm_u32 == methods.starts_with_idx && in.imm_int == 1 && in.operands.size() == 2 && is_const_str_len(in.operands[1], 1, 8)) ||
                        (cand_split_to_slot.count(vid) != 0);
                    for (size_t oi = 0; oi < in.operands.size(); ++oi) {
                        if (oi == 0 && ok_m) {
                            continue;
                        }
                        ValueId u = unwrap_dup(in.operands[oi]);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            slot_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                } else if (in.op == Op::LoadProperty && !in.operands.empty()) {
                    const bool ok_p = (in.imm_u32 == methods.length_method_idx && in.operands.size() == 1);
                    if (!ok_p) {
                        ValueId u = unwrap_dup(in.operands[0]);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            slot_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                } else {
                    for (ValueId op : in.operands) {
                        ValueId u = unwrap_dup(op);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            slot_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                }
            }
            if (b.terminator != InvalidValue) {
                for (ValueId op : f.inst(b.terminator).operands) {
                    ValueId u = unwrap_dup(op);
                    if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                        slot_bad[f.inst(u).imm_u32] = true;
                    }
                }
            }
        }
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (slot_bad[s] || slot_scns[s].empty()) {
                continue;
            }
            bool ok = true;
            for (ValueId sv : slot_scns[s]) {
                if (strconcat_stack_slot.count(sv)) {
                    ok = false;
                    break;
                }
                auto uit = val_users.find(sv);
                if (uit != val_users.end()) {
                    for (ValueId uid : uit->second) {
                        const Inst &uin = f.inst(uid);
                        if (uin.op == Op::Pop) {
                            continue;
                        }
                        if (uin.op == Op::StoreSlot && uin.imm_u32 == s) {
                            continue;
                        }
                        if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == sv &&
                            ((uin.imm_u32 == methods.length_method_idx && uin.imm_int == 0) || (uin.imm_u32 == methods.char_code_at_idx && uin.imm_int == 1) ||
                             (uin.imm_u32 == methods.starts_with_idx && uin.imm_int == 1 && is_const_str_len(uin.operands[1], 1, 8)) ||
                             cand_split_to_slot.count(uid) != 0)) {
                            continue;
                        }
                        if (uin.op == Op::LoadProperty && !uin.operands.empty() && uin.operands[0] == sv && uin.imm_u32 == methods.length_method_idx) {
                            continue;
                        }
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
            }
            if (!ok) {
                continue;
            }
            slot_stack_str[s] = true;
            for (ValueId sv : slot_scns[s]) {
                strconcat_stack_slot[sv] = s;
                gc_root_slot[sv] = UINT32_MAX;
            }
        }
        // activate stack split slots and their slice slots
        for (const auto &[sv, p] : cand_split_to_slot) {
            uint32_t src_s = split_slot_src_str[p];
            if (!slot_stack_str[src_s]) {
                continue;
            }
            slot_stack_split[p] = true;
            split_stack_slot[sv] = p;
            gc_root_slot[sv] = UINT32_MAX;
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op == Op::LoadIndex && in.operands.size() == 2) {
                        ValueId r = unwrap_dup(in.operands[0]);
                        if (r != InvalidValue && f.inst(r).op == Op::LoadSlot && f.inst(r).imm_u32 == p) {
                            uint32_t kv = cand_loadidx_to_slice[vid];
                            slot_str_slice[kv] = true;
                            loadidx_slice_slot[vid] = kv;
                            gc_root_slot[vid] = UINT32_MAX;
                        }
                    }
                }
            }
        }
    }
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

    // clear GC roots for provably scalar values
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
    {
        std::unordered_set<uint32_t> cleared_slots;
        for (size_t v = 0; v < f.insts.size(); ++v) {
            if (gc_root_slot[v] != UINT32_MAX && is_provably_scalar(static_cast<ValueId>(v), 0)) {
                cleared_slots.insert(gc_root_slot[v]);
                gc_root_slot[v] = UINT32_MAX;
            }
        }
        if (!cleared_slots.empty()) {
            for (auto &vec : clear_gc_roots_after) {
                vec.erase(std::remove_if(vec.begin(), vec.end(), [&](uint32_t s) { return cleared_slots.count(s) != 0; }), vec.end());
            }
        }
        // promote scalar-only write-through slots to pure allocas
        std::vector<bool> slot_scalar_ok(orig_slots, false);
        for (uint32_t s = f.num_params; s < orig_slots; ++s) {
            if (slot_wt_alloca[s]) {
                slot_scalar_ok[s] = true;
            }
        }
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::StoreSlot && in.imm_u32 < orig_slots && slot_scalar_ok[in.imm_u32]) {
                    if (!is_provably_scalar(in.operands[0], 0)) {
                        slot_scalar_ok[in.imm_u32] = false;
                    }
                } else if (in.op == Op::StoreCSlot && in.imm_u32 < orig_slots && slot_scalar_ok[in.imm_u32]) {
                    slot_scalar_ok[in.imm_u32] = false;
                } else if (in.op == Op::CopySlot && in.imm_u32 < orig_slots && slot_scalar_ok[in.imm_u32]) {
                    slot_scalar_ok[in.imm_u32] = false;
                }
            }
        }
        for (uint32_t s = f.num_params; s < orig_slots; ++s) {
            if (slot_scalar_ok[s]) {
                slot_in_alloca[s] = true;
                slot_wt_alloca[s] = false;
                slot_alloca_ty[s] = Ty::Unknown;
            }
        }
    }

    // detect short bounded loops that can skip shutdown polls
    std::vector<bool> aot_short_loop(f.blocks.size(), false);
    std::vector<int> aot_unroll_loop(f.blocks.size(), 0);
    std::unordered_set<ValueId> flat2d_inbounds_loads;
    for (int sl_pass = 0; sl_pass < 2; ++sl_pass) {
        for (int hbi = static_cast<int>(f.blocks.size()) - 1; hbi >= 0; --hbi) {
            const Block &hb = f.blocks[hbi];
            if (aot_short_loop[hb.id] && sl_pass > 0) {
                continue;
            }
            if (hb.short_bounded_loop) {
                aot_short_loop[hb.id] = true;
            }
            if (hb.terminator == InvalidValue) {
                continue;
            }
            const Inst &tm = f.inst(hb.terminator);
            if (tm.op != Op::Branch || tm.operands.empty()) {
                continue;
            }
            const Inst &cmp = f.inst(tm.operands[0]);
            if ((cmp.op != Op::ICmpLt && cmp.op != Op::ICmpLe) || cmp.operands.size() != 2) {
                continue;
            }
            const Inst &lhs = f.inst(cmp.operands[0]);
            const Inst &rhs = f.inst(cmp.operands[1]);
            if (lhs.op != Op::LoadSlot) {
                continue;
            }
            int64_t bound = -1;
            uint32_t f2d_guard_vs = UINT32_MAX;
            if (rhs.op == Op::IConst) {
                bound = rhs.imm_int;
            } else if (rhs.op == Op::LoadSlot) {
                // accept slots assigned only a small constant
                int64_t only_c = -1;
                bool ok_c = true;
                uint32_t f2d_vs = UINT32_MAX;
                for (const Block &cb : f.blocks) {
                    for (ValueId vid : cb.insts) {
                        const Inst &ci = f.inst(vid);
                        if (ci.op == Op::StoreSlot && ci.imm_u32 == rhs.imm_u32) {
                            const Inst &sv = f.inst(ci.operands[0]);
                            if (sv.op == Op::CallMethod && sv.imm_u32 == methods.length_method_idx && sv.imm_int == 0 && !sv.operands.empty()) {
                                int uas = ua_slot_of(sv.operands[0]);
                                if (uas >= 0 && const_int_arr_global.count(static_cast<uint32_t>(uas))) {
                                    int64_t cl = static_cast<int64_t>(const_int_arr_global.at(static_cast<uint32_t>(uas)).second);
                                    if (only_c == -1 || only_c == cl) {
                                        only_c = cl;
                                        continue;
                                    }
                                }
                                int sss = sstr_slot_of(sv.operands[0]);
                                if (sss >= 0) {
                                    if (only_c == -1 || only_c == 512) {
                                        only_c = 512;
                                        continue;
                                    }
                                }
                                if (f.inst(sv.operands[0]).op == Op::LoadSlot && flat2d_view_map.count(f.inst(sv.operands[0]).imm_u32)) {
                                    uint32_t vs = f.inst(sv.operands[0]).imm_u32;
                                    int64_t cl = flat2d_infos[flat2d_view_map[vs]].degree;
                                    if (only_c == -1 || only_c == cl) {
                                        only_c = cl;
                                        f2d_vs = (f2d_vs == UINT32_MAX || f2d_vs == vs) ? vs : UINT32_MAX - 1;
                                        continue;
                                    }
                                }
                                if (auto f2lv = flat2d_li_view.find(sv.operands[0]); f2lv != flat2d_li_view.end()) {
                                    uint32_t vs = f2lv->second;
                                    int64_t cl = flat2d_infos[flat2d_view_map[vs]].degree;
                                    if (only_c == -1 || only_c == cl) {
                                        only_c = cl;
                                        f2d_vs = (f2d_vs == UINT32_MAX || f2d_vs == vs) ? vs : UINT32_MAX - 1;
                                        continue;
                                    }
                                }
                            }
                            ok_c = false;
                        } else if (ci.op == Op::StoreImmSlot && ci.imm_u32 == rhs.imm_u32) {
                            if (only_c == -1 || only_c == ci.imm_int) {
                                only_c = ci.imm_int;
                            } else {
                                ok_c = false;
                            }
                        }
                    }
                }
                if (ok_c && only_c >= 0) {
                    bound = only_c;
                    if (f2d_vs < UINT32_MAX - 1 && cmp.op == Op::ICmpLt) {
                        f2d_guard_vs = f2d_vs;
                    }
                }
            }
            if (bound < 0 || bound > 8192) {
                continue;
            }
            // require a positive counter increment and no nested loops or general calls
            const uint32_t iv_slot = lhs.imm_u32;
            bool has_pos_inc = false;
            bool reads_const_arr = false;
            bool has_poly_leaf = false;
            bool body_ok = true;
            std::vector<uint8_t> vis(f.blocks.size(), 0);
            std::vector<BlockId> q;
            BlockId body_start = tm.target0;
            if (body_start >= 0 && static_cast<size_t>(body_start) < f.blocks.size() && body_start != hb.id) {
                q.push_back(body_start);
            }
            while (!q.empty() && body_ok) {
                BlockId cur = q.back();
                q.pop_back();
                if (cur == hb.id || cur < 0 || static_cast<size_t>(cur) >= f.blocks.size() || vis[cur]) {
                    continue;
                }
                vis[cur] = 1;
                const Block &cb = f.blocks[cur];
                for (ValueId vid : cb.insts) {
                    const Inst &ci = f.inst(vid);
                    if (ci.op == Op::Call || ci.op == Op::CallSpread) {
                        body_ok = false;
                        break;
                    }
                    if (ci.op == Op::CallMethod) {
                        auto lmit = leaf_methods_by_name.find(ci.imm_u32);
                        if (lmit != leaf_methods_by_name.end()) {
                            if (lmit->second.size() >= 2) {
                                has_poly_leaf = true;
                            }
                        } else if (ci.imm_u32 != methods.length_method_idx && ci.imm_u32 != methods.char_code_at_idx) {
                            body_ok = false;
                            break;
                        }
                    }
                    if (ci.op == Op::LoadIndex && !ci.operands.empty()) {
                        int uas = ua_slot_of(ci.operands[0]);
                        if (uas >= 0 && const_int_arr_global.count(static_cast<uint32_t>(uas))) {
                            reads_const_arr = true;
                        }
                        if (f.inst(ci.operands[0]).op == Op::LoadSlot && flat2d_view_map.count(f.inst(ci.operands[0]).imm_u32)) {
                            reads_const_arr = true;
                        }
                    }
                    if (ci.op == Op::StoreSlot && ci.imm_u32 == iv_slot && !ci.operands.empty()) {
                        const Inst &rhs_i = f.inst(ci.operands[0]);
                        if (rhs_i.op == Op::IAdd && rhs_i.operands.size() == 2) {
                            const Inst &a0 = f.inst(rhs_i.operands[0]);
                            const Inst &a1 = f.inst(rhs_i.operands[1]);
                            auto is_iv = [&](const Inst &x) {
                                if (x.op == Op::LoadSlot && x.imm_u32 == iv_slot) {
                                    return true;
                                }
                                if (x.op == Op::Dup && !x.operands.empty()) {
                                    const Inst &y = f.inst(x.operands[0]);
                                    return y.op == Op::LoadSlot && y.imm_u32 == iv_slot;
                                }
                                return false;
                            };
                            if ((is_iv(a0) && a1.op == Op::IConst && a1.imm_int > 0) || (is_iv(a1) && a0.op == Op::IConst && a0.imm_int > 0)) {
                                has_pos_inc = true;
                            }
                        }
                    }
                }
                for (BlockId succ : cb.succs) {
                    if (succ >= 0 && static_cast<size_t>(succ) < f.blocks.size()) {
                        if (succ != hb.id && succ <= cur) {
                            if (!(bound <= 128 && aot_short_loop[succ])) {
                                body_ok = false; // nested loop
                                break;
                            }
                        }
                        if (succ != hb.id && !vis[succ]) {
                            q.push_back(succ);
                        }
                    }
                }
            }
            if (body_ok && has_pos_inc) {
                aot_short_loop[hb.id] = true;
                if (bound <= 32 && reads_const_arr) {
                    aot_unroll_loop[hb.id] = 1;
                } else if (bound >= 32 && (bound % 4 == 0) && has_poly_leaf) {
                    aot_unroll_loop[hb.id] = 2;
                }
                if (f2d_guard_vs != UINT32_MAX) {
                    bool view_invariant = true;
                    bool iv_nonneg = true;
                    for (const Block &cb : f.blocks) {
                        const bool in_body = vis[cb.id] || cb.id == hb.id;
                        for (ValueId cvid : cb.insts) {
                            const Inst &ci = f.inst(cvid);
                            if (in_body && (ci.op == Op::StoreSlot || ci.op == Op::StoreImmSlot || ci.op == Op::CopySlot) && ci.imm_u32 == f2d_guard_vs) {
                                view_invariant = false;
                            }
                            if (!in_body && ci.imm_u32 == iv_slot) {
                                if (ci.op == Op::StoreImmSlot && ci.imm_int >= 0) {
                                    continue;
                                }
                                if (ci.op == Op::StoreSlot && ci.operands.size() == 1) {
                                    const Inst &sv = f.inst(ci.operands[0]);
                                    if (sv.op == Op::IConst && sv.imm_int >= 0) {
                                        continue;
                                    }
                                    if (sv.op == Op::Dup && !sv.operands.empty() && f.inst(sv.operands[0]).op == Op::IConst &&
                                        f.inst(sv.operands[0]).imm_int >= 0) {
                                        continue;
                                    }
                                    iv_nonneg = false;
                                } else if (ci.op == Op::StoreImmSlot || ci.op == Op::CopySlot || ci.op == Op::StoreNSlot || ci.op == Op::StoreBImmSlot ||
                                           ci.op == Op::StoreCSlot) {
                                    iv_nonneg = false;
                                }
                            }
                        }
                    }
                    if (view_invariant && iv_nonneg) {
                        for (BlockId bi = 0; bi < static_cast<BlockId>(f.blocks.size()); ++bi) {
                            if (!vis[bi]) {
                                continue;
                            }
                            for (ValueId lvid : f.blocks[bi].insts) {
                                const Inst &li = f.inst(lvid);
                                if (li.op == Op::LoadIndex && li.operands.size() == 2) {
                                    const Inst &obj = f.inst(li.operands[0]);
                                    const Inst &idx = f.inst(li.operands[1]);
                                    if (obj.op == Op::LoadSlot && obj.imm_u32 == f2d_guard_vs && idx.op == Op::LoadSlot && idx.imm_u32 == iv_slot) {
                                        flat2d_inbounds_loads.insert(lvid);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    prep.delegate_info = std::move(delegate_info);
    prep.gc_root_slot = std::move(gc_root_slot);
    prep.def_blk = std::move(def_blk);
    prep.clear_gc_roots_after = std::move(clear_gc_roots_after);
    prep.num_slots = num_slots;
    prep.slot_in_alloca = std::move(slot_in_alloca);
    prep.slot_wt_alloca = std::move(slot_wt_alloca);
    prep.slot_alloca_ty = std::move(slot_alloca_ty);
    prep.slot_unboxed_arr = std::move(slot_unboxed_arr);
    prep.slot_ua_is_boxed = std::move(slot_ua_is_boxed);
    prep.slot_ua_is_i32 = std::move(slot_ua_is_i32);
    prep.make_array_ua_slot = std::move(make_array_ua_slot);
    prep.const_int_arr_global = std::move(const_int_arr_global);
    prep.has_unboxed_arr = has_unboxed_arr;
    prep.flat2d_infos = std::move(flat2d_infos);
    prep.flat2d_adj_map = std::move(flat2d_adj_map);
    prep.flat2d_row_map = std::move(flat2d_row_map);
    prep.flat2d_view_map = std::move(flat2d_view_map);
    prep.flat2d_ma_adj = std::move(flat2d_ma_adj);
    prep.flat2d_ma_row = std::move(flat2d_ma_row);
    prep.flat2d_li_view = std::move(flat2d_li_view);
    prep.ua_filled_min_len = std::move(ua_filled_min_len);
    prep.slot_from_f2d_lt = std::move(slot_from_f2d_lt);
    prep.slot_stack_str = std::move(slot_stack_str);
    prep.slot_stack_split = std::move(slot_stack_split);
    prep.slot_str_slice = std::move(slot_str_slice);
    prep.strconcat_stack_slot = std::move(strconcat_stack_slot);
    prep.split_stack_slot = std::move(split_stack_slot);
    prep.loadidx_slice_slot = std::move(loadidx_slice_slot);
    prep.aot_short_loop = std::move(aot_short_loop);
    prep.aot_unroll_loop = std::move(aot_unroll_loop);
    prep.flat2d_inbounds_loads = std::move(flat2d_inbounds_loads);
    return prep;
}
} // namespace detail
} // namespace aot
} // namespace nari
#endif // !DISABLE_JIT
