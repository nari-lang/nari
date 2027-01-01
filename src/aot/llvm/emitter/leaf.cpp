#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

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

using namespace detail;

bool LlvmModuleEmitter::emit_leaf_method(
    const Chunk &chunk,
    uint32_t func_idx,
    const ClassLayout &layout,
    const GlobalIntMap &global_const_ints,
    const std::string &symbol,
    uint32_t *out_aos_num_fields,
    uint64_t *out_aos_fast_max
) {
    if (func_idx >= chunk.functions.size()) {
        return false;
    }
    const FunctionMeta &fm = chunk.functions[func_idx];
    if (fm.param_count != 0 || fm.capture_count != 0 || fm.rest_param_index >= 0) {
        return false;
    }

    Func f;
    if (!ir::build(chunk, func_idx, f)) {
        return false;
    }
    ir::remove_unreachable_blocks(f);
    if (f.blocks.size() != 1 || f.entry == InvalidBlock) {
        return false;
    }
    const Block &b = f.blocks[f.entry];
    if (!b.phis.empty() || b.terminator == InvalidValue) {
        return false;
    }
    if (f.inst(b.terminator).op != Op::Return) {
        return false;
    }

    // validate a pure leaf field or Int48 body
    auto field_slot_of = [&](uint32_t name_idx) -> int32_t {
        if (name_idx >= chunk.strings.size()) {
            return -1;
        }
        auto it = layout.index.find(chunk.strings[name_idx]);
        return it != layout.index.end() ? static_cast<int32_t>(it->second) : -1;
    };
    // check for the small non-negative fast path
    bool fast_small_nonneg = true;
    bool has_var_mul = false;
    bool has_const_mod = false;
    int64_t max_const_mul = 1;
    std::vector<int32_t> read_field_slots;
    std::unordered_set<int32_t> read_field_seen;
    for (ValueId vid : b.insts) {
        const Inst &in = f.inst(vid);
        switch (in.op) {
            case Op::LoadThis:
            case Op::NConst:
            case Op::Pop:
            case Op::Dup:
                break;
            case Op::CheckType: {
                if (in.operands.size() != 1 || in.imm_u32 >= chunk.strings.size()) {
                    return false;
                }
                const std::string &tn = chunk.strings[in.imm_u32];
                // leaf method values satisfy int, float, number, any and unknown checks
                if (tn != "int" && tn != "float" && tn != "number" && tn != "any" && tn != "unknown") {
                    return false;
                }
                break;
            }
            case Op::IConst:
                if (in.imm_int < 0 || in.imm_int > 0x7FFFFFFFLL) {
                    fast_small_nonneg = false;
                }
                break;
            case Op::LoadGlobal: {
                auto git = global_const_ints.find(in.imm_u32);
                if (git == global_const_ints.end()) {
                    return false;
                }
                if (git->second < 0 || git->second > 0x7FFFFFFFLL) {
                    fast_small_nonneg = false;
                }
                break;
            }
            case Op::LoadProperty: {
                if (in.operands.size() != 1 || f.inst(in.operands[0]).op != Op::LoadThis) {
                    return false;
                }
                int32_t fs = field_slot_of(in.imm_u32);
                if (fs < 0) {
                    return false;
                }
                if (read_field_seen.insert(fs).second) {
                    read_field_slots.push_back(fs);
                }
                break;
            }
            case Op::StoreProperty:
                if (in.operands.size() != 2 || f.inst(in.operands[0]).op != Op::LoadThis || field_slot_of(in.imm_u32) < 0) {
                    return false;
                }
                break;
            case Op::DynAdd:
            case Op::IAdd:
                if (in.operands.size() != 2) {
                    return false;
                }
                break;
            case Op::DynSub:
            case Op::ISub:
                if (in.operands.size() != 2) {
                    return false;
                }
                fast_small_nonneg = false;
                break;
            case Op::DynMul:
            case Op::IMul: {
                if (in.operands.size() != 2) {
                    return false;
                }
                const Inst &la = f.inst(in.operands[0]);
                const Inst &lb = f.inst(in.operands[1]);
                if (la.op != Op::IConst && lb.op != Op::IConst) {
                    has_var_mul = true;
                } else {
                    int64_t mc = (la.op == Op::IConst) ? la.imm_int : lb.imm_int;
                    if (mc > max_const_mul) {
                        max_const_mul = mc;
                    }
                }
                if (la.op == Op::DynMul || la.op == Op::IMul || lb.op == Op::DynMul || lb.op == Op::IMul) {
                    fast_small_nonneg = false;
                }
                break;
            }
            case Op::DynMod:
            case Op::IMod: {
                if (in.operands.size() != 2) {
                    return false;
                }
                const Inst &rb = f.inst(in.operands[1]);
                int64_t mod_c = 0;
                if (rb.op == Op::IConst) {
                    mod_c = rb.imm_int;
                } else if (rb.op == Op::LoadGlobal && global_const_ints.count(rb.imm_u32)) {
                    mod_c = global_const_ints.at(rb.imm_u32);
                }
                if (mod_c > 0 && mod_c <= 0x7FFFFFFFLL) {
                    has_const_mod = true;
                } else {
                    fast_small_nonneg = false;
                }
                break;
            }
            default:
                return false;
        }
    }
    if (read_field_slots.size() > 6) {
        fast_small_nonneg = false;
    }
    const uint64_t leaf_fast_max = (has_var_mul && has_const_mod) ? 0x00007FFFULL : 0x007FFFFFULL;
    const bool leaf_fits_u32 = (leaf_fast_max <= 0x7FFFULL) || (!has_var_mul && max_const_mul <= 128);

    // emit the leaf method helper
    // return boxed value on success or -1 to use the slow fallback
    line("define internal i64 @" + symbol + "(ptr %vm, ptr %inst) alwaysinline {");
    line("entry:");
    std::string fbase = tmp("fb");
    if (layout.names.size() <= ClassInstance::kInlineFieldCap) {
        line("  " + fbase + " = getelementptr inbounds i8, ptr %inst, i64 " + std::to_string(ClassInstanceInlineFieldsOff));
    } else {
        std::string fsp = tmp("fsp");
        line("  " + fsp + " = getelementptr inbounds i8, ptr %inst, i64 " + std::to_string(ClassInstanceFieldsStartOff));
        line("  " + fbase + " = load ptr, ptr " + fsp + ", !tbaa !5");
    }

    std::unordered_map<int32_t, std::string> preloaded_field;
    if (fast_small_nonneg) {
        // unbox read fields and validate them with one range check
        // Since leaf_fast_max is (2^k - 1), (u0 | u1 | ...) <= leaf_fast_max iff every ui in [0, leaf_fast_max].
        std::string combined;
        for (int32_t fs : read_field_slots) {
            std::string ep = tmp("fp"), raw = tmp("fv"), u = tmp("fu");
            line("  " + ep + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fs));
            line("  " + raw + " = load i64, ptr " + ep + ", !tbaa !6");
            line("  " + u + " = sub i64 " + raw + ", " + std::to_string(nb.int_tag));
            preloaded_field[fs] = u;
            if (combined.empty()) {
                combined = u;
            } else {
                std::string nxt = tmp("for");
                line("  " + nxt + " = or i64 " + combined + ", " + u);
                combined = nxt;
            }
        }
        if (!combined.empty()) {
            std::string ok = tmp("fok");
            std::string l_ok = "fok_" + std::to_string(tmp_id_++);
            line("  " + ok + " = icmp ule i64 " + combined + ", " + std::to_string(leaf_fast_max));
            line("  br i1 " + ok + ", label %" + l_ok + ", label %deopt, !prof !7");
            line(l_ok + ":");
        }
    }

    std::vector<std::string> vname(f.insts.size());
    std::vector<bool> is_raw_i64(f.insts.size(), false);

    auto get_i64 = [&](ValueId v) -> std::string {
        if (is_raw_i64[v]) {
            return vname[v];
        }
        return "0";
    };

    for (ValueId vid : b.insts) {
        const Inst &in = f.inst(vid);
        switch (in.op) {
            case Op::LoadThis:
            case Op::Pop:
                break;
            case Op::IConst:
                vname[vid] = std::to_string(in.imm_int);
                is_raw_i64[vid] = true;
                break;
            case Op::NConst:
                vname[vid] = std::to_string(nb.none_tag);
                break;
            case Op::Dup:
            case Op::CheckType:
                vname[vid] = vname[in.operands[0]];
                is_raw_i64[vid] = is_raw_i64[in.operands[0]];
                break;
            case Op::LoadGlobal:
                vname[vid] = std::to_string(global_const_ints.at(in.imm_u32));
                is_raw_i64[vid] = true;
                break;
            case Op::LoadProperty: {
                int32_t fidx = field_slot_of(in.imm_u32);
                if (fast_small_nonneg) {
                    auto pit = preloaded_field.find(fidx);
                    if (pit != preloaded_field.end()) {
                        vname[vid] = pit->second;
                        is_raw_i64[vid] = true;
                        break;
                    }
                }
                std::string ep = tmp("fp"), raw = tmp("fv"), ii = tmp("fi"), uv = tmp("fu");
                std::string l_ok = "fok_" + std::to_string(tmp_id_++);
                line("  " + ep + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fidx));
                line("  " + raw + " = load i64, ptr " + ep + ", !tbaa !6");
                line("  " + ii + " = call i1 @nb_is_int(i64 " + raw + ")");
                line("  br i1 " + ii + ", label %" + l_ok + ", label %deopt");
                line(l_ok + ":");
                line("  " + uv + " = call i64 @nb_unbox_int(i64 " + raw + ")");
                vname[vid] = uv;
                is_raw_i64[vid] = true;
                break;
            }
            case Op::StoreProperty: {
                int32_t fidx = field_slot_of(in.imm_u32);
                std::string ep = tmp("fp"), bx = tmp("fbx");
                std::string val = is_raw_i64[in.operands[1]] ? get_i64(in.operands[1]) : "";
                if (!val.empty()) {
                    if (fast_small_nonneg) {
                        line("  " + bx + " = or i64 " + val + ", " + std::to_string(nb.int_tag));
                        preloaded_field[fidx] = val;
                    } else {
                        line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
                    }
                } else {
                    bx = vname[in.operands[1]];
                    preloaded_field.erase(fidx);
                }
                line("  " + ep + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fidx));
                line("  store i64 " + bx + ", ptr " + ep + ", !tbaa !6");
                vname[vid] = val.empty() ? bx : val;
                is_raw_i64[vid] = !val.empty();
                break;
            }
            case Op::DynAdd:
            case Op::IAdd:
            case Op::DynSub:
            case Op::ISub:
            case Op::DynMul:
            case Op::IMul: {
                std::string a = get_i64(in.operands[0]);
                std::string b_op = get_i64(in.operands[1]);
                std::string rv = tmp("lr");
                if (fast_small_nonneg) {
                    const char *opn = (in.op == Op::DynMul || in.op == Op::IMul) ? "mul nuw nsw" : "add nuw nsw";
                    line("  " + rv + " = " + std::string(opn) + " i64 " + a + ", " + b_op);
                    vname[vid] = rv;
                    is_raw_i64[vid] = true;
                    break;
                }
                std::string ovf;
                if (in.op == Op::DynMul || in.op == Op::IMul) {
                    std::string pr = tmp("lpr"), ov64 = tmp("lov64"), sh = tmp("lsh"), as = tmp("las"), ov48 = tmp("lov48");
                    line("  " + pr + " = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 " + a + ", i64 " + b_op + ")");
                    line("  " + rv + " = extractvalue { i64, i1 } " + pr + ", 0");
                    line("  " + ov64 + " = extractvalue { i64, i1 } " + pr + ", 1");
                    line("  " + sh + " = shl i64 " + rv + ", 16");
                    line("  " + as + " = ashr i64 " + sh + ", 16");
                    line("  " + ov48 + " = icmp ne i64 " + as + ", " + rv);
                    ovf = tmp("lov");
                    line("  " + ovf + " = or i1 " + ov64 + ", " + ov48);
                } else {
                    const char *opn = (in.op == Op::DynAdd || in.op == Op::IAdd) ? "add" : "sub";
                    line("  " + rv + " = " + std::string(opn) + " i64 " + a + ", " + b_op);
                    std::string sh = tmp("lsh"), as = tmp("las");
                    line("  " + sh + " = shl i64 " + rv + ", 16");
                    line("  " + as + " = ashr i64 " + sh + ", 16");
                    ovf = tmp("lov");
                    line("  " + ovf + " = icmp ne i64 " + as + ", " + rv);
                }
                std::string l_ok = "lok_" + std::to_string(tmp_id_++);
                line("  br i1 " + ovf + ", label %deopt, label %" + l_ok);
                line(l_ok + ":");
                vname[vid] = rv;
                is_raw_i64[vid] = true;
                break;
            }
            case Op::DynMod:
            case Op::IMod: {
                std::string a = get_i64(in.operands[0]);
                std::string b_op = get_i64(in.operands[1]);
                if (fast_small_nonneg) {
                    // use 32-bit urem when values fit in u32
                    if (leaf_fits_u32) {
                        std::string a32 = tmp("la32"), b32 = tmp("lb32"), r32 = tmp("lr32"), r64 = tmp("lm");
                        line("  " + a32 + " = trunc i64 " + a + " to i32");
                        line("  " + b32 + " = trunc i64 " + b_op + " to i32");
                        line("  " + r32 + " = urem i32 " + a32 + ", " + b32);
                        line("  " + r64 + " = zext i32 " + r32 + " to i64");
                        vname[vid] = r64;
                    } else {
                        std::string r64 = tmp("lm");
                        line("  " + r64 + " = urem i64 " + a + ", " + b_op);
                        vname[vid] = r64;
                    }
                    is_raw_i64[vid] = true;
                    break;
                }
                std::string z = tmp("lz"), r = tmp("lm");
                std::string l_ok = "lmok_" + std::to_string(tmp_id_++);
                line("  " + z + " = icmp eq i64 " + b_op + ", 0");
                line("  br i1 " + z + ", label %deopt, label %" + l_ok);
                line(l_ok + ":");
                line("  " + r + " = srem i64 " + a + ", " + b_op);
                vname[vid] = r;
                is_raw_i64[vid] = true;
                break;
            }
            default:
                break;
        }
    }
    const Inst &ret = f.inst(b.terminator);
    if (ret.operands.empty() || ret.operands[0] == InvalidValue) {
        line("  ret i64 " + std::to_string(nb.none_tag));
    } else if (is_raw_i64[ret.operands[0]]) {
        std::string bx = tmp("rbx");
        line("  " + bx + " = call i64 @nb_box_int(i64 " + vname[ret.operands[0]] + ")");
        line("  ret i64 " + bx);
    } else {
        line("  ret i64 " + vname[ret.operands[0]]);
    }
    line("deopt:");
    line("  ret i64 -1");
    line("}\n");

    // emit a pure i32 AoS leaf variant when all fields fit in u32
    bool self_contained_u32 = fast_small_nonneg && leaf_fits_u32 && layout.names.size() <= 6 && !read_field_slots.empty();
    if (self_contained_u32) {
        const Inst &ret_check = f.inst(b.terminator);
        if (!ret_check.operands.empty() && ret_check.operands[0] != InvalidValue && f.inst(ret_check.operands[0]).op != Op::NConst) {
            self_contained_u32 = false;
        }
    }
    if (self_contained_u32) {
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            if (in.op == Op::StoreProperty) {
                ValueId rvid = in.operands[1];
                while (rvid != InvalidValue && (f.inst(rvid).op == Op::Dup || f.inst(rvid).op == Op::CheckType) && !f.inst(rvid).operands.empty()) {
                    rvid = f.inst(rvid).operands[0];
                }
                const Inst &rv = f.inst(rvid);
                if (rv.op == Op::IConst && rv.imm_int >= 0 && static_cast<uint64_t>(rv.imm_int) <= leaf_fast_max) {
                    continue;
                }
                if ((rv.op == Op::IMod || rv.op == Op::DynMod) && rv.operands.size() == 2) {
                    ValueId mvid = rv.operands[1];
                    while (mvid != InvalidValue && (f.inst(mvid).op == Op::Dup || f.inst(mvid).op == Op::CheckType) && !f.inst(mvid).operands.empty()) {
                        mvid = f.inst(mvid).operands[0];
                    }
                    const Inst &mi = f.inst(mvid);
                    int64_t mc = 0;
                    if (mi.op == Op::IConst) {
                        mc = mi.imm_int;
                    } else if (mi.op == Op::LoadGlobal && global_const_ints.count(mi.imm_u32)) {
                        mc = global_const_ints.at(mi.imm_u32);
                    }
                    if (mc > 0 && static_cast<uint64_t>(mc) <= leaf_fast_max) {
                        continue;
                    }
                }
                self_contained_u32 = false;
                break;
            }
        }
    }
    if (self_contained_u32) {
        if (out_aos_num_fields) {
            *out_aos_num_fields = static_cast<uint32_t>(layout.names.size());
        }
        if (out_aos_fast_max) {
            *out_aos_fast_max = leaf_fast_max;
        }
        line("@" + symbol + "_lay = internal global ptr null, align 8\n");
        line("define internal void @" + symbol + "_aos(ptr nocapture %f) alwaysinline {");
        line("entry:");
        std::unordered_map<int32_t, std::string> af;
        for (int32_t fs : read_field_slots) {
            std::string ep = tmp("afp"), v = tmp("afv");
            line("  " + ep + " = getelementptr inbounds i32, ptr %f, i64 " + std::to_string(fs));
            line("  " + v + " = load i32, ptr " + ep);
            af[fs] = v;
        }
        std::vector<std::string> av(f.insts.size());
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            switch (in.op) {
                case Op::LoadThis:
                case Op::Pop:
                case Op::NConst:
                    break;
                case Op::IConst:
                    av[vid] = std::to_string(static_cast<uint32_t>(in.imm_int));
                    break;
                case Op::LoadGlobal:
                    av[vid] = std::to_string(static_cast<uint32_t>(global_const_ints.at(in.imm_u32)));
                    break;
                case Op::Dup:
                case Op::CheckType:
                    av[vid] = av[in.operands[0]];
                    break;
                case Op::LoadProperty:
                    av[vid] = af[field_slot_of(in.imm_u32)];
                    break;
                case Op::StoreProperty: {
                    int32_t fs = field_slot_of(in.imm_u32);
                    std::string ep = tmp("afsp");
                    line("  " + ep + " = getelementptr inbounds i32, ptr %f, i64 " + std::to_string(fs));
                    line("  store i32 " + av[in.operands[1]] + ", ptr " + ep);
                    af[fs] = av[in.operands[1]];
                    av[vid] = av[in.operands[1]];
                    break;
                }
                case Op::DynAdd:
                case Op::IAdd: {
                    std::string r = tmp("afa");
                    line("  " + r + " = add nuw i32 " + av[in.operands[0]] + ", " + av[in.operands[1]]);
                    av[vid] = r;
                    break;
                }
                case Op::DynMul:
                case Op::IMul: {
                    std::string r = tmp("afm");
                    line("  " + r + " = mul nuw i32 " + av[in.operands[0]] + ", " + av[in.operands[1]]);
                    av[vid] = r;
                    break;
                }
                case Op::DynMod:
                case Op::IMod: {
                    std::string r = tmp("afr");
                    line("  " + r + " = urem i32 " + av[in.operands[0]] + ", " + av[in.operands[1]]);
                    av[vid] = r;
                    break;
                }
                default:
                    break;
            }
        }
        line("  ret void");
        line("}\n");
    }
    return true;
}

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
