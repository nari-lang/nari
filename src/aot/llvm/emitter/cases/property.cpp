#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

#include <string>
#include <tuple>
#include <unordered_map>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {
namespace detail {

void LoweringContext::emit_load_property_case(const Block &b, ValueId vid, const Inst &in) {
    if (scalar_json_arr_prop_skip.count(vid)) {
        vname[vid] = "0";
        return;
    }
    if (auto sjpit = scalar_json_prop_read.find(vid); sjpit != scalar_json_prop_read.end()) {
        const uint32_t ps = sjpit->second.first;
        const ScalarJsonFieldInfo &fi = sjpit->second.second;
        std::string ps_s = std::to_string(ps);
        std::string okv = tmp("jpok"), l_f = "jppf_" + std::to_string(tmp_id_++), l_s = "jpps_" + std::to_string(tmp_id_++),
                    l_d = "jppd_" + std::to_string(tmp_id_++);
        line("  " + okv + " = load i1, ptr %jpok_" + ps_s);
        line("  br i1 " + okv + ", label %" + l_f + ", label %" + l_s + ", !prof !7");
        line(l_f + ":");
        std::string gep = tmp("jppp"), raw = tmp("jppv"), fbx = tmp("jppb");
        line("  " + gep + " = getelementptr inbounds [16 x i64], ptr %jpo_" + ps_s + ", i64 0, i64 " + std::to_string(fi.out_offset));
        line("  " + raw + " = load i64, ptr " + gep);
        if (fi.kind == 1) {
            std::string bi = tmp("jppbi");
            line("  " + bi + " = icmp ne i64 " + raw + ", 0");
            line("  " + fbx + " = call i64 @nb_box_bool(i1 " + bi + ")");
        } else {
            line("  " + fbx + " = call i64 @nb_box_int(i64 " + raw + ")");
        }
        line("  store i64 " + fbx + ", ptr %tmp_i64");
        line("  br label %" + l_d);
        line(l_s + ":");
        std::string ob = as_boxed(in.operands[0]);
        std::string sv = tmp("jppsv");
        line(
            "  " + sv + " = call i64 @aot_load_prop(ptr %vm, i64 " + ob + ", i32 " + std::to_string(in.imm_u32) + ", ptr @aot_prop_sh_" +
            std::to_string(obj_site_id_) + ", ptr @aot_prop_sl_" + std::to_string(obj_site_id_) + ")"
        );
        module_globals_.push_back("@aot_prop_sh_" + std::to_string(obj_site_id_) + " = internal global ptr null, align 8");
        module_globals_.push_back("@aot_prop_sl_" + std::to_string(obj_site_id_) + " = internal global i32 0, align 4");
        obj_site_id_++;
        emit_check_bail();
        line("  store i64 " + sv + ", ptr %tmp_i64");
        line("  br label %" + l_d);
        line(l_d + ":");
        std::string res = tmp("jppres");
        line("  " + res + " = load i64, ptr %tmp_i64");
        vname[vid] = convert_from_boxed(res, in.type);
        return;
    }
    // Inline arr.length and str.length property reads.
    if (in.imm_u32 == methods.length_method_idx && in.operands.size() == 1) {
        int ua_s = ua_slot_of(in.operands[0]);
        if (ua_s >= 0) {
            auto cit = const_int_arr_global.find(static_cast<uint32_t>(ua_s));
            if (cit != const_int_arr_global.end()) {
                int64_t clen = static_cast<int64_t>(cit->second.second);
                vname[vid] = (in.type == Ty::Int48) ? std::to_string(clen) : std::to_string(Value::make_int(clen).raw_bits());
                return;
            }
            std::string ln = tmp("ualen");
            line("  " + ln + " = load i64, ptr %ual_" + std::to_string(ua_s));
            if (in.type == Ty::Int48) {
                vname[vid] = ln;
            } else {
                std::string bx = tmp("ualbx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                vname[vid] = convert_from_boxed(bx, in.type);
            }
            return;
        }
        if (f.inst(in.operands[0]).op == Op::LoadSlot && iter_arr_slots.count(f.inst(in.operands[0]).imm_u32)) {
            const std::string sid = std::to_string(f.inst(in.operands[0]).imm_u32);
            std::string ln = tmp("ialr");
            line("  " + ln + " = load i64, ptr %ia_len_" + sid);
            if (in.type == Ty::Int48) {
                vname[vid] = ln;
            } else {
                std::string bx = tmp("ialbx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                vname[vid] = convert_from_boxed(bx, in.type);
            }
            return;
        }
        std::string rb = as_boxed(in.operands[0]);
        const std::string slot = "%tmp_i64";
        std::string ih = tmp("lplh");
        std::string l_hp = "lplhp_" + std::to_string(tmp_id_++);
        std::string l_arr = "lpla_" + std::to_string(tmp_id_++);
        std::string l_chk_str = "lplcs_" + std::to_string(tmp_id_++);
        std::string l_str = "lpls_" + std::to_string(tmp_id_++);
        std::string l_slow = "lplf_" + std::to_string(tmp_id_++);
        std::string l_done = "lpld_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
        line(l_hp + ":");
        std::string hp = tmp("lplp"), ttp = tmp("lplttp"), tt = tmp("lpltt"), ia = tmp("lplia");
        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
        line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
        line("  " + ia + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
        line("  br i1 " + ia + ", label %" + l_arr + ", label %" + l_chk_str + ", !prof !7");
        line(l_arr + ":");
        std::string bp = tmp("lplbp"), ep = tmp("lplep"), bg = tmp("lplbg"), ed = tmp("lpled"), bi = tmp("lplbi"), ei = tmp("lplei"), df = tmp("lpldf"),
                    ln = tmp("lplln"), bx = tmp("lplbx");
        line("  " + bp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecStartOff));
        line("  " + ep + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
        line("  " + bg + " = load ptr, ptr " + bp + ", !tbaa !5");
        line("  " + ed + " = load ptr, ptr " + ep + ", !tbaa !5");
        line("  " + bi + " = ptrtoint ptr " + bg + " to i64");
        line("  " + ei + " = ptrtoint ptr " + ed + " to i64");
        line("  " + df + " = sub i64 " + ei + ", " + bi);
        line("  " + ln + " = lshr i64 " + df + ", 3");
        line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
        line("  store i64 " + bx + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_chk_str + ":");
        std::string is_s = tmp("lpliss");
        line("  " + is_s + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
        line("  br i1 " + is_s + ", label %" + l_str + ", label %" + l_slow);
        line(l_str + ":");
        std::string slp = tmp("lplslp"), sln = tmp("lplsln"), sbx = tmp("lplsbx");
        line("  " + slp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
        line("  " + sln + " = load i64, ptr " + slp + ", !tbaa !5");
        line("  " + sbx + " = call i64 @nb_box_int(i64 " + sln + ")");
        line("  store i64 " + sbx + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string sv = emit_stack_helper("jit_get_property", in.operands, ", i32 " + std::to_string(in.imm_u32), true, Ty::Unknown, true);
        line("  store i64 " + sv + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("lplr");
        line("  " + raw + " = load i64, ptr " + slot);
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    const bool is_p0_recv = p0_readonly_cache && !in.operands.empty() && f.inst(in.operands[0]).op == Op::LoadSlot && f.inst(in.operands[0]).imm_u32 == 0;
    // reuse cached entry-block property on param 0
    if (is_p0_recv && p0_cached_props_emitted.count(in.imm_u32)) {
        const std::string slot = "%tmp_i64";
        std::string hok = tmp("p0hok");
        std::string l_hit = "p0ph_" + std::to_string(tmp_id_++);
        std::string l_miss = "p0pm_" + std::to_string(tmp_id_++);
        std::string l_done = "p0pd_" + std::to_string(tmp_id_++);
        line("  " + hok + " = load i1, ptr %p0_hdr_ok");
        line("  br i1 " + hok + ", label %" + l_hit + ", label %" + l_miss);
        line(l_hit + ":");
        std::string cv = tmp("p0cv");
        line("  " + cv + " = load i64, ptr %p0_prop_" + std::to_string(in.imm_u32));
        line("  store i64 " + cv + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_miss + ":");
        std::string sv = emit_stack_helper("jit_get_property", in.operands, ", i32 " + std::to_string(in.imm_u32), true, Ty::Unknown, true);
        line("  store i64 " + sv + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("p0pr");
        line("  " + raw + " = load i64, ptr " + slot);
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    // per-site monomorphic object shape cache
    uint64_t psite = obj_site_id_++;
    std::string g_shape = "@aot_prop_sh_" + std::to_string(psite);
    std::string g_slot = "@aot_prop_sl_" + std::to_string(psite);
    module_globals_.push_back(g_shape + " = internal global ptr null, align 8");
    module_globals_.push_back(g_slot + " = internal global i32 0, align 4");
    std::string ob = as_boxed(in.operands[0]);
    if (!is_p0_recv) {
        std::string raw = tmp("lpr");
        line(
            "  " + raw + " = call i64 @aot_load_prop(ptr %vm, i64 " + ob + ", i32 " + std::to_string(in.imm_u32) + ", ptr " + g_shape + ", ptr " + g_slot + ")"
        );
        emit_check_bail();
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    const std::string slot = "%tmp_i64";
    std::string l_fast = "lpf_" + std::to_string(tmp_id_++);
    std::string l_slow = "lps_" + std::to_string(tmp_id_++);
    std::string l_done = "lpd_" + std::to_string(tmp_id_++);
    if (is_p0_recv && p0_hdr_emitted) {
        // param 0 header is already validated in the entry block
        std::string hok = tmp("p0ok"), osh = tmp("p0sh"), csh = tmp("p0csh"), eqs = tmp("p0eq"), ok2 = tmp("p0ok2");
        line("  " + hok + " = load i1, ptr %p0_hdr_ok");
        line("  " + osh + " = load ptr, ptr %p0_shape");
        line("  " + csh + " = load ptr, ptr " + g_shape + ", !tbaa !4");
        line("  " + eqs + " = icmp eq ptr " + csh + ", " + osh);
        line("  " + ok2 + " = and i1 " + hok + ", " + eqs);
        line("  br i1 " + ok2 + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
        line(l_fast + ":");
        std::string sl32 = tmp("lpsl32"), sl64 = tmp("lpsl64"), fb = tmp("lpfb"), fp = tmp("lpfp"), fv = tmp("lpfv");
        line("  " + sl32 + " = load i32, ptr " + g_slot + ", !tbaa !4");
        line("  " + sl64 + " = zext i32 " + sl32 + " to i64");
        line("  " + fb + " = load ptr, ptr %p0_fb");
        line("  " + fp + " = getelementptr inbounds i64, ptr " + fb + ", i64 " + sl64);
        line("  " + fv + " = load i64, ptr " + fp + ", !tbaa !6");
        if (b.id == f.entry && p0_entry_props.count(in.imm_u32)) {
            line("  store i64 " + fv + ", ptr %p0_prop_" + std::to_string(in.imm_u32));
            p0_cached_props_emitted.insert(in.imm_u32);
        }
        line("  store i64 " + fv + ", ptr " + slot);
        line("  br label %" + l_done);
    } else {
        std::string ih = tmp("lph");
        std::string l_hp = "lphp_" + std::to_string(tmp_id_++);
        std::string l_chk_gen = "lpcg_" + std::to_string(tmp_id_++);
        std::string l_obj = "lpob_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + ob + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
        line(l_hp + ":");
        std::string op = tmp("lpop"), gfp = tmp("lpgfp"), gf = tmp("lpgf"), isgf = tmp("lpisgf");
        line("  " + op + " = call ptr @nb_heap_ptr(i64 " + ob + ")");
        line("  " + gfp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(kHeapHeaderGcFastObjOff));
        line("  " + gf + " = load i8, ptr " + gfp + ", !tbaa !5");
        line("  " + isgf + " = icmp eq i8 " + gf + ", 1");
        line("  br i1 " + isgf + ", label %" + l_obj + "_inl, label %" + l_chk_gen + ", !prof !7");
        line(l_obj + "_inl:");
        std::string cshi = tmp("lpcshi"), oshpi = tmp("lpospi"), oshi = tmp("lposhi"), eqsi = tmp("lpeqsi");
        line("  " + cshi + " = load ptr, ptr " + g_shape + ", !tbaa !4");
        line("  " + oshpi + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjShapeOff));
        line("  " + oshi + " = load ptr, ptr " + oshpi + ", !tbaa !5");
        line("  " + eqsi + " = icmp eq ptr " + cshi + ", " + oshi);
        line("  br i1 " + eqsi + ", label %" + l_fast + "_inl, label %" + l_slow + ", !prof !7");
        line(l_fast + "_inl:");
        std::string sl32i = tmp("lpsl32i"), sl64i = tmp("lpsl64i"), fbi = tmp("lpfbi"), fpi = tmp("lpfpi"), fvi = tmp("lpfvi");
        line("  " + sl32i + " = load i32, ptr " + g_slot + ", !tbaa !4");
        line("  " + sl64i + " = zext i32 " + sl32i + " to i64");
        line("  " + fbi + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(kObjInlineFieldsOff));
        line("  " + fpi + " = getelementptr inbounds i64, ptr " + fbi + ", i64 " + sl64i);
        line("  " + fvi + " = load i64, ptr " + fpi + ", !tbaa !6");
        if (is_p0_recv && b.id == f.entry) {
            line("  store i1 true, ptr %p0_hdr_ok");
            line("  store ptr " + oshi + ", ptr %p0_shape");
            line("  store ptr " + fbi + ", ptr %p0_fb");
            if (p0_entry_props.count(in.imm_u32)) {
                line("  store i64 " + fvi + ", ptr %p0_prop_" + std::to_string(in.imm_u32));
            }
        }
        line("  store i64 " + fvi + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_chk_gen + ":");
        std::string ttp = tmp("lpttp"), tt = tmp("lptt"), iso = tmp("lpiso");
        std::string dmp = tmp("lpdm"), dm = tmp("lpdmv"), lmp = tmp("lplm"), lm = tmp("lplmv");
        std::string ndm = tmp("lpndm"), nlm = tmp("lpnl"), ok0 = tmp("lpok0"), ok1 = tmp("lpok1");
        line("  " + ttp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
        line("  " + iso + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
        line("  br i1 " + iso + ", label %" + l_obj + "_g, label %" + l_slow);
        line(l_obj + "_g:");
        line("  " + dmp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjDictModeOff));
        line("  " + dm + " = load i8, ptr " + dmp + ", !tbaa !5");
        line("  " + lmp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjLazyFieldMaskOff));
        line("  " + lm + " = load i64, ptr " + lmp + ", !tbaa !5");
        line("  " + ndm + " = icmp eq i8 " + dm + ", 0");
        line("  " + nlm + " = icmp eq i64 " + lm + ", 0");
        line("  " + ok1 + " = and i1 " + ndm + ", " + nlm);
        line("  br i1 " + ok1 + ", label %" + l_obj + ", label %" + l_slow);
        line(l_obj + ":");
        std::string csh = tmp("lpcsh"), oshp = tmp("lposp"), osh = tmp("lposh"), eqs = tmp("lpeqs");
        line("  " + csh + " = load ptr, ptr " + g_shape + ", !tbaa !4");
        line("  " + oshp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjShapeOff));
        line("  " + osh + " = load ptr, ptr " + oshp + ", !tbaa !5");
        line("  " + eqs + " = icmp eq ptr " + csh + ", " + osh);
        line("  br i1 " + eqs + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
        line(l_fast + ":");
        std::string sl32 = tmp("lpsl32"), sl64 = tmp("lpsl64"), fbp = tmp("lpfbp"), fb = tmp("lpfb"), fp = tmp("lpfp"), fv = tmp("lpfv");
        line("  " + sl32 + " = load i32, ptr " + g_slot + ", !tbaa !4");
        line("  " + sl64 + " = zext i32 " + sl32 + " to i64");
        line("  " + fbp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjFieldsStartOff));
        line("  " + fb + " = load ptr, ptr " + fbp + ", !tbaa !5");
        line("  " + fp + " = getelementptr inbounds i64, ptr " + fb + ", i64 " + sl64);
        line("  " + fv + " = load i64, ptr " + fp + ", !tbaa !6");
        if (is_p0_recv && b.id == f.entry) {
            line("  store i1 true, ptr %p0_hdr_ok");
            line("  store ptr " + osh + ", ptr %p0_shape");
            line("  store ptr " + fb + ", ptr %p0_fb");
            p0_hdr_emitted = true;
            if (p0_entry_props.count(in.imm_u32)) {
                line("  store i64 " + fv + ", ptr %p0_prop_" + std::to_string(in.imm_u32));
                p0_cached_props_emitted.insert(in.imm_u32);
            }
        }
        line("  store i64 " + fv + ", ptr " + slot);
        line("  br label %" + l_done);
    }
    line(l_slow + ":");
    std::string sv = tmp("lpsv");
    line(
        "  " + sv + " = call i64 @aot_load_prop_slow(ptr %vm, i64 " + ob + ", i32 " + std::to_string(in.imm_u32) + ", ptr " + g_shape + ", ptr " + g_slot +
        ") #0"
    );
    emit_check_bail();
    line("  store i64 " + sv + ", ptr " + slot);
    line("  br label %" + l_done);
    line(l_done + ":");
    std::string raw = tmp("lpr");
    line("  " + raw + " = load i64, ptr " + slot);
    vname[vid] = convert_from_boxed(raw, in.type);
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
