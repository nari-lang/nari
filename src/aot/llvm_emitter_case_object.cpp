#ifndef DISABLE_JIT

#include "aot/llvm_emitter_internal.h"

#include <algorithm>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {
namespace detail {

void LoweringContext::emit_makearray_case(const Block &b, ValueId vid, const Inst &in) {
    if (skipped_json_make_arr.count(vid)) {
        vname[vid] = "0";
        return;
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
        return;
    }
    if (auto f2r = flat2d_ma_row.find(vid); f2r != flat2d_ma_row.end()) {
        const auto &fi = flat2d_infos[f2r->second];
        line("  store i64 0, ptr %f2rl_" + std::to_string(fi.adj_slot));
        vname[vid] = "0";
        return;
    }
    auto mit = make_array_ua_slot.find(vid);
    if (mit != make_array_ua_slot.end()) {
        if (const_int_arr_global.count(mit->second)) {
            vname[vid] = "0";
            return;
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
                "  " + gr + " = call { ptr, i64 } " + std::string(is_i32_ua ? "@aot_ua_grow32" : "@aot_ua_grow") + "(ptr %uas_" + ss_id + ", ptr %uas_" +
                ss_id + ", i64 0, i64 64, i64 " + std::to_string(n) + ") #0"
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
        return;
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
        return;
    }
    vname[vid] = emit_stack_helper("jit_make_array", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
    return;
}

void LoweringContext::emit_makeobject_case(const Block &b, ValueId vid, const Inst &in) {
    if (skipped_json_make_obj.count(vid)) {
        vname[vid] = "0";
        return;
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
                "  " + sh1 + " = call ptr @aot_object_shape_for_site(ptr %vm, ptr " + gname + ", i32 " + std::to_string(n_pairs) + ", i64 " +
                std::to_string(s01) + ", i64 " + std::to_string(s23) + ") #0"
            );
        } else {
            line(
                "  " + sh1 + " = call ptr @aot_object_shape_for_site6(ptr %vm, ptr " + gname + ", i32 " + std::to_string(n_pairs) + ", i64 " +
                std::to_string(s01) + ", i64 " + std::to_string(s23) + ", i64 " + std::to_string(s45) + ") #0"
            );
        }
        line("  store ptr " + sh1 + ", ptr " + gname);
        line("  br label %" + l_alloc);
        line(l_alloc + ":");
        line("  " + sh + " = load ptr, ptr " + gname);
        std::string objv = tmp("objv");
        if (n_pairs <= 4) {
            line(
                "  " + objv + " = call i64 @aot_make_object_shaped_direct(ptr " + sh + ", i32 " + std::to_string(n_pairs) + ", i64 " + v[0] + ", i64 " + v[1] +
                ", i64 " + v[2] + ", i64 " + v[3] + ")"
            );
        } else {
            line(
                "  " + objv + " = call i64 @jit_make_object_shaped_raw6(ptr " + sh + ", i32 " + std::to_string(n_pairs) + ", i64 " + v[0] + ", i64 " + v[1] +
                ", i64 " + v[2] + ", i64 " + v[3] + ", i64 " + v[4] + ", i64 " + v[5] + ")"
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
        return;
    }
    std::string site_name = "@aot_obj_site_" + std::to_string(obj_site_id_++);
    module_globals_.push_back(site_name + " = internal global i8 0, align 1");
    vname[vid] = emit_stack_helper("aot_make_object_site", in.operands, ", i32 " + std::to_string(in.imm_u32) + ", ptr " + site_name, true, in.type);
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
