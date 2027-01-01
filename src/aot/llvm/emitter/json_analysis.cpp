#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

#include <algorithm>
#include <cstdio>
#include <tuple>
#include <unordered_map>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::ir;

namespace nari {
namespace aot {
namespace detail {

JsonSpecInfo analyze_json_specialization(
    const Chunk &chunk, const FunctionMeta &fm, const Func &f, uint32_t orig_slots, uint64_t &obj_site_id, std::vector<std::string> &module_globals
) {
    JsonSpecInfo info;
    // find JSON.parse and JSON.stringify wrapper functions
    uint32_t json_stringify_fn_idx = UINT32_MAX;
    uint32_t json_parse_fn_idx = UINT32_MAX;
    for (uint32_t fi = 0; fi < chunk.functions.size(); ++fi) {
        const auto &cfm = chunk.functions[fi];
        if (cfm.capture_count != 0 || cfm.code.size() > 96) {
            continue;
        }
        if (cfm.param_count != 1 && cfm.param_count != 2) {
            continue;
        }
        // scan bytecode for the JSON wrapper builtins
        // allow wrapper opcodes and parameter check prelude
        size_t pc = 0;
        bool only_wrapper_ops = true;
        bool has_parse = false, has_stringify = false;
        int call_cnt = 0;
        while (pc < cfm.code.size()) {
            OpCode op = static_cast<OpCode>(cfm.code[pc]);
            size_t osz = nari::bytecode::opcode_operand_size(op);
            if (pc + 1 + osz > cfm.code.size()) {
                only_wrapper_ops = false;
                break;
            }
            if (op == OpCode::OP_LOAD_BUILTIN) {
                uint16_t bid = static_cast<uint16_t>((cfm.code[pc + 1] << 8) | cfm.code[pc + 2]);
                const char *bn = ScriptRuntime::internal_builtin_name(bid);
                if (bn && std::strcmp(bn, "__json_parse") == 0) {
                    has_parse = true;
                } else if (bn && std::strcmp(bn, "__json_stringify") == 0) {
                    has_stringify = true;
                } else {
                    only_wrapper_ops = false;
                    break;
                }
            } else if (op == OpCode::OP_CALL) {
                call_cnt++;
            } else if (op == OpCode::OP_RETURN) {
                break;
            } else if (op == OpCode::OP_LOAD_VAR || op == OpCode::OP_STORE_VAR || op == OpCode::OP_LOAD_NONE || op == OpCode::OP_POP || op == OpCode::OP_DUP ||
                       op == OpCode::OP_CHECK_TYPE || op == OpCode::OP_JUMP || op == OpCode::OP_JUMP_IF_NONE || op == OpCode::OP_NOT) {
                // allow wrapper and parameter check opcodes
            } else {
                only_wrapper_ops = false;
                break;
            }
            pc += 1 + osz;
        }
        if (only_wrapper_ops && call_cnt == 1) {
            if (has_parse && cfm.param_count == 1) {
                json_parse_fn_idx = fi;
            }
            if (has_stringify && cfm.param_count == 2) {
                json_stringify_fn_idx = fi;
            }
        }
    }
    // find stringify or parse calls followed by unwrap
    std::unordered_set<ValueId> fused_json_producer;
    std::unordered_map<ValueId, FusedJsonUnwrap> fused_json_unwrap;
    if (json_stringify_fn_idx != UINT32_MAX || json_parse_fn_idx != UINT32_MAX) {
        std::vector<uint32_t> v_use_cnt(f.insts.size(), 0);
        for (const Block &ub : f.blocks) {
            for (ValueId p : ub.phis) {
                for (ValueId op : f.inst(p).operands) {
                    if (op < v_use_cnt.size()) {
                        v_use_cnt[op]++;
                    }
                }
            }
            for (ValueId iv : ub.insts) {
                for (ValueId op : f.inst(iv).operands) {
                    if (op < v_use_cnt.size()) {
                        v_use_cnt[op]++;
                    }
                }
            }
            if (ub.terminator != InvalidValue) {
                for (ValueId op : f.inst(ub.terminator).operands) {
                    if (op < v_use_cnt.size()) {
                        v_use_cnt[op]++;
                    }
                }
            }
        }
        for (const Block &ub : f.blocks) {
            for (size_t ii = 0; ii + 1 < ub.insts.size(); ++ii) {
                ValueId v0 = ub.insts[ii];
                ValueId v1 = ub.insts[ii + 1];
                const Inst &i0 = f.inst(v0);
                const Inst &i1 = f.inst(v1);
                if (i0.op == Op::CallMethod && i1.op == Op::CallMethod && i0.imm_int == 1 && i0.operands.size() == 2 && i1.imm_int == 0 &&
                    i1.operands.size() == 1 && i1.operands[0] == v0 && v_use_cnt[v0] == 1 && i1.imm_u32 < chunk.strings.size() &&
                    chunk.strings[i1.imm_u32] == "unwrap" && i0.imm_u32 < chunk.strings.size()) {
                    const std::string &mname = chunk.strings[i0.imm_u32];
                    if (mname == "stringify" && json_stringify_fn_idx != UINT32_MAX) {
                        fused_json_producer.insert(v0);
                        fused_json_unwrap[v1] = {v0, true};
                    } else if (mname == "parse" && json_parse_fn_idx != UINT32_MAX) {
                        fused_json_producer.insert(v0);
                        fused_json_unwrap[v1] = {v0, false};
                    }
                }
            }
        }
    }

    std::unordered_map<ValueId, SpecJsonStringify> spec_json_stringify;
    std::unordered_set<ValueId> skipped_json_make_obj;
    std::unordered_set<ValueId> skipped_json_make_arr;
    std::unordered_set<ValueId> skipped_json_store_slot;
    // Transparent CheckType/Dup wrappers around specialized JSON values
    // (e.g. `let o: Tp = {...}`). Elide them on the fast path since they
    // alias the wrapped value.
    std::unordered_set<ValueId> skipped_json_transparent;
    if (!fused_json_unwrap.empty()) {
        auto is_clean_json_key = [](const std::string &s) -> bool {
            if (s.size() > 64) {
                return false;
            }
            for (unsigned char c : s) {
                if (c < 0x20 || c == '"' || c == '\\') {
                    return false;
                }
            }
            return true;
        };
        auto is_string_like_vid = [&](ValueId v) -> bool {
            const Inst &vi = f.inst(v);
            if (vi.op == Op::StrConcat) {
                return true;
            }
            if (vi.op == Op::LoadConst && vi.imm_u32 < fm.constants.size() && fm.constants[vi.imm_u32].type == Constant::Type::STRING) {
                return true;
            }
            return false;
        };
        std::vector<uint32_t> slot_writes_j(orig_slots, 0);
        std::vector<uint32_t> slot_reads_j(orig_slots, 0);
        std::vector<ValueId> slot_store_vid_j(orig_slots, InvalidValue);
        std::vector<ValueId> slot_val_vid_j(orig_slots, InvalidValue);
        std::vector<BlockId> slot_store_blk_j(orig_slots, InvalidBlock);
        for (const Block &jb : f.blocks) {
            for (ValueId jv : jb.insts) {
                const Inst &ji = f.inst(jv);
                if (ji.op == Op::LoadSlot && ji.imm_u32 < orig_slots) {
                    slot_reads_j[ji.imm_u32]++;
                } else if ((ji.op == Op::StoreSlot || ji.op == Op::StoreImmSlot || ji.op == Op::StoreBImmSlot || ji.op == Op::StoreNSlot ||
                            ji.op == Op::StoreCSlot || ji.op == Op::CopySlot || ji.op == Op::StrAppendSlot) &&
                           ji.imm_u32 < orig_slots) {
                    slot_writes_j[ji.imm_u32]++;
                    slot_store_vid_j[ji.imm_u32] = jv;
                    slot_val_vid_j[ji.imm_u32] = (ji.op == Op::StoreSlot && ji.operands.size() == 1) ? ji.operands[0] : InvalidValue;
                    slot_store_blk_j[ji.imm_u32] = jb.id;
                }
            }
        }
        std::vector<uint32_t> v_use_cnt_j(f.insts.size(), 0);
        for (const Block &jb : f.blocks) {
            for (ValueId p : jb.phis) {
                for (ValueId op : f.inst(p).operands) {
                    if (op >= 0 && op < (ValueId)v_use_cnt_j.size()) {
                        v_use_cnt_j[op]++;
                    }
                }
            }
            for (ValueId jv : jb.insts) {
                if (f.inst(jv).op == Op::Pop) {
                    continue;
                }
                for (ValueId op : f.inst(jv).operands) {
                    if (op >= 0 && op < (ValueId)v_use_cnt_j.size()) {
                        v_use_cnt_j[op]++;
                    }
                }
            }
            if (jb.terminator != InvalidValue) {
                for (ValueId op : f.inst(jb.terminator).operands) {
                    if (op >= 0 && op < (ValueId)v_use_cnt_j.size()) {
                        v_use_cnt_j[op]++;
                    }
                }
            }
        }
        std::vector<BlockId> vid_block(f.insts.size(), InvalidBlock);
        for (const Block &jb : f.blocks) {
            for (ValueId jv : jb.insts) {
                if (jv >= 0 && jv < (ValueId)vid_block.size()) {
                    vid_block[jv] = jb.id;
                }
            }
        }
        for (const auto &kv : fused_json_unwrap) {
            if (!kv.second.is_stringify) {
                continue;
            }
            const ValueId unwrap_vid = kv.first;
            const Inst &pin = f.inst(kv.second.prod_vid);
            const BlockId use_blk = vid_block[unwrap_vid];
            const ValueId arg_vid = pin.operands[1];
            ValueId mk_vid = InvalidValue;
            ValueId store_vid = InvalidValue;
            std::vector<ValueId> obj_wrappers;
            if (f.inst(arg_vid).op == Op::MakeObject && v_use_cnt_j[arg_vid] == 1 && vid_block[arg_vid] == use_blk) {
                mk_vid = arg_vid;
            } else if (f.inst(arg_vid).op == Op::LoadSlot && f.inst(arg_vid).imm_u32 < orig_slots) {
                const uint32_t s = f.inst(arg_vid).imm_u32;
                const bool is_cap = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                if (!is_cap && slot_writes_j[s] == 1 && slot_reads_j[s] == 1 && slot_store_blk_j[s] == use_blk) {
                    ValueId cand = slot_val_vid_j[s];
                    std::vector<ValueId> wrappers;
                    bool chain_ok = true;
                    for (int d = 0; cand != InvalidValue && d < 8; ++d) {
                        const Inst &ci = f.inst(cand);
                        if ((ci.op == Op::CheckType || ci.op == Op::Dup) && ci.operands.size() == 1) {
                            if (v_use_cnt_j[cand] != 1 || vid_block[cand] != use_blk) {
                                chain_ok = false;
                                break;
                            }
                            wrappers.push_back(cand);
                            cand = ci.operands[0];
                        } else {
                            break;
                        }
                    }
                    if (chain_ok && cand != InvalidValue && f.inst(cand).op == Op::MakeObject && v_use_cnt_j[cand] == 1 && vid_block[cand] == use_blk) {
                        mk_vid = cand;
                        store_vid = slot_store_vid_j[s];
                        obj_wrappers = std::move(wrappers);
                    }
                }
            }
            if (mk_vid == InvalidValue) {
                continue;
            }
            const Inst &mk = f.inst(mk_vid);
            const uint32_t n_pairs = mk.imm_u32;
            if (n_pairs < 1 || n_pairs > 12 || mk.operands.size() != n_pairs * 2) {
                continue;
            }
            SpecJsonStringify spec;
            spec.mk_vid = mk_vid;
            std::unordered_set<std::string> seen_keys;
            std::vector<ValueId> local_skipped_arrs;
            bool ok = true;
            for (uint32_t p = 0; p < n_pairs; ++p) {
                const Inst &kin = f.inst(mk.operands[p * 2]);
                if (kin.op != Op::LoadConst || kin.imm_u32 >= fm.constants.size() || fm.constants[kin.imm_u32].type != Constant::Type::STRING) {
                    ok = false;
                    break;
                }
                const uint32_t sidx = fm.constants[kin.imm_u32].string_idx;
                if (sidx >= chunk.strings.size()) {
                    ok = false;
                    break;
                }
                const std::string &kstr = chunk.strings[sidx];
                if (!is_clean_json_key(kstr) || !seen_keys.insert(kstr).second) {
                    ok = false;
                    break;
                }
                const ValueId fvid = mk.operands[p * 2 + 1];
                const Inst &fin = f.inst(fvid);
                SpecJsonField sf;
                sf.key = kstr;
                sf.val = fvid;
                if (fin.type == Ty::Int48) {
                    sf.kind = SpecJsonField::Int;
                } else if (fin.type == Ty::Bool) {
                    sf.kind = SpecJsonField::Bool;
                } else if (is_string_like_vid(fvid)) {
                    sf.kind = SpecJsonField::Str;
                } else if (fin.op == Op::MakeArray && fin.imm_u32 <= 16 && fin.operands.size() == fin.imm_u32 && v_use_cnt_j[fvid] == 1 &&
                           vid_block[fvid] == use_blk) {
                    bool all_int = true;
                    for (ValueId ev : fin.operands) {
                        if (f.inst(ev).type != Ty::Int48) {
                            all_int = false;
                            break;
                        }
                    }
                    if (!all_int) {
                        ok = false;
                        break;
                    }
                    sf.kind = SpecJsonField::IntArray;
                    sf.arr_elems = fin.operands;
                    local_skipped_arrs.push_back(fvid);
                } else {
                    ok = false;
                    break;
                }
                spec.fields.push_back(std::move(sf));
            }
            if (!ok) {
                continue;
            }
            spec_json_stringify[unwrap_vid] = std::move(spec);
            skipped_json_make_obj.insert(mk_vid);
            for (ValueId ov : obj_wrappers) {
                skipped_json_transparent.insert(ov);
            }
            if (store_vid != InvalidValue) {
                skipped_json_store_slot.insert(store_vid);
            }
            for (ValueId av : local_skipped_arrs) {
                skipped_json_make_arr.insert(av);
            }
        }
    }

    std::unordered_map<ValueId, ScalarJsonParse> spec_json_parse;
    std::unordered_map<ValueId, std::pair<uint32_t, ScalarJsonFieldInfo>> scalar_json_prop_read;
    std::unordered_set<ValueId> scalar_json_arr_prop_skip;
    std::unordered_map<ValueId, std::tuple<uint32_t, uint16_t, ValueId>> scalar_json_arr_idx_read; // LoadIndex -> (p_slot, off, arr_prop_vid)
    if (!spec_json_stringify.empty()) {
        // map string result slots
        std::unordered_map<uint32_t, ValueId> str_slot_to_spec;
        std::vector<uint32_t> s_writes(orig_slots, 0);
        std::vector<ValueId> s_write_val(orig_slots, InvalidValue);
        for (const Block &jb : f.blocks) {
            for (ValueId jv : jb.insts) {
                const Inst &ji = f.inst(jv);
                if ((ji.op == Op::StoreSlot || ji.op == Op::StoreImmSlot || ji.op == Op::StoreBImmSlot || ji.op == Op::StoreNSlot || ji.op == Op::StoreCSlot ||
                     ji.op == Op::CopySlot || ji.op == Op::StrAppendSlot) &&
                    ji.imm_u32 < orig_slots) {
                    s_writes[ji.imm_u32]++;
                    s_write_val[ji.imm_u32] = (ji.op == Op::StoreSlot && ji.operands.size() == 1) ? ji.operands[0] : InvalidValue;
                }
            }
        }
        std::vector<BlockId> v_blk(f.insts.size(), InvalidBlock);
        for (const Block &jb : f.blocks) {
            for (ValueId jv : jb.insts) {
                if (jv >= 0 && jv < (ValueId)v_blk.size()) {
                    v_blk[jv] = jb.id;
                }
            }
        }
        // Build user lists for each ValueId (ignoring Pop).
        std::vector<std::vector<ValueId>> v_users(f.insts.size());
        for (const Block &jb : f.blocks) {
            for (ValueId p : jb.phis) {
                for (ValueId op : f.inst(p).operands) {
                    if (op >= 0 && op < (ValueId)v_users.size()) {
                        v_users[op].push_back(p);
                    }
                }
            }
            for (ValueId jv : jb.insts) {
                if (f.inst(jv).op == Op::Pop) {
                    continue;
                }
                for (ValueId op : f.inst(jv).operands) {
                    if (op >= 0 && op < (ValueId)v_users.size()) {
                        v_users[op].push_back(jv);
                    }
                }
            }
            if (jb.terminator != InvalidValue) {
                for (ValueId op : f.inst(jb.terminator).operands) {
                    if (op >= 0 && op < (ValueId)v_users.size()) {
                        v_users[op].push_back(jb.terminator);
                    }
                }
            }
        }
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (s_writes[s] != 1 || s_write_val[s] == InvalidValue) {
                continue;
            }
            ValueId stored = s_write_val[s];
            bool chain_ok = true;
            for (int d = 0; stored != InvalidValue && d < 8; ++d) {
                const Inst &si = f.inst(stored);
                if ((si.op == Op::CheckType || si.op == Op::Dup) && si.operands.size() == 1) {
                    if (v_users[stored].size() != 1) {
                        chain_ok = false;
                        break;
                    }
                    stored = si.operands[0];
                } else {
                    break;
                }
            }
            if (chain_ok && stored != InvalidValue && spec_json_stringify.count(stored)) {
                // Keep the wrapper emitted for runtime-checked slow paths.
                // Trace through it only to find the producing schema.
                str_slot_to_spec[s] = stored;
            }
        }
        for (const auto &kv : fused_json_unwrap) {
            if (kv.second.is_stringify) {
                continue;
            }
            const ValueId unwrap_vid = kv.first;
            const Inst &pin = f.inst(kv.second.prod_vid);
            const ValueId sarg = pin.operands[1];
            if (f.inst(sarg).op != Op::LoadSlot) {
                continue;
            }
            const uint32_t s_slot = f.inst(sarg).imm_u32;
            auto sit = str_slot_to_spec.find(s_slot);
            if (sit == str_slot_to_spec.end()) {
                continue;
            }
            const SpecJsonStringify &sspec = spec_json_stringify[sit->second];
            // find the single write local slot receiving the unwrapped value
            uint32_t p_slot = UINT32_MAX;
            std::vector<ValueId> p_wrappers;
            {
                ValueId cur = unwrap_vid;
                std::vector<ValueId> wrappers;
                for (int d = 0; cur != InvalidValue && d < 8; ++d) {
                    if (v_users[cur].size() != 1) {
                        break;
                    }
                    const ValueId u = v_users[cur][0];
                    const Inst &ui = f.inst(u);
                    if ((ui.op == Op::CheckType || ui.op == Op::Dup) && ui.operands.size() == 1 && ui.operands[0] == cur && v_blk[u] == v_blk[unwrap_vid]) {
                        wrappers.push_back(u);
                        cur = u;
                        continue;
                    }
                    if (ui.op == Op::StoreSlot && ui.operands.size() == 1 && ui.operands[0] == cur && ui.imm_u32 < orig_slots && s_writes[ui.imm_u32] == 1 &&
                        !(ui.imm_u32 < f.captured_local_slots.size() && f.captured_local_slots[ui.imm_u32] != 0) && v_blk[u] == v_blk[unwrap_vid]) {
                        p_slot = ui.imm_u32;
                        p_wrappers = std::move(wrappers);
                    }
                    break;
                }
            }
            if (p_slot == UINT32_MAX) {
                continue;
            }
            // build expected schema
            ScalarJsonParse ps;
            ps.p_slot = p_slot;
            uint16_t out_off = 0;
            for (const auto &sf : sspec.fields) {
                ScalarJsonFieldInfo fi;
                fi.out_offset = out_off;
                if (sf.kind == SpecJsonField::Int) {
                    fi.kind = 0;
                    out_off += 1;
                } else if (sf.kind == SpecJsonField::Bool) {
                    fi.kind = 1;
                    out_off += 1;
                } else if (sf.kind == SpecJsonField::Str) {
                    fi.kind = 2;
                } else {
                    fi.kind = 3;
                    fi.arr_len = static_cast<uint8_t>(sf.arr_elems.size());
                    out_off += fi.arr_len;
                }
                ps.field_map[sf.key] = fi;
            }
            // Verify every use of p_slot is a non-escaping LoadProperty on a known scalar/int-array field.
            bool ok = true;
            std::vector<std::pair<ValueId, ScalarJsonFieldInfo>> prop_reads;
            std::vector<ValueId> arr_props;
            std::vector<std::tuple<ValueId, uint16_t, ValueId>> arr_idx_reads;
            for (const Block &jb : f.blocks) {
                for (ValueId jv : jb.insts) {
                    const Inst &ji = f.inst(jv);
                    if (ji.op != Op::LoadSlot || ji.imm_u32 != p_slot) {
                        continue;
                    }
                    if (v_users[jv].empty()) {
                        continue;
                    }
                    for (ValueId u : v_users[jv]) {
                        const Inst &ui = f.inst(u);
                        if (ui.op != Op::LoadProperty || ui.operands.size() != 1 || ui.operands[0] != jv || ui.imm_u32 >= chunk.strings.size()) {
                            ok = false;
                            break;
                        }
                        const std::string &pname = chunk.strings[ui.imm_u32];
                        auto fit = ps.field_map.find(pname);
                        if (fit == ps.field_map.end()) {
                            ok = false;
                            break;
                        }
                        const ScalarJsonFieldInfo &fi = fit->second;
                        if (fi.kind == 2) {
                            ok = false;
                            break;
                        } // string field read not scalarized
                        if (fi.kind == 0 || fi.kind == 1) {
                            prop_reads.push_back({u, fi});
                        } else {
                            // int array reads must use constant indices within bounds
                            for (ValueId au : v_users[u]) {
                                const Inst &ai = f.inst(au);
                                if (ai.op != Op::LoadIndex || ai.operands.size() != 2 || ai.operands[0] != u || f.inst(ai.operands[1]).op != Op::IConst) {
                                    ok = false;
                                    break;
                                }
                                const int64_t idx = f.inst(ai.operands[1]).imm_int;
                                if (idx < 0 || idx >= fi.arr_len) {
                                    ok = false;
                                    break;
                                }
                                arr_idx_reads.push_back({au, static_cast<uint16_t>(fi.out_offset + idx), u});
                            }
                            if (!ok) {
                                break;
                            }
                            arr_props.push_back(u);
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
            // emit the parse site descriptor
            uint64_t site_id = obj_site_id++;
            std::string tbl_name = "@aot_jpd_" + std::to_string(site_id);
            std::string tbl = tbl_name + " = internal constant [" + std::to_string(sspec.fields.size()) + " x { ptr, i32, i8, i8, i16 }] [\n";
            for (size_t fi_i = 0; fi_i < sspec.fields.size(); ++fi_i) {
                const auto &sf = sspec.fields[fi_i];
                std::string pfx = (fi_i == 0 ? "{\"" : ",\"") + sf.key + "\":";
                std::string sname = "@aot_jps_" + std::to_string(site_id) + "_" + std::to_string(fi_i);
                std::string escaped;
                for (unsigned char c : pfx) {
                    if (c == '"' || c == '\\') {
                        char hex[4];
                        snprintf(hex, sizeof(hex), "\\%02X", c);
                        escaped += hex;
                    } else {
                        escaped += static_cast<char>(c);
                    }
                }
                module_globals.push_back(sname + " = private unnamed_addr constant [" + std::to_string(pfx.size()) + " x i8] c\"" + escaped + "\", align 1");
                const auto &info = ps.field_map[sf.key];
                tbl += "  { ptr, i32, i8, i8, i16 } { ptr " + sname + ", i32 " + std::to_string(pfx.size()) + ", i8 " + std::to_string(info.kind) + ", i8 " +
                       std::to_string(info.arr_len) + ", i16 " + std::to_string(info.out_offset) + (fi_i + 1 < sspec.fields.size() ? " },\n" : " }\n");
            }
            tbl += "], align 8";
            module_globals.push_back(tbl);
            ps.desc_global = tbl_name;
            ps.n_fields = static_cast<uint32_t>(sspec.fields.size());
            spec_json_parse[unwrap_vid] = std::move(ps);
            for (ValueId pw : p_wrappers) {
                skipped_json_transparent.insert(pw);
            }
            for (const auto &pr : prop_reads) {
                scalar_json_prop_read[pr.first] = {p_slot, pr.second};
            }
            for (ValueId ap : arr_props) {
                scalar_json_arr_prop_skip.insert(ap);
            }
            for (const auto &ar : arr_idx_reads) {
                scalar_json_arr_idx_read[std::get<0>(ar)] = {p_slot, std::get<1>(ar), std::get<2>(ar)};
            }
        }
    }

    info.json_stringify_fn_idx = json_stringify_fn_idx;
    info.json_parse_fn_idx = json_parse_fn_idx;
    info.fused_json_producer = std::move(fused_json_producer);
    info.fused_json_unwrap = std::move(fused_json_unwrap);
    info.spec_json_stringify = std::move(spec_json_stringify);
    info.skipped_json_make_obj = std::move(skipped_json_make_obj);
    info.skipped_json_make_arr = std::move(skipped_json_make_arr);
    info.skipped_json_store_slot = std::move(skipped_json_store_slot);
    info.skipped_json_transparent = std::move(skipped_json_transparent);
    info.spec_json_parse = std::move(spec_json_parse);
    info.scalar_json_prop_read = std::move(scalar_json_prop_read);
    info.scalar_json_arr_prop_skip = std::move(scalar_json_arr_prop_skip);
    info.scalar_json_arr_idx_read = std::move(scalar_json_arr_idx_read);
    return info;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
