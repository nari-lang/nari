#ifndef DISABLE_JIT

#include "aot/llvm_emitter_internal.h"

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

void LoweringContext::emit_load_index_case(const Block &b, ValueId vid, const Inst &in) {
    if (auto sjait = scalar_json_arr_idx_read.find(vid); sjait != scalar_json_arr_idx_read.end()) {
        const uint32_t ps = std::get<0>(sjait->second);
        const uint16_t off = std::get<1>(sjait->second);
        const ValueId ap_vid = std::get<2>(sjait->second);
        std::string ps_s = std::to_string(ps);
        std::string okv = tmp("jpok"), l_f = "jpaf_" + std::to_string(tmp_id_++), l_s = "jpas_" + std::to_string(tmp_id_++),
                    l_d = "jpad_" + std::to_string(tmp_id_++);
        line("  " + okv + " = load i1, ptr %jpok_" + ps_s);
        line("  br i1 " + okv + ", label %" + l_f + ", label %" + l_s + ", !prof !7");
        line(l_f + ":");
        std::string gep = tmp("jpap"), raw = tmp("jpav"), bx = tmp("jpab");
        line("  " + gep + " = getelementptr inbounds [16 x i64], ptr %jpo_" + ps_s + ", i64 0, i64 " + std::to_string(off));
        line("  " + raw + " = load i64, ptr " + gep);
        line("  " + bx + " = call i64 @nb_box_int(i64 " + raw + ")");
        line("  store i64 " + bx + ", ptr %tmp_i64");
        line("  br label %" + l_d);
        line(l_s + ":");
        std::string ob = as_boxed(f.inst(ap_vid).operands[0]);
        std::string pv = tmp("jpapv");
        line(
            "  " + pv + " = call i64 @aot_load_prop(ptr %vm, i64 " + ob + ", i32 " + std::to_string(f.inst(ap_vid).imm_u32) + ", ptr @aot_prop_sh_" +
            std::to_string(obj_site_id_) + ", ptr @aot_prop_sl_" + std::to_string(obj_site_id_) + ")"
        );
        module_globals_.push_back("@aot_prop_sh_" + std::to_string(obj_site_id_) + " = internal global ptr null, align 8");
        module_globals_.push_back("@aot_prop_sl_" + std::to_string(obj_site_id_) + " = internal global i32 0, align 4");
        obj_site_id_++;
        emit_check_bail();
        std::string base = tmp("hsp"), ep0 = tmp("hep"), ep1 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
        line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
        line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
        line("  store i64 " + pv + ", ptr " + ep0);
        line("  " + ep1 + " = getelementptr i64, ptr " + base + ", i64 1");
        std::string idx_b = as_boxed(in.operands[1]);
        line("  store i64 " + idx_b + ", ptr " + ep1);
        line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 2");
        line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
        line("  store ptr " + ne + ", ptr " + epp);
        line("  call void @jit_get_index(ptr %vm) #0");
        emit_check_bail();
        std::string rp = tmp("hrp"), top = tmp("htop"), sv = tmp("hraw");
        line("  " + rp + " = load ptr, ptr " + epp);
        line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
        line("  " + sv + " = load i64, ptr " + top);
        line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
        line("  store i64 " + sv + ", ptr %tmp_i64");
        line("  br label %" + l_d);
        line(l_d + ":");
        std::string res = tmp("jpares");
        line("  " + res + " = load i64, ptr %tmp_i64");
        vname[vid] = convert_from_boxed(res, in.type);
        return;
    }
    auto lit_sl = loadidx_slice_slot.find(vid);
    if (lit_sl != loadidx_slice_slot.end()) {
        int sp_s = ssplit_slot_of(in.operands[0]);
        if (sp_s >= 0) {
            std::string sp_id = std::to_string(sp_s);
            std::string kv_id = std::to_string(lit_sl->second);
            std::string cnt = tmp("spcnt"), okc = tmp("spokc");
            std::string l_chk = "splc_" + std::to_string(tmp_id_++);
            std::string l_fast = "splf_" + std::to_string(tmp_id_++);
            std::string l_slow = "spls_" + std::to_string(tmp_id_++);
            std::string l_done = "spld_" + std::to_string(tmp_id_++);
            line("  " + cnt + " = load i64, ptr %spc_" + sp_id);
            line("  " + okc + " = icmp sge i64 " + cnt + ", 0");
            line("  br i1 " + okc + ", label %" + l_chk + ", label %" + l_slow + ", !prof !7");
            line(l_chk + ":");
            std::string idx;
            if (f.inst(in.operands[1]).type == Ty::Int48) {
                idx = as_i64(in.operands[1]);
            } else {
                std::string ib = as_boxed(in.operands[1]);
                std::string ii = tmp("spii");
                std::string l_oki = "spoki_" + std::to_string(tmp_id_++);
                line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_slow + ", !prof !7");
                line(l_oki + ":");
                idx = tmp("spui");
                line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
            }
            std::string inb = tmp("spib");
            line("  " + inb + " = icmp ult i64 " + idx + ", " + cnt);
            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
            line(l_fast + ":");
            std::string pp = tmp("sppp"), pv = tmp("sppv"), lp = tmp("splp"), lv = tmp("splv");
            line("  " + pp + " = getelementptr inbounds [32 x ptr], ptr %spp_" + sp_id + ", i64 0, i64 " + idx);
            line("  " + pv + " = load ptr, ptr " + pp);
            line("  " + lp + " = getelementptr inbounds [32 x i64], ptr %spl_" + sp_id + ", i64 0, i64 " + idx);
            line("  " + lv + " = load i64, ptr " + lp);
            line("  store ptr " + pv + ", ptr %slp_" + kv_id);
            line("  store i64 " + lv + ", ptr %sll_" + kv_id);
            line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %tmp_i64");
            line("  br label %" + l_done);
            line(l_slow + ":");
            line("  store i64 -1, ptr %sll_" + kv_id);
            std::string sv = call_helper("jit_get_index", in.operands, "", true, Ty::Unknown, true);
            line("  store i64 " + sv + ", ptr %tmp_i64");
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string raw = tmp("splr");
            line("  " + raw + " = load i64, ptr %tmp_i64");
            vname[vid] = raw;
            return;
        }
    }
    if (auto f2li = flat2d_li_view.find(vid); f2li != flat2d_li_view.end()) {
        const uint32_t vs = f2li->second;
        const auto &fi = flat2d_infos[flat2d_view_map[vs]];
        std::string id = std::to_string(fi.adj_slot);
        std::string rows = tmp("f2r"), ok = tmp("f2ok"), idx;
        if (f.inst(in.operands[1]).type == Ty::Int48) {
            idx = as_i64(in.operands[1]);
            line("  " + rows + " = load i64, ptr %f2r_" + id);
            line("  " + ok + " = icmp ult i64 " + idx + ", " + rows);
        } else if (!ua_raw_i64[in.operands[1]].empty()) {
            // INT64_MIN hole or out of bounds value fails the unsigned compare
            idx = ua_raw_i64[in.operands[1]];
            line("  " + rows + " = load i64, ptr %f2r_" + id);
            line("  " + ok + " = icmp ult i64 " + idx + ", " + rows);
        } else {
            std::string ib = as_boxed(in.operands[1]);
            std::string ii = tmp("f2ii"), l_oki = "f2oi_" + std::to_string(tmp_id_++);
            std::string l_bad = "f2bi_" + std::to_string(tmp_id_++), l_dn = "f2di_" + std::to_string(tmp_id_++);
            line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
            line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_bad + ", !prof !7");
            line(l_oki + ":");
            std::string ui = tmp("f2ui"), r2 = tmp("f2r2"), inb = tmp("f2ib"), sel = tmp("f2sl");
            line("  " + ui + " = call i64 @nb_unbox_int(i64 " + ib + ")");
            line("  " + r2 + " = load i64, ptr %f2r_" + id);
            line("  " + inb + " = icmp ult i64 " + ui + ", " + r2);
            line("  " + sel + " = select i1 " + inb + ", i64 " + ui + ", i64 -1");
            line("  store i64 " + sel + ", ptr %f2v_" + std::to_string(vs));
            line("  br label %" + l_dn);
            line(l_bad + ":");
            line("  store i64 -1, ptr %f2v_" + std::to_string(vs));
            line("  br label %" + l_dn);
            line(l_dn + ":");
            vname[vid] = "0";
            return;
        }
        std::string sel = tmp("f2sl");
        line("  " + sel + " = select i1 " + ok + ", i64 " + idx + ", i64 -1");
        line("  store i64 " + sel + ", ptr %f2v_" + std::to_string(vs));
        vname[vid] = "0";
        return;
    }
    if (f.inst(in.operands[0]).op == Op::LoadSlot && flat2d_view_map.count(f.inst(in.operands[0]).imm_u32)) {
        const uint32_t vs = f.inst(in.operands[0]).imm_u32;
        const auto &fi = flat2d_infos[flat2d_view_map[vs]];
        std::string id = std::to_string(fi.adj_slot);
        std::string idx = as_i64(in.operands[1]);
        if (flat2d_inbounds_loads.count(vid)) {
            std::string rv = tmp("f2rv"), fp = tmp("f2fp"), base = tmp("f2bs"), pos = tmp("f2ps"), ep = tmp("f2ep"), val = tmp("f2vl");
            line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(vs));
            line("  " + fp + " = load ptr, ptr %f2p_" + id);
            line("  " + base + " = mul nuw nsw i64 " + rv + ", " + std::to_string(fi.degree));
            line("  " + pos + " = add nuw nsw i64 " + base + ", " + idx);
            if (fi.use_i32) {
                std::string v32 = tmp("f2v32");
                line("  " + ep + " = getelementptr inbounds i32, ptr " + fp + ", i64 " + pos);
                line("  " + v32 + " = load i32, ptr " + ep);
                line("  " + val + " = sext i32 " + v32 + " to i64");
            } else {
                line("  " + ep + " = getelementptr inbounds i64, ptr " + fp + ", i64 " + pos);
                line("  " + val + " = load i64, ptr " + ep);
            }
            if (in.type == Ty::Int48) {
                vname[vid] = val;
            } else {
                ua_raw_i64[vid] = val;
                std::string bx = tmp("f2bx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
                vname[vid] = convert_from_boxed(bx, in.type);
            }
            return;
        }
        std::string rv = tmp("f2rv"), rok = tmp("f2rok");
        std::string jok = tmp("f2jok"), ok = tmp("f2ok");
        std::string l_hit = "f2lh_" + std::to_string(tmp_id_++);
        std::string l_oob = "f2lo_" + std::to_string(tmp_id_++);
        std::string l_dn = "f2ld_" + std::to_string(tmp_id_++);
        line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(vs));
        line("  " + rok + " = icmp sge i64 " + rv + ", 0");
        line("  " + jok + " = icmp ult i64 " + idx + ", " + std::to_string(fi.degree));
        line("  " + ok + " = and i1 " + rok + ", " + jok);
        line("  br i1 " + ok + ", label %" + l_hit + ", label %" + l_oob + ", !prof !7");
        line(l_hit + ":");
        std::string fp = tmp("f2fp"), base = tmp("f2bs"), pos = tmp("f2ps"), ep = tmp("f2ep"), val = tmp("f2vl");
        line("  " + fp + " = load ptr, ptr %f2p_" + id);
        line("  " + base + " = mul nuw nsw i64 " + rv + ", " + std::to_string(fi.degree));
        line("  " + pos + " = add nuw nsw i64 " + base + ", " + idx);
        if (fi.use_i32) {
            std::string v32 = tmp("f2v32");
            line("  " + ep + " = getelementptr inbounds i32, ptr " + fp + ", i64 " + pos);
            line("  " + v32 + " = load i32, ptr " + ep);
            line("  " + val + " = sext i32 " + v32 + " to i64");
        } else {
            line("  " + ep + " = getelementptr inbounds i64, ptr " + fp + ", i64 " + pos);
            line("  " + val + " = load i64, ptr " + ep);
        }
        line("  br label %" + l_dn);
        line(l_oob + ":");
        line("  br label %" + l_dn);
        line(l_dn + ":");
        if (in.type == Ty::Int48) {
            std::string pr = tmp("f2pr");
            line("  " + pr + " = phi i64 [ " + val + ", %" + l_hit + " ], [ 0, %" + l_oob + " ]");
            vname[vid] = pr;
        } else {
            std::string pr = tmp("f2pr");
            line("  " + pr + " = phi i64 [ " + val + ", %" + l_hit + " ], [ -9223372036854775808, %" + l_oob + " ]");
            ua_raw_i64[vid] = pr;
            std::string bx = tmp("f2bx"), is_h = tmp("f2ih"), sel = tmp("f2sel");
            line("  " + is_h + " = icmp eq i64 " + pr + ", -9223372036854775808");
            line("  " + bx + " = call i64 @nb_box_int(i64 " + pr + ")");
            line("  " + sel + " = select i1 " + is_h + ", i64 " + std::to_string(nb.none_tag) + ", i64 " + bx);
            vname[vid] = convert_from_boxed(sel, in.type);
        }
        return;
    }
    if (f.inst(in.operands[0]).op == Op::LoadSlot && iter_arr_slots.count(f.inst(in.operands[0]).imm_u32) && in.operands.size() == 2 &&
        f.inst(in.operands[1]).type == Ty::Int48) {
        const std::string sid = std::to_string(f.inst(in.operands[0]).imm_u32);
        std::string bg = tmp("iabg"), ln = tmp("ialn"), idx = as_i64(in.operands[1]), inb = tmp("iab");
        std::string slot = "%tmp_i64";
        std::string l_ok = "iailf_" + std::to_string(tmp_id_++);
        std::string l_oob = "iailo_" + std::to_string(tmp_id_++);
        std::string l_dn = "iaild_" + std::to_string(tmp_id_++);
        line("  " + bg + " = load ptr, ptr %ia_beg_" + sid);
        line("  " + ln + " = load i64, ptr %ia_len_" + sid);
        line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
        line("  br i1 " + inb + ", label %" + l_ok + ", label %" + l_oob + ", !prof !7");
        line(l_ok + ":");
        std::string ep = tmp("iaep"), ev = tmp("iaev");
        line("  " + ep + " = getelementptr inbounds i64, ptr " + bg + ", i64 " + idx);
        line("  " + ev + " = load i64, ptr " + ep + ", !tbaa !6");
        line("  store i64 " + ev + ", ptr " + slot);
        line("  br label %" + l_dn);
        line(l_oob + ":");
        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + slot);
        line("  br label %" + l_dn);
        line(l_dn + ":");
        std::string raw = tmp("iair");
        line("  " + raw + " = load i64, ptr " + slot);
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    int ua_s = ua_slot_of(in.operands[0]);
    if (ua_s >= 0) {
        auto cit = const_int_arr_global.find(static_cast<uint32_t>(ua_s));
        if (cit != const_int_arr_global.end()) {
            const std::string &gname = cit->second.first;
            const size_t clen = cit->second.second;
            std::string idx = as_i64(in.operands[1]);
            if (in.proven_inbounds && in.type == Ty::Int48) {
                std::string ep = tmp("caep"), v = tmp("cav");
                line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
                line("  " + v + " = load i64, ptr " + ep);
                vname[vid] = v;
                return;
            }
            const std::string slot = "%tmp_i64";
            std::string inb = tmp("cab");
            std::string l_fast = "calf_" + std::to_string(tmp_id_++);
            std::string l_oob = "calo_" + std::to_string(tmp_id_++);
            std::string l_done = "cald_" + std::to_string(tmp_id_++);
            line("  " + inb + " = icmp ult i64 " + idx + ", " + std::to_string(clen));
            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
            line(l_fast + ":");
            std::string ep = tmp("caep"), v = tmp("cav");
            line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
            line("  " + v + " = load i64, ptr " + ep);
            if (in.type == Ty::Int48) {
                line("  store i64 " + v + ", ptr " + slot);
            } else {
                std::string bx = tmp("cabx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
                line("  store i64 " + bx + ", ptr " + slot);
            }
            line("  br label %" + l_done);
            line(l_oob + ":");
            line("  store i64 " + std::to_string(in.type == Ty::Int48 ? 0ULL : nb.none_tag) + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string raw = tmp("calr");
            line("  " + raw + " = load i64, ptr " + slot);
            vname[vid] = (in.type == Ty::Int48) ? raw : convert_from_boxed(raw, in.type);
            return;
        }
        const bool is_boxed_ua = slot_ua_is_boxed[ua_s];
        const bool is_i32_ua = slot_ua_is_i32[ua_s];
        const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
        std::string ss_id = std::to_string(ua_s);
        const bool f2d_inb = idx_is_i48 && f.inst(in.operands[1]).op == Op::LoadSlot && f.inst(in.operands[1]).imm_u32 < orig_slots &&
                             slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] > 0 &&
                             slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] <= ua_filled_min_len[ua_s];
        if (!is_boxed_ua && (in.proven_inbounds || f2d_inb) && idx_is_i48) {
            std::string idx = as_i64(in.operands[1]);
            std::string p = tmp("uap"), ep = tmp("uaep"), v = tmp("uav");
            line("  " + p + " = load ptr, ptr %uap_" + ss_id);
            if (is_i32_ua) {
                std::string v32 = tmp("uav32");
                line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
                line("  " + v32 + " = load i32, ptr " + ep);
                line("  " + v + " = sext i32 " + v32 + " to i64");
            } else {
                line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
                line("  " + v + " = load i64, ptr " + ep);
            }
            if (in.type == Ty::Int48) {
                vname[vid] = v;
            } else {
                ua_raw_i64[vid] = v;
                std::string bx = tmp("uabx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
                vname[vid] = convert_from_boxed(bx, in.type);
            }
            return;
        }
        const std::string slot = "%tmp_i64";
        std::string l_fast = "ualf_" + std::to_string(tmp_id_++);
        std::string l_oob = "ualo_" + std::to_string(tmp_id_++);
        std::string l_done = "uald_" + std::to_string(tmp_id_++);
        std::string idx;
        if (idx_is_i48) {
            idx = as_i64(in.operands[1]);
        } else {
            std::string ib = as_boxed(in.operands[1]);
            std::string cb = tmp("uacb");
            std::string ii = tmp("uaii");
            std::string l_oki = "uaoki_" + std::to_string(tmp_id_++);
            line("  " + cb + " = call i64 @aot_coerce_index_raw(i64 " + ib + ")");
            line("  " + ii + " = call i1 @nb_is_int(i64 " + cb + ")");
            line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_oob + ", !prof !7");
            line(l_oki + ":");
            idx = tmp("uaui");
            line("  " + idx + " = call i64 @nb_unbox_int(i64 " + cb + ")");
        }
        std::string p = tmp("uap"), ln = tmp("ual"), inb = tmp("uab");
        line("  " + p + " = load ptr, ptr %uap_" + ss_id);
        line("  " + ln + " = load i64, ptr %ual_" + ss_id);
        line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
        line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
        line(l_fast + ":");
        std::string ep = tmp("uaep"), v = tmp("uav");
        if (is_i32_ua) {
            std::string v32 = tmp("uav32");
            line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
            line("  " + v32 + " = load i32, ptr " + ep);
            line("  " + v + " = sext i32 " + v32 + " to i64");
        } else {
            line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
            line("  " + v + " = load i64, ptr " + ep);
        }
        if (is_boxed_ua) {
            line("  store i64 " + v + ", ptr " + slot);
        } else if (in.type == Ty::Int48) {
            line("  store i64 " + v + ", ptr " + slot);
        } else {
            std::string is_hole = tmp("uah"), bx = tmp("uabx"), sel = tmp("uasel");
            line("  " + is_hole + " = icmp eq i64 " + v + ", " + (is_i32_ua ? "-2147483648" : "-9223372036854775808"));
            line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
            line("  " + sel + " = select i1 " + is_hole + ", i64 " + std::to_string(nb.none_tag) + ", i64 " + bx);
            line("  store i64 " + sel + ", ptr " + slot);
        }
        line("  br label %" + l_done);
        line(l_oob + ":");
        line("  store i64 " + std::to_string((!is_boxed_ua && in.type == Ty::Int48) ? 0ULL : nb.none_tag) + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_done + ":");
        if (!is_boxed_ua && in.type != Ty::Int48) {
            std::string ur = tmp("uaraw");
            line("  " + ur + " = phi i64 [ " + v + ", %" + l_fast + " ], [ -9223372036854775808, %" + l_oob + " ]");
            ua_raw_i64[vid] = ur;
        }
        std::string raw = tmp("ualr");
        line("  " + raw + " = load i64, ptr " + slot);
        vname[vid] = (!is_boxed_ua && in.type == Ty::Int48) ? raw : convert_from_boxed(raw, in.type);
        return;
    }
    // inline ArrayObj fast path
    std::string arr_b = as_boxed(in.operands[0]);
    const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
    if (in.proven_inbounds && idx_is_i48 && in.type == Ty::Int48) {
        // unchecked int-array element load
        std::string aptr = tmp("ap"), begp = tmp("abp"), beg = tmp("ab"), ep = tmp("aep"), raw = tmp("araw"), uv = tmp("auv");
        std::string idx = as_i64(in.operands[1]);
        line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
        line("  " + begp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecStartOff));
        line("  " + beg + " = load ptr, ptr " + begp + ", !tbaa !5");
        line("  " + ep + " = getelementptr i64, ptr " + beg + ", i64 " + idx);
        line("  " + raw + " = load i64, ptr " + ep + ", !tbaa !6");
        line("  " + uv + " = call i64 @nb_unbox_int(i64 " + raw + ")");
        vname[vid] = uv;
        return;
    }
    const std::string slot = "%tmp_i64";
    std::string l_chk_arr = "lia_" + std::to_string(tmp_id_++);
    std::string l_chk_idx = "lii_" + std::to_string(tmp_id_++);
    std::string l_fast = "lif_" + std::to_string(tmp_id_++);
    std::string l_slow = "lis_" + std::to_string(tmp_id_++);
    std::string l_done = "lid_" + std::to_string(tmp_id_++);
    std::string aptr = tmp("lap");
    if (in.proven_array_receiver) {
        line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
        line("  br label %" + l_chk_idx);
    } else {
        std::string ih = tmp("lih");
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + arr_b + ")");
        line("  br i1 " + ih + ", label %" + l_chk_arr + ", label %" + l_slow + ", !prof !7");
        line(l_chk_arr + ":");
        std::string ttp = tmp("lttp"), tt = tmp("ltt"), isa = tmp("lisa");
        std::string l_chk_obj = "lico_" + std::to_string(tmp_id_++);
        std::string l_obj_get = "liog_" + std::to_string(tmp_id_++);
        line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
        line("  " + ttp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
        line("  " + isa + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
        line("  br i1 " + isa + ", label %" + l_chk_idx + ", label %" + l_chk_obj + ", !prof !7");
        line(l_chk_obj + ":");
        std::string iso = tmp("liso"), isd = tmp("lisd");
        std::string l_del_get = "lidg_" + std::to_string(tmp_id_++);
        std::string l_not_del = "lind_" + std::to_string(tmp_id_++);
        std::string kb = as_boxed(in.operands[1]);
        line("  " + isd + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
        line("  br i1 " + isd + ", label %" + l_del_get + ", label %" + l_not_del);
        line(l_del_get + ":");
        const bool prep_del = f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
        const uint32_t devirt_get = (prep_del && prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32))
                                        ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][0]
                                        : UINT32_MAX;
        std::string dgv = emit_delegate_trap_fast(aptr, 0, kb, std::to_string(nb.none_tag), l_slow, prep_del, devirt_get);
        line("  store i64 " + dgv + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_not_del + ":");
        line("  " + iso + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
        line("  br i1 " + iso + ", label %" + l_obj_get + ", label %" + l_slow);
        line(l_obj_get + ":");
        std::string ogv = tmp("liogv"), ogok = tmp("liogok");
        std::string l_og_hit = "liogh_" + std::to_string(tmp_id_++);
        line("  " + ogv + " = call i64 @aot_obj_get_raw(ptr %vm, i64 " + arr_b + ", i64 " + kb + ")");
        line("  " + ogok + " = icmp ne i64 " + ogv + ", -1");
        line("  br i1 " + ogok + ", label %" + l_og_hit + ", label %" + l_slow + ", !prof !7");
        line(l_og_hit + ":");
        emit_check_bail();
        line("  store i64 " + ogv + ", ptr " + slot);
        line("  br label %" + l_done);
    }
    line(l_chk_idx + ":");
    std::string idx;
    if (idx_is_i48) {
        idx = as_i64(in.operands[1]);
    } else {
        std::string ib = as_boxed(in.operands[1]);
        std::string ii = tmp("lii");
        std::string l_ok_i = "lioki_" + std::to_string(tmp_id_++);
        line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
        line("  br i1 " + ii + ", label %" + l_ok_i + ", label %" + l_slow + ", !prof !7");
        line(l_ok_i + ":");
        idx = tmp("lui");
        line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
    }
    std::string begp = tmp("lbp"), endp = tmp("lep"), beg = tmp("lb"), end = tmp("le");
    line("  " + begp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecStartOff));
    line("  " + endp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecFinishOff));
    line("  " + beg + " = load ptr, ptr " + begp + ", !tbaa !5");
    line("  " + end + " = load ptr, ptr " + endp + ", !tbaa !5");
    if (!in.proven_inbounds) {
        std::string bi = tmp("lbi"), ei = tmp("lei"), diff = tmp("ldiff"), len = tmp("llen"), inb = tmp("linb");
        line("  " + bi + " = ptrtoint ptr " + beg + " to i64");
        line("  " + ei + " = ptrtoint ptr " + end + " to i64");
        line("  " + diff + " = sub i64 " + ei + ", " + bi);
        line("  " + len + " = lshr i64 " + diff + ", 3");
        line("  " + inb + " = icmp ult i64 " + idx + ", " + len);
        line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
    } else {
        line("  br label %" + l_fast);
    }
    line(l_fast + ":");
    std::string elp = tmp("lelp"), elv = tmp("lelv");
    line("  " + elp + " = getelementptr i64, ptr " + beg + ", i64 " + idx);
    line("  " + elv + " = load i64, ptr " + elp + ", !tbaa !6");
    line("  store i64 " + elv + ", ptr " + slot);
    line("  br label %" + l_done);
    line(l_slow + ":");
    std::string sv = call_helper("jit_get_index", in.operands, "", true, Ty::Unknown, true);
    line("  store i64 " + sv + ", ptr " + slot);
    line("  br label %" + l_done);
    line(l_done + ":");
    std::string raw = tmp("lir");
    line("  " + raw + " = load i64, ptr " + slot);
    vname[vid] = convert_from_boxed(raw, in.type);
    return;
}

void LoweringContext::emit_store_index_case(const Block &b, ValueId vid, const Inst &in) {
    int ua_s = ua_slot_of(in.operands[0]);
    if (ua_s >= 0) {
        auto cit = const_int_arr_global.find(static_cast<uint32_t>(ua_s));
        if (cit != const_int_arr_global.end()) {
            const std::string &gname = cit->second.first;
            const size_t clen = cit->second.second;
            std::string idx = as_i64(in.operands[1]);
            if (in.proven_inbounds && in.type == Ty::Int48) {
                std::string ep = tmp("caep"), v = tmp("cav");
                line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
                line("  " + v + " = load i64, ptr " + ep);
                vname[vid] = v;
                return;
            }
            const std::string slot = "%tmp_i64";
            std::string inb = tmp("cab");
            std::string l_fast = "calf_" + std::to_string(tmp_id_++);
            std::string l_oob = "calo_" + std::to_string(tmp_id_++);
            std::string l_done = "cald_" + std::to_string(tmp_id_++);
            line("  " + inb + " = icmp ult i64 " + idx + ", " + std::to_string(clen));
            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
            line(l_fast + ":");
            std::string ep = tmp("caep"), v = tmp("cav");
            line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
            line("  " + v + " = load i64, ptr " + ep);
            if (in.type == Ty::Int48) {
                line("  store i64 " + v + ", ptr " + slot);
            } else {
                std::string bx = tmp("cabx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
                line("  store i64 " + bx + ", ptr " + slot);
            }
            line("  br label %" + l_done);
            line(l_oob + ":");
            line("  store i64 " + std::to_string(in.type == Ty::Int48 ? 0ULL : nb.none_tag) + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string raw = tmp("calr");
            line("  " + raw + " = load i64, ptr " + slot);
            vname[vid] = (in.type == Ty::Int48) ? raw : convert_from_boxed(raw, in.type);
            return;
        }
        const bool is_boxed_ua = slot_ua_is_boxed[ua_s];
        const bool is_i32_ua = slot_ua_is_i32[ua_s];
        const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
        std::string ss_id = std::to_string(ua_s);
        std::string val = is_boxed_ua ? as_boxed(in.operands[2]) : as_i64(in.operands[2]);
        const bool f2d_inb_st = idx_is_i48 && f.inst(in.operands[1]).op == Op::LoadSlot && f.inst(in.operands[1]).imm_u32 < orig_slots &&
                                slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] > 0 &&
                                slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] <= ua_filled_min_len[ua_s];
        if ((in.proven_inbounds || f2d_inb_st) && idx_is_i48) {
            std::string idx = as_i64(in.operands[1]);
            std::string p = tmp("uap"), ep = tmp("uaep");
            line("  " + p + " = load ptr, ptr %uap_" + ss_id);
            if (is_i32_ua) {
                std::string v32 = tmp("uav32");
                line("  " + v32 + " = trunc i64 " + val + " to i32");
                line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
                line("  store i32 " + v32 + ", ptr " + ep);
            } else {
                line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
                line("  store i64 " + val + ", ptr " + ep);
            }
            if (is_boxed_ua) {
                vname[vid] = convert_from_boxed(val, in.type);
            } else if (in.type == Ty::Int48) {
                vname[vid] = val;
            } else {
                std::string bx = tmp("uasbx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
                vname[vid] = convert_from_boxed(bx, in.type);
            }
            return;
        }
        std::string l_fast = "uasf_" + std::to_string(tmp_id_++);
        std::string l_slow = "uass_" + std::to_string(tmp_id_++);
        std::string l_done = "uasd_" + std::to_string(tmp_id_++);
        std::string idx;
        if (idx_is_i48) {
            idx = as_i64(in.operands[1]);
        } else {
            std::string ib = as_boxed(in.operands[1]);
            std::string cb = tmp("uascb");
            std::string ii = tmp("uasii");
            std::string l_oki = "uasoki_" + std::to_string(tmp_id_++);
            line("  " + cb + " = call i64 @aot_coerce_index_raw(i64 " + ib + ")");
            line("  " + ii + " = call i1 @nb_is_int(i64 " + cb + ")");
            line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_done + ", !prof !7");
            line(l_oki + ":");
            idx = tmp("uasui");
            line("  " + idx + " = call i64 @nb_unbox_int(i64 " + cb + ")");
        }
        std::string p = tmp("uap"), ln = tmp("ual"), inb = tmp("uab");
        std::string l_append = "uasa_" + std::to_string(tmp_id_++);
        const bool skip_inline_append = (ua_filled_min_len[ua_s] > 0);
        line("  " + p + " = load ptr, ptr %uap_" + ss_id);
        line("  " + ln + " = load i64, ptr %ual_" + ss_id);
        line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
        line("  br i1 " + inb + ", label %" + l_fast + ", label %" + (skip_inline_append ? l_slow : l_append) + ", !prof !7");
        line(l_fast + ":");
        std::string ep = tmp("uaep");
        if (is_i32_ua) {
            std::string v32 = tmp("uav32");
            line("  " + v32 + " = trunc i64 " + val + " to i32");
            line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
            line("  store i32 " + v32 + ", ptr " + ep);
        } else {
            line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
            line("  store i64 " + val + ", ptr " + ep);
        }
        line("  br label %" + l_done);
        line(l_append + ":");
        std::string cap0 = tmp("uac0"), eq_ln = tmp("uaeq"), has_rm = tmp("uarm"), can_ap = tmp("uaap");
        std::string l_do_ap = "uasda_" + std::to_string(tmp_id_++);
        line("  " + cap0 + " = load i64, ptr %uac_" + ss_id);
        line("  " + eq_ln + " = icmp eq i64 " + idx + ", " + ln);
        line("  " + has_rm + " = icmp ult i64 " + ln + ", " + cap0);
        line("  " + can_ap + " = and i1 " + eq_ln + ", " + has_rm);
        line("  br i1 " + can_ap + ", label %" + l_do_ap + ", label %" + l_slow + ", !prof !7");
        line(l_do_ap + ":");
        std::string aep = tmp("uaaep"), ln1 = tmp("ualn1");
        if (is_i32_ua) {
            std::string v32 = tmp("uav32");
            line("  " + v32 + " = trunc i64 " + val + " to i32");
            line("  " + aep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + ln);
            line("  store i32 " + v32 + ", ptr " + aep);
        } else {
            line("  " + aep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + ln);
            line("  store i64 " + val + ", ptr " + aep);
        }
        line("  " + ln1 + " = add nuw i64 " + ln + ", 1");
        line("  store i64 " + ln1 + ", ptr %ual_" + ss_id);
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string cap = tmp("uac"), sr = tmp("uasr"), np = tmp("uanp"), nl = tmp("uanl"), nc = tmp("uanc");
        line("  " + cap + " = load i64, ptr %uac_" + ss_id);
        if (is_i32_ua) {
            std::string v32 = tmp("uav32");
            line("  " + v32 + " = trunc i64 " + val + " to i32");
            line(
                "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow32(ptr " + p + ", ptr %uas_" + ss_id + ", i64 " + ln + ", i64 " + cap + ", i64 " +
                idx + ", i32 " + v32 + ") #0"
            );
        } else {
            std::string hole_val = is_boxed_ua ? std::to_string(nb.none_tag) : "-9223372036854775808";
            line(
                "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow(ptr " + p + ", ptr %uas_" + ss_id + ", i64 " + ln + ", i64 " + cap + ", i64 " + idx +
                ", i64 " + val + ", i64 " + hole_val + ") #0"
            );
        }
        line("  " + np + " = extractvalue { ptr, i64, i64 } " + sr + ", 0");
        line("  " + nl + " = extractvalue { ptr, i64, i64 } " + sr + ", 1");
        line("  " + nc + " = extractvalue { ptr, i64, i64 } " + sr + ", 2");
        line("  store ptr " + np + ", ptr %uap_" + ss_id);
        line("  store i64 " + nl + ", ptr %ual_" + ss_id);
        line("  store i64 " + nc + ", ptr %uac_" + ss_id);
        line("  br label %" + l_done);
        line(l_done + ":");
        if (is_boxed_ua) {
            vname[vid] = convert_from_boxed(val, in.type);
        } else if (in.type == Ty::Int48) {
            vname[vid] = val;
        } else {
            std::string bx = tmp("uasbx");
            line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
            vname[vid] = convert_from_boxed(bx, in.type);
        }
        return;
    }
    std::string arr_b = as_boxed(in.operands[0]);
    std::string val_b = as_boxed(in.operands[2]);
    const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
    std::string l_chk_arr = "sia_" + std::to_string(tmp_id_++);
    std::string l_chk_idx = "sii_" + std::to_string(tmp_id_++);
    std::string l_fast = "sif_" + std::to_string(tmp_id_++);
    std::string l_slow = "sis_" + std::to_string(tmp_id_++);
    std::string l_done = "sid_" + std::to_string(tmp_id_++);
    std::string aptr = tmp("sap");
    if (in.proven_array_receiver) {
        line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
        line("  br label %" + l_chk_idx);
    } else {
        std::string ih = tmp("sih");
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + arr_b + ")");
        line("  br i1 " + ih + ", label %" + l_chk_arr + ", label %" + l_slow + ", !prof !7");
        line(l_chk_arr + ":");
        std::string ttp = tmp("sttp"), tt = tmp("stt"), isa = tmp("sisa");
        std::string l_chk_obj = "sico_" + std::to_string(tmp_id_++);
        std::string l_obj_set = "sios_" + std::to_string(tmp_id_++);
        line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
        line("  " + ttp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
        line("  " + isa + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
        line("  br i1 " + isa + ", label %" + l_chk_idx + ", label %" + l_chk_obj + ", !prof !7");
        line(l_chk_obj + ":");
        std::string iso = tmp("siso"), isd = tmp("sisd");
        std::string l_del_set = "sids_" + std::to_string(tmp_id_++);
        std::string l_not_del = "sind_" + std::to_string(tmp_id_++);
        std::string kb = as_boxed(in.operands[1]);
        line("  " + isd + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
        line("  br i1 " + isd + ", label %" + l_del_set + ", label %" + l_not_del);
        line(l_del_set + ":");
        const bool prep_del = f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
        const uint32_t devirt_set = (prep_del && prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32))
                                        ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][1]
                                        : UINT32_MAX;
        (void)emit_delegate_trap_fast(aptr, 1, kb, val_b, l_slow, prep_del, devirt_set);
        line("  br label %" + l_done);
        line(l_not_del + ":");
        line("  " + iso + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
        line("  br i1 " + iso + ", label %" + l_obj_set + ", label %" + l_slow);
        line(l_obj_set + ":");
        std::string osr = tmp("siosr"), osok = tmp("siosok");
        std::string l_os_hit = "siosh_" + std::to_string(tmp_id_++);
        line("  " + osr + " = call i32 @aot_obj_set_raw(ptr %vm, i64 " + arr_b + ", i64 " + kb + ", i64 " + val_b + ")");
        line("  " + osok + " = icmp ne i32 " + osr + ", 0");
        line("  br i1 " + osok + ", label %" + l_os_hit + ", label %" + l_slow + ", !prof !7");
        line(l_os_hit + ":");
        emit_check_bail();
        line("  br label %" + l_done);
    }
    line(l_chk_idx + ":");
    std::string idx;
    if (idx_is_i48) {
        idx = as_i64(in.operands[1]);
    } else {
        std::string ib = as_boxed(in.operands[1]);
        std::string ii = tmp("sii");
        std::string l_ok_i = "sioki_" + std::to_string(tmp_id_++);
        line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
        line("  br i1 " + ii + ", label %" + l_ok_i + ", label %" + l_slow + ", !prof !7");
        line(l_ok_i + ":");
        idx = tmp("sui");
        line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
    }
    std::string begp = tmp("sbp"), endp = tmp("sep"), beg = tmp("sb"), end = tmp("se");
    std::string bi = tmp("sbi"), ei = tmp("sei"), diff = tmp("sdiff"), len = tmp("slen"), inb = tmp("sinb");
    line("  " + begp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecStartOff));
    line("  " + endp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecFinishOff));
    line("  " + beg + " = load ptr, ptr " + begp + ", !tbaa !5");
    line("  " + end + " = load ptr, ptr " + endp + ", !tbaa !5");
    line("  " + bi + " = ptrtoint ptr " + beg + " to i64");
    line("  " + ei + " = ptrtoint ptr " + end + " to i64");
    line("  " + diff + " = sub i64 " + ei + ", " + bi);
    line("  " + len + " = lshr i64 " + diff + ", 3");
    line("  " + inb + " = icmp ult i64 " + idx + ", " + len);
    line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
    line(l_fast + ":");
    std::string elp = tmp("selp");
    line("  " + elp + " = getelementptr i64, ptr " + beg + ", i64 " + idx);
    line("  store i64 " + val_b + ", ptr " + elp + ", !tbaa !6");
    line("  br label %" + l_done);
    line(l_slow + ":");
    call_helper("jit_set_index", in.operands, "", false, Ty::Unknown, true);
    line("  br label %" + l_done);
    line(l_done + ":");
    vname[vid] = convert_from_boxed(val_b, in.type);
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
