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

void LoweringContext::emit_call_method_case(const Block &b, ValueId vid, const Inst &in) {
    const uint32_t midx = in.imm_u32;
    const uint32_t argc = static_cast<uint32_t>(in.imm_int);
    // Inline arr.length() / str.length()
    if (midx == methods.length_method_idx && argc == 0 && in.operands.size() == 1) {
        const Inst &recv_i = f.inst(in.operands[0]);
        if (recv_i.op == Op::LoadSlot && flat2d_adj_map.count(recv_i.imm_u32)) {
            std::string ln = tmp("f2len");
            line("  " + ln + " = load i64, ptr %f2r_" + std::to_string(recv_i.imm_u32));
            vname[vid] = (in.type == Ty::Int48) ? ln : [&]() {
                std::string bx = tmp("f2lbx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                return convert_from_boxed(bx, in.type);
            }();
            return;
        }
        if (recv_i.op == Op::LoadSlot && flat2d_view_map.count(recv_i.imm_u32)) {
            const auto &fi = flat2d_infos[flat2d_view_map[recv_i.imm_u32]];
            std::string rv = tmp("f2vr"), ok = tmp("f2ok"), ln = tmp("f2vln");
            line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(recv_i.imm_u32));
            line("  " + ok + " = icmp sge i64 " + rv + ", 0");
            line("  " + ln + " = select i1 " + ok + ", i64 " + std::to_string(fi.degree) + ", i64 0");
            vname[vid] = (in.type == Ty::Int48) ? ln : [&]() {
                std::string bx = tmp("f2lbx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                return convert_from_boxed(bx, in.type);
            }();
            return;
        }
        if (auto f2lv = flat2d_li_view.find(in.operands[0]); f2lv != flat2d_li_view.end()) {
            const uint32_t vs = f2lv->second;
            const auto &fi = flat2d_infos[flat2d_view_map[vs]];
            std::string rv = tmp("f2vr"), ok = tmp("f2ok"), ln = tmp("f2vln");
            line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(vs));
            line("  " + ok + " = icmp sge i64 " + rv + ", 0");
            line("  " + ln + " = select i1 " + ok + ", i64 " + std::to_string(fi.degree) + ", i64 0");
            vname[vid] = (in.type == Ty::Int48) ? ln : [&]() {
                std::string bx = tmp("f2lbx");
                line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                return convert_from_boxed(bx, in.type);
            }();
            return;
        }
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
        int sp_s = ssplit_slot_of(in.operands[0]);
        if (sp_s >= 0) {
            std::string sp_id = std::to_string(sp_s);
            std::string cnt = tmp("spcnt"), ok = tmp("spok");
            std::string l_fast = "spllf_" + std::to_string(tmp_id_++);
            std::string l_slow = "splls_" + std::to_string(tmp_id_++);
            std::string l_sjoin = "spllj_" + std::to_string(tmp_id_++);
            std::string l_done = "splld_" + std::to_string(tmp_id_++);
            line("  " + cnt + " = load i64, ptr %spc_" + sp_id);
            line("  " + ok + " = icmp sge i64 " + cnt + ", 0");
            line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
            line(l_fast + ":");
            std::string fv = cnt;
            if (in.type != Ty::Int48) {
                fv = tmp("splbx");
                line("  " + fv + " = call i64 @nb_box_int(i64 " + cnt + ")");
            }
            line("  br label %" + l_done);
            line(l_slow + ":");
            std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, in.type, true);
            line("  br label %" + l_sjoin);
            line(l_sjoin + ":");
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string r = tmp("splr");
            line("  " + r + " = phi i64 [ " + fv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
            vname[vid] = r;
            return;
        }
        int ss_s = sstr_slot_of(in.operands[0]);
        if (ss_s >= 0) {
            std::string ss_id = std::to_string(ss_s);
            std::string ln = tmp("ssln"), ok = tmp("ssok");
            std::string l_fast = "sslf_" + std::to_string(tmp_id_++);
            std::string l_slow = "ssls_" + std::to_string(tmp_id_++);
            std::string l_sjoin = "sslj_" + std::to_string(tmp_id_++);
            std::string l_done = "ssld_" + std::to_string(tmp_id_++);
            line("  " + ln + " = load i64, ptr %ssl_" + ss_id);
            line("  " + ok + " = icmp sge i64 " + ln + ", 0");
            line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
            line(l_fast + ":");
            std::string fv = ln;
            if (in.type != Ty::Int48) {
                fv = tmp("sslbx");
                line("  " + fv + " = call i64 @nb_box_int(i64 " + ln + ")");
            }
            line("  br label %" + l_done);
            line(l_slow + ":");
            std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, in.type, true);
            line("  br label %" + l_sjoin);
            line(l_sjoin + ":");
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string r = tmp("sslr");
            line("  " + r + " = phi i64 [ " + fv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
            vname[vid] = r;
            return;
        }
        std::string rb = as_boxed(in.operands[0]);
        const std::string slot = "%tmp_i64";
        std::string ih = tmp("lm_h");
        std::string l_hp = "lmhp_" + std::to_string(tmp_id_++);
        std::string l_arr = "lma_" + std::to_string(tmp_id_++);
        std::string l_str = "lms_" + std::to_string(tmp_id_++);
        std::string l_chk_str = "lmcs_" + std::to_string(tmp_id_++);
        std::string l_slow = "lmf_" + std::to_string(tmp_id_++);
        std::string l_done = "lmd_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
        line(l_hp + ":");
        std::string hp = tmp("lhp"), ttp = tmp("lttp"), tt = tmp("ltt"), ia = tmp("lia");
        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
        line("  " + ttp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp);
        line("  " + ia + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
        line("  br i1 " + ia + ", label %" + l_arr + ", label %" + l_chk_str);
        line(l_arr + ":");
        std::string bp = tmp("abp"), ep = tmp("aep"), bg = tmp("abg"), ed = tmp("aed"), bi = tmp("abi"), ei = tmp("aei"), df = tmp("adf"), ln = tmp("aln"),
                    bx = tmp("abx");
        line("  " + bp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecStartOff));
        line("  " + ep + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
        line("  " + bg + " = load ptr, ptr " + bp);
        line("  " + ed + " = load ptr, ptr " + ep);
        line("  " + bi + " = ptrtoint ptr " + bg + " to i64");
        line("  " + ei + " = ptrtoint ptr " + ed + " to i64");
        line("  " + df + " = sub i64 " + ei + ", " + bi);
        line("  " + ln + " = lshr i64 " + df + ", 3");
        line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
        line("  store i64 " + bx + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_chk_str + ":");
        std::string is_s = tmp("liss");
        line("  " + is_s + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
        line("  br i1 " + is_s + ", label %" + l_str + ", label %" + l_slow);
        line(l_str + ":");
        std::string slp = tmp("slp"), sln = tmp("sln"), sbx = tmp("sbx");
        line("  " + slp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
        line("  " + sln + " = load i64, ptr " + slp);
        line("  " + sbx + " = call i64 @nb_box_int(i64 " + sln + ")");
        line("  store i64 " + sbx + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, Ty::Unknown, true);
        line("  store i64 " + sv + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("lmr");
        line("  " + raw + " = load i64, ptr " + slot);
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    // Inline arr.push(val)
    if (midx == methods.push_idx && argc == 1 && in.operands.size() == 2) {
        const Inst &recv_i = f.inst(in.operands[0]);
        if (recv_i.op == Op::LoadSlot && flat2d_row_map.count(recv_i.imm_u32)) {
            const auto &fi = flat2d_infos[flat2d_row_map[recv_i.imm_u32]];
            std::string id = std::to_string(fi.adj_slot);
            std::string rl = tmp("f2rl"), ep = tmp("f2rep"), rl2 = tmp("f2rl2");
            std::string val = as_i64(in.operands[1]);
            line("  " + rl + " = load i64, ptr %f2rl_" + id);
            if (fi.use_i32) {
                std::string v32 = tmp("f2v32");
                line("  " + v32 + " = trunc i64 " + val + " to i32");
                line("  " + ep + " = getelementptr inbounds [" + std::to_string(fi.degree) + " x i32], ptr %f2t_" + id + ", i64 0, i64 " + rl);
                line("  store i32 " + v32 + ", ptr " + ep);
            } else {
                line("  " + ep + " = getelementptr inbounds [" + std::to_string(fi.degree) + " x i64], ptr %f2t_" + id + ", i64 0, i64 " + rl);
                line("  store i64 " + val + ", ptr " + ep);
            }
            line("  " + rl2 + " = add nuw nsw i64 " + rl + ", 1");
            line("  store i64 " + rl2 + ", ptr %f2rl_" + id);
            vname[vid] = std::to_string(nb.none_tag);
            return;
        }
        if (recv_i.op == Op::LoadSlot && flat2d_adj_map.count(recv_i.imm_u32)) {
            const auto &fi = flat2d_infos[flat2d_adj_map[recv_i.imm_u32]];
            std::string id = std::to_string(fi.adj_slot);
            std::string k_str = std::to_string(fi.degree);
            std::string p = tmp("f2p"), rows = tmp("f2r"), cap = tmp("f2c");
            std::string off = tmp("f2off"), need = tmp("f2nd"), room = tmp("f2rm");
            std::string l_grow = "f2g_" + std::to_string(tmp_id_++);
            std::string l_wr = "f2w_" + std::to_string(tmp_id_++);
            line("  " + p + " = load ptr, ptr %f2p_" + id);
            line("  " + rows + " = load i64, ptr %f2r_" + id);
            line("  " + cap + " = load i64, ptr %f2c_" + id);
            line("  " + off + " = mul nuw nsw i64 " + rows + ", " + k_str);
            line("  " + need + " = add nuw nsw i64 " + off + ", " + k_str);
            line("  " + room + " = icmp ule i64 " + need + ", " + cap);
            line("  br i1 " + room + ", label %" + l_wr + ", label %" + l_grow + ", !prof !7");
            line(l_grow + ":");
            std::string gr = tmp("f2gr"), np = tmp("f2np"), nc = tmp("f2nc");
            line(
                "  " + gr + " = call { ptr, i64 } @aot_f2d_grow(ptr " + p + ", i64 " + cap + ", i64 " + need + ", i64 " + std::to_string(fi.use_i32 ? 4 : 8) +
                ") #0"
            );
            line("  " + np + " = extractvalue { ptr, i64 } " + gr + ", 0");
            line("  " + nc + " = extractvalue { ptr, i64 } " + gr + ", 1");
            line("  store ptr " + np + ", ptr %f2p_" + id);
            line("  store i64 " + nc + ", ptr %f2c_" + id);
            line("  br label %" + l_wr);
            line(l_wr + ":");
            std::string wp = tmp("f2wp"), dstp = tmp("f2dp"), nr = tmp("f2nr");
            line("  " + wp + " = load ptr, ptr %f2p_" + id);
            const char *ety = fi.use_i32 ? "i32" : "i64";
            const int64_t esz = fi.use_i32 ? 4 : 8;
            line("  " + dstp + " = getelementptr inbounds " + ety + ", ptr " + wp + ", i64 " + off);
            line("  call void @llvm.memcpy.p0.p0.i64(ptr " + dstp + ", ptr %f2t_" + id + ", i64 " + std::to_string(fi.degree * esz) + ", i1 false)");
            line("  " + nr + " = add nuw nsw i64 " + rows + ", 1");
            line("  store i64 " + nr + ", ptr %f2r_" + id);
            vname[vid] = std::to_string(nb.none_tag);
            return;
        }
        int ua_s = ua_slot_of(in.operands[0]);
        if (ua_s >= 0) {
            std::string ss_id = std::to_string(ua_s);
            const bool is_i32_ua = slot_ua_is_i32[ua_s];
            std::string val = slot_ua_is_boxed[ua_s] ? as_boxed(in.operands[1]) : as_i64(in.operands[1]);
            std::string p = tmp("uap"), ln = tmp("ual"), cap = tmp("uac"), room = tmp("uarm");
            std::string l_grow = "uapg_" + std::to_string(tmp_id_++);
            std::string l_wr = "uapw_" + std::to_string(tmp_id_++);
            line("  " + p + " = load ptr, ptr %uap_" + ss_id);
            line("  " + ln + " = load i64, ptr %ual_" + ss_id);
            line("  " + cap + " = load i64, ptr %uac_" + ss_id);
            line("  " + room + " = icmp ult i64 " + ln + ", " + cap);
            line("  br i1 " + room + ", label %" + l_wr + ", label %" + l_grow + ", !prof !7");
            line(l_grow + ":");
            std::string need = tmp("uapn"), gr = tmp("uagr"), np = tmp("uanp"), nc = tmp("uanc");
            line("  " + need + " = add i64 " + ln + ", 1");
            line(
                "  " + gr + " = call { ptr, i64 } " + std::string(is_i32_ua ? "@aot_ua_grow32" : "@aot_ua_grow") + "(ptr " + p + ", ptr %uas_" + ss_id +
                ", i64 " + ln + ", i64 " + cap + ", i64 " + need + ") #0"
            );
            line("  " + np + " = extractvalue { ptr, i64 } " + gr + ", 0");
            line("  " + nc + " = extractvalue { ptr, i64 } " + gr + ", 1");
            line("  store ptr " + np + ", ptr %uap_" + ss_id);
            line("  store i64 " + nc + ", ptr %uac_" + ss_id);
            line("  br label %" + l_wr);
            line(l_wr + ":");
            std::string wp = tmp("uawp"), ep = tmp("uaep"), ln1 = tmp("ual1");
            line("  " + wp + " = load ptr, ptr %uap_" + ss_id);
            if (is_i32_ua) {
                std::string v32 = tmp("uav32");
                line("  " + v32 + " = trunc i64 " + val + " to i32");
                line("  " + ep + " = getelementptr inbounds i32, ptr " + wp + ", i64 " + ln);
                line("  store i32 " + v32 + ", ptr " + ep);
            } else {
                line("  " + ep + " = getelementptr inbounds i64, ptr " + wp + ", i64 " + ln);
                line("  store i64 " + val + ", ptr " + ep);
            }
            line("  " + ln1 + " = add i64 " + ln + ", 1");
            line("  store i64 " + ln1 + ", ptr %ual_" + ss_id);
            vname[vid] = std::to_string(nb.none_tag);
            return;
        }
        std::string rb = as_boxed(in.operands[0]);
        std::string vb = as_boxed(in.operands[1]);
        const std::string slot = "%tmp_i64";
        std::string ih = tmp("psh_h");
        std::string l_hp = "pshhp_" + std::to_string(tmp_id_++);
        std::string l_arr = "psha_" + std::to_string(tmp_id_++);
        std::string l_fast = "pshf_" + std::to_string(tmp_id_++);
        std::string l_slow = "pshs_" + std::to_string(tmp_id_++);
        std::string l_done = "pshd_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
        line(l_hp + ":");
        std::string hp = tmp("php"), ttp = tmp("pttp"), tt = tmp("ptt"), is_a = tmp("pisa");
        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
        line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp);
        line("  " + is_a + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
        line("  br i1 " + is_a + ", label %" + l_arr + ", label %" + l_slow);
        line(l_arr + ":");
        std::string fp = tmp("pfp"), cp = tmp("pcp"), fv = tmp("pfv"), cv = tmp("pcv"), room = tmp("prm");
        line("  " + fp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
        line("  " + cp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecCapacityOff));
        line("  " + fv + " = load ptr, ptr " + fp);
        line("  " + cv + " = load ptr, ptr " + cp);
        line("  " + room + " = icmp ult ptr " + fv + ", " + cv);
        line("  br i1 " + room + ", label %" + l_fast + ", label %" + l_slow);
        line(l_fast + ":");
        std::string nfv = tmp("pnfv");
        line("  store i64 " + vb + ", ptr " + fv);
        line("  " + nfv + " = getelementptr inbounds i64, ptr " + fv + ", i64 1");
        line("  store ptr " + nfv + ", ptr " + fp);
        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", true, Ty::Unknown, true);
        line("  store i64 " + sv + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("pshr");
        line("  " + raw + " = load i64, ptr " + slot);
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    // Inline str.char_code_at(i)
    if (midx == methods.char_code_at_idx && argc == 1 && in.operands.size() == 2) {
        int ss_s = sstr_slot_of(in.operands[0]);
        if (ss_s >= 0) {
            std::string ss_id = std::to_string(ss_s);
            std::string ln = tmp("ssln"), is_buf = tmp("ssibuf");
            std::string l_buf = "sscb_" + std::to_string(tmp_id_++);
            std::string l_fast = "sscf_" + std::to_string(tmp_id_++);
            std::string l_oob = "ssco_" + std::to_string(tmp_id_++);
            std::string l_slow = "sscs_" + std::to_string(tmp_id_++);
            std::string l_sjoin = "sscj_" + std::to_string(tmp_id_++);
            std::string l_done = "sscd_" + std::to_string(tmp_id_++);
            line("  " + ln + " = load i64, ptr %ssl_" + ss_id);
            line("  " + is_buf + " = icmp sge i64 " + ln + ", 0");
            line("  br i1 " + is_buf + ", label %" + l_buf + ", label %" + l_slow + ", !prof !7");
            line(l_buf + ":");
            std::string idx;
            if (f.inst(in.operands[1]).type == Ty::Int48) {
                idx = as_i64(in.operands[1]);
            } else {
                std::string ib = as_boxed(in.operands[1]);
                std::string ii = tmp("ssii");
                std::string l_oki = "ssoki_" + std::to_string(tmp_id_++);
                line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_oob + ", !prof !7");
                line(l_oki + ":");
                idx = tmp("ssui");
                line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
            }
            std::string inb = tmp("ssib");
            line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
            line(l_fast + ":");
            std::string bp = tmp("ssbp"), ch = tmp("ssch"), ch64 = tmp("ssch64");
            line("  " + bp + " = getelementptr inbounds i8, ptr %ssb_" + ss_id + ", i64 " + idx);
            line("  " + ch + " = load i8, ptr " + bp);
            line("  " + ch64 + " = zext i8 " + ch + " to i64");
            std::string fv = ch64;
            if (in.type != Ty::Int48) {
                fv = tmp("sscbx");
                line("  " + fv + " = call i64 @nb_box_int(i64 " + ch64 + ")");
            }
            line("  br label %" + l_done);
            line(l_oob + ":");
            std::string oob_v = (in.type == Ty::Int48) ? "-1" : std::to_string(Value::make_int(-1).raw_bits());
            line("  br label %" + l_done);
            line(l_slow + ":");
            std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", true, in.type, true);
            line("  br label %" + l_sjoin);
            line(l_sjoin + ":");
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string r = tmp("sscr");
            line("  " + r + " = phi i64 [ " + fv + ", %" + l_fast + " ], [ " + oob_v + ", %" + l_oob + " ], [ " + sv + ", %" + l_sjoin + " ]");
            vname[vid] = r;
            return;
        }
        std::string rb = as_boxed(in.operands[0]);
        const std::string slot = "%tmp_i64";
        std::string ih = tmp("cca_h");
        std::string l_hp = "ccahp_" + std::to_string(tmp_id_++);
        std::string l_idx = "ccai_" + std::to_string(tmp_id_++);
        std::string l_fast = "ccaf_" + std::to_string(tmp_id_++);
        std::string l_slow = "ccas_" + std::to_string(tmp_id_++);
        std::string l_done = "ccad_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
        line(l_hp + ":");
        std::string hp = tmp("chp"), ttp = tmp("cttp"), tt = tmp("ctt"), is_s = tmp("ciss");
        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
        line("  " + ttp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp);
        line("  " + is_s + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
        line("  br i1 " + is_s + ", label %" + l_idx + ", label %" + l_slow);
        line(l_idx + ":");
        std::string idx;
        if (f.inst(in.operands[1]).type == Ty::Int48) {
            idx = as_i64(in.operands[1]);
        } else {
            std::string ib = as_boxed(in.operands[1]);
            std::string ii = tmp("cii");
            std::string l_oki = "coki_" + std::to_string(tmp_id_++);
            line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
            line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_slow);
            line(l_oki + ":");
            idx = tmp("cui");
            line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
        }
        std::string slp = tmp("cslp"), sln = tmp("csln"), inb = tmp("cinb");
        line("  " + slp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
        line("  " + sln + " = load i64, ptr " + slp);
        line("  " + inb + " = icmp ult i64 " + idx + ", " + sln);
        line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow);
        line(l_fast + ":");
        std::string sdp = tmp("csdp"), sd = tmp("csd"), bp = tmp("cbp"), ch = tmp("cch"), ch64 = tmp("cch64"), bx = tmp("cbx");
        line("  " + sdp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(StringObjDataOff));
        line("  " + sd + " = load ptr, ptr " + sdp);
        line("  " + bp + " = getelementptr i8, ptr " + sd + ", i64 " + idx);
        line("  " + ch + " = load i8, ptr " + bp);
        line("  " + ch64 + " = zext i8 " + ch + " to i64");
        line("  " + bx + " = call i64 @nb_box_int(i64 " + ch64 + ")");
        line("  store i64 " + bx + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", true, Ty::Unknown, true);
        line("  store i64 " + sv + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("ccar");
        line("  " + raw + " = load i64, ptr " + slot);
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    // Inline arr.push(val) fast path when capacity allows
    if (midx == methods.push_idx && argc == 1 && in.operands.size() == 2) {
        std::string rb = as_boxed(in.operands[0]);
        std::string vb = as_boxed(in.operands[1]);
        std::string ih = tmp("ph");
        std::string l_hp = "php_" + std::to_string(tmp_id_++);
        std::string l_cap = "pcap_" + std::to_string(tmp_id_++);
        std::string l_fast = "pfast_" + std::to_string(tmp_id_++);
        std::string l_slow = "pslow_" + std::to_string(tmp_id_++);
        std::string l_done = "pdone_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
        line(l_hp + ":");
        std::string hp = tmp("php"), ttp = tmp("pttp"), tt = tmp("ptt"), ia = tmp("pia");
        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
        line("  " + ttp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp);
        line("  " + ia + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
        line("  br i1 " + ia + ", label %" + l_cap + ", label %" + l_slow);
        line(l_cap + ":");
        std::string ep = tmp("pep"), cp = tmp("pcp"), ed = tmp("ped"), ca = tmp("pca"), room = tmp("proom");
        line("  " + ep + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
        line("  " + cp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecCapacityOff));
        line("  " + ed + " = load ptr, ptr " + ep);
        line("  " + ca + " = load ptr, ptr " + cp);
        line("  " + room + " = icmp ult ptr " + ed + ", " + ca);
        line("  br i1 " + room + ", label %" + l_fast + ", label %" + l_slow);
        line(l_fast + ":");
        std::string ne = tmp("pne");
        line("  store i64 " + vb + ", ptr " + ed);
        line("  " + ne + " = getelementptr i8, ptr " + ed + ", i64 8");
        line("  store ptr " + ne + ", ptr " + ep);
        line("  br label %" + l_done);
        line(l_slow + ":");
        emit_stack_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", false, Ty::Unknown);
        line("  br label %" + l_done);
        line(l_done + ":");
        vname[vid] = std::to_string(nb.none_tag);
        return;
    }
    // fused JSON stringify or parse with unwrap
    if (auto fjit = fused_json_unwrap.find(vid); fjit != fused_json_unwrap.end()) {
        const Inst &pin = f.inst(fjit->second.prod_vid);
        const bool is_str = fjit->second.is_stringify;
        const uint32_t exp_fi = is_str ? json_info.json_stringify_fn_idx : json_info.json_parse_fn_idx;
        if (auto sjit = spec_json_stringify.find(vid); sjit != spec_json_stringify.end()) {
            const SpecJsonStringify &spec = sjit->second;
            std::string recv_b = as_boxed(pin.operands[0]);
            std::string chk = tmp("jsc"), chk_ok = tmp("jsco");
            std::string l_body = "jsbd_" + std::to_string(tmp_id_++);
            std::string l_slow = "jssl_" + std::to_string(tmp_id_++);
            std::string l_sjoin = "jssj_" + std::to_string(tmp_id_++);
            std::string l_done = "jsdn_" + std::to_string(tmp_id_++);
            line("  " + chk + " = call i32 @aot_json_check_stringify_raw(ptr %vm, i64 " + recv_b + ", i32 " + std::to_string(exp_fi) + ")");
            line("  " + chk_ok + " = icmp ne i32 " + chk + ", 0");
            line("  br i1 " + chk_ok + ", label %" + l_body + ", label %" + l_slow + ", !prof !7");
            line(l_body + ":");
            std::string cur = tmp("jscur"), endp = tmp("jsend");
            line("  " + cur + " = getelementptr inbounds [512 x i8], ptr %jsb, i64 0, i64 0");
            line("  " + endp + " = getelementptr inbounds [512 x i8], ptr %jsb, i64 0, i64 512");
            auto emit_put_lit = [&](const std::string &lit) {
                size_t pos = 0;
                while (pos < lit.size()) {
                    const size_t rem = lit.size() - pos;
                    std::string p = tmp("jslp");
                    line("  " + p + " = getelementptr inbounds i8, ptr " + cur + ", i64 " + std::to_string(pos));
                    if (rem >= 8) {
                        uint64_t w = 0;
                        std::memcpy(&w, lit.data() + pos, 8);
                        line("  store i64 " + std::to_string(w) + ", ptr " + p + ", align 1");
                        pos += 8;
                    } else if (rem >= 4) {
                        uint32_t w = 0;
                        std::memcpy(&w, lit.data() + pos, 4);
                        line("  store i32 " + std::to_string(w) + ", ptr " + p + ", align 1");
                        pos += 4;
                    } else if (rem >= 2) {
                        uint16_t w = 0;
                        std::memcpy(&w, lit.data() + pos, 2);
                        line("  store i16 " + std::to_string(w) + ", ptr " + p + ", align 1");
                        pos += 2;
                    } else {
                        uint8_t w = static_cast<uint8_t>(lit[pos]);
                        line("  store i8 " + std::to_string(w) + ", ptr " + p);
                        pos += 1;
                    }
                }
                if (!lit.empty()) {
                    std::string ncur = tmp("jscur");
                    line("  " + ncur + " = getelementptr inbounds i8, ptr " + cur + ", i64 " + std::to_string(lit.size()));
                    cur = ncur;
                }
            };
            auto emit_need_space = [&](size_t need) {
                std::string ci = tmp("jsci"), ei = tmp("jsei"), rm = tmp("jsrm"), ok = tmp("jsok");
                std::string l_ok = "jsok_" + std::to_string(tmp_id_++);
                line("  " + ci + " = ptrtoint ptr " + cur + " to i64");
                line("  " + ei + " = ptrtoint ptr " + endp + " to i64");
                line("  " + rm + " = sub i64 " + ei + ", " + ci);
                line("  " + ok + " = icmp uge i64 " + rm + ", " + std::to_string(need));
                line("  br i1 " + ok + ", label %" + l_ok + ", label %" + l_slow + ", !prof !7");
                line(l_ok + ":");
            };
            for (size_t fi = 0; fi < spec.fields.size(); ++fi) {
                const SpecJsonField &sf = spec.fields[fi];
                std::string prefix = (fi == 0 ? "{\"" : ",\"") + sf.key + "\":";
                emit_need_space(prefix.size() + (sf.kind == SpecJsonField::IntArray ? (sf.arr_elems.size() * 24 + 4) : 28));
                emit_put_lit(prefix);
                if (sf.kind == SpecJsonField::Int) {
                    std::string iv = as_i64(sf.val);
                    std::string ncur = tmp("jscur");
                    line("  " + ncur + " = call ptr @aot_json_buf_put_int(ptr " + cur + ", i64 " + iv + ")");
                    cur = ncur;
                } else if (sf.kind == SpecJsonField::Bool) {
                    std::string bv = as_i1(sf.val);
                    std::string l_t = "jsbt_" + std::to_string(tmp_id_++);
                    std::string l_f = "jsbf_" + std::to_string(tmp_id_++);
                    std::string l_bd = "jsbe_" + std::to_string(tmp_id_++);
                    std::string cbase = cur;
                    std::string ct = tmp("jscbt"), cf = tmp("jscbf");
                    line("  br i1 " + bv + ", label %" + l_t + ", label %" + l_f);
                    line(l_t + ":");
                    cur = cbase;
                    emit_put_lit("true");
                    ct = cur;
                    line("  br label %" + l_bd);
                    line(l_f + ":");
                    cur = cbase;
                    emit_put_lit("false");
                    cf = cur;
                    line("  br label %" + l_bd);
                    line(l_bd + ":");
                    cur = tmp("jscur");
                    line("  " + cur + " = phi ptr [ " + ct + ", %" + l_t + " ], [ " + cf + ", %" + l_f + " ]");
                } else if (sf.kind == SpecJsonField::Str) {
                    std::string sb = as_boxed(sf.val);
                    std::string ncur = tmp("jscur"), sok = tmp("jssok");
                    std::string l_sok = "jsso_" + std::to_string(tmp_id_++);
                    line("  " + ncur + " = call ptr @aot_json_buf_put_str(ptr " + cur + ", ptr " + endp + ", i64 " + sb + ")");
                    line("  " + sok + " = icmp ne ptr " + ncur + ", null");
                    line("  br i1 " + sok + ", label %" + l_sok + ", label %" + l_slow + ", !prof !7");
                    line(l_sok + ":");
                    cur = ncur;
                } else { // IntArray
                    emit_put_lit("[");
                    for (size_t ei = 0; ei < sf.arr_elems.size(); ++ei) {
                        if (ei > 0) {
                            emit_put_lit(",");
                        }
                        std::string iv = as_i64(sf.arr_elems[ei]);
                        std::string ncur = tmp("jscur");
                        line("  " + ncur + " = call ptr @aot_json_buf_put_int(ptr " + cur + ", i64 " + iv + ")");
                        cur = ncur;
                    }
                    emit_put_lit("]");
                }
            }
            emit_need_space(1);
            emit_put_lit("}");
            std::string b0i = tmp("jsb0i"), ci = tmp("jscfi"), slen = tmp("jslen"), sres = tmp("jssrs");
            std::string l_fjoin = "jsfj_" + std::to_string(tmp_id_++);
            line("  " + b0i + " = ptrtoint ptr %jsb to i64");
            line("  " + ci + " = ptrtoint ptr " + cur + " to i64");
            line("  " + slen + " = sub i64 " + ci + ", " + b0i);
            line("  " + sres + " = call i64 @aot_make_string_from_buf(ptr %jsb, i64 " + slen + ")");
            line("  br label %" + l_fjoin);
            line(l_fjoin + ":");
            line("  br label %" + l_done);
            line(l_slow + ":");
            // rebuild skipped object on the cold path
            const Inst &mk = f.inst(spec.mk_vid);
            std::vector<ValueId> mk_ops;
            std::string slow_obj_b;
            std::vector<std::string> slow_obj_vals;
            slow_obj_vals.reserve(mk.operands.size());
            for (size_t fi = 0; fi < spec.fields.size(); ++fi) {
                const SpecJsonField &sf = spec.fields[fi];
                slow_obj_vals.push_back(as_boxed(mk.operands[fi * 2]));
                if (sf.kind == SpecJsonField::IntArray) {
                    std::string arr_b =
                        emit_stack_helper("jit_make_array", sf.arr_elems, ", i32 " + std::to_string(sf.arr_elems.size()), true, Ty::Unknown, true);
                    slow_obj_vals.push_back(arr_b);
                } else {
                    slow_obj_vals.push_back(as_boxed(sf.val));
                }
            }
            // push key value pairs and call jit_make_object_site_aot
            {
                std::string base = tmp("jmsp"), epp = tmp("jmepp");
                line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                for (size_t k = 0; k < slow_obj_vals.size(); ++k) {
                    std::string ep = tmp("jmep");
                    line("  " + ep + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(k));
                    line("  store i64 " + slow_obj_vals[k] + ", ptr " + ep);
                }
                std::string ne = tmp("jmne");
                line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(slow_obj_vals.size()));
                line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  store ptr " + ne + ", ptr " + epp);
                std::string site_name = "@aot_obj_site_" + std::to_string(obj_site_id_++);
                module_globals_.push_back(site_name + " = internal global i8 0, align 1");
                line("  call void @aot_make_object_site(ptr %vm, i32 " + std::to_string(mk.imm_u32) + ", ptr " + site_name + ") #0");
                emit_check_bail();
                std::string rp = tmp("jmrp"), tp = tmp("jmtp");
                line("  " + rp + " = load ptr, ptr " + epp);
                line("  " + tp + " = getelementptr i8, ptr " + rp + ", i64 -8");
                slow_obj_b = tmp("jmobj");
                line("  " + slow_obj_b + " = load i64, ptr " + tp);
                line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            }
            std::string s_fast = tmp("jsfr"), s_ok = tmp("jsfk");
            std::string l_sf = "jssf_" + std::to_string(tmp_id_++);
            std::string l_ss = "jsss_" + std::to_string(tmp_id_++);
            line(
                "  " + s_fast + " = call i64 @aot_json_stringify_unwrap_raw(ptr %vm, i64 " + recv_b + ", i64 " + slow_obj_b + ", i32 " +
                std::to_string(exp_fi) + ")"
            );
            line("  " + s_ok + " = icmp ne i64 " + s_fast + ", -1");
            line("  br i1 " + s_ok + ", label %" + l_sf + ", label %" + l_ss + ", !prof !7");
            line(l_sf + ":");
            line("  store i64 " + s_fast + ", ptr %tmp_i64");
            line("  br label %" + l_sjoin);
            line(l_ss + ":");
            std::string sv;
            {
                std::string base = tmp("hsp"), ep0 = tmp("hep"), ep1 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
                line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
                line("  store i64 " + recv_b + ", ptr " + ep0);
                line("  " + ep1 + " = getelementptr i64, ptr " + base + ", i64 1");
                line("  store i64 " + slow_obj_b + ", ptr " + ep1);
                line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 2");
                line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  store ptr " + ne + ", ptr " + epp);
                line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(pin.imm_u32) + ", i32 1) #0");
                emit_check_bail();
                std::string rpp = tmp("hrpp"), rp = tmp("hrp"), top = tmp("htop"), res0 = tmp("hraw");
                line("  " + rpp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  " + rp + " = load ptr, ptr " + rpp);
                line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
                line("  " + res0 + " = load i64, ptr " + top);
                std::string base2 = tmp("hsp"), ep2 = tmp("hep"), ne2 = tmp("hne");
                line("  " + base2 + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                line("  " + ep2 + " = getelementptr i64, ptr " + base2 + ", i64 0");
                line("  store i64 " + res0 + ", ptr " + ep2);
                line("  " + ne2 + " = getelementptr i64, ptr " + base2 + ", i64 1");
                line("  store ptr " + ne2 + ", ptr " + rpp);
                line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(midx) + ", i32 0) #0");
                emit_check_bail();
                std::string rp2 = tmp("hrp"), top2 = tmp("htop");
                line("  " + rp2 + " = load ptr, ptr " + rpp);
                line("  " + top2 + " = getelementptr i8, ptr " + rp2 + ", i64 -8");
                sv = tmp("hraw");
                line("  " + sv + " = load i64, ptr " + top2);
                line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            }
            line("  store i64 " + sv + ", ptr %tmp_i64");
            line("  br label %" + l_sjoin);
            line(l_sjoin + ":");
            std::string s_res = tmp("jsrs");
            line("  " + s_res + " = load i64, ptr %tmp_i64");
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string raw = tmp("jsur");
            line("  " + raw + " = phi i64 [ " + sres + ", %" + l_fjoin + " ], [ " + s_res + ", %" + l_sjoin + " ]");
            vname[vid] = convert_from_boxed(raw, in.type);
            return;
        }
        if (auto pit = spec_json_parse.find(vid); pit != spec_json_parse.end()) {
            const ScalarJsonParse &ps = pit->second;
            std::string recv_b = as_boxed(pin.operands[0]);
            std::string arg_b = as_boxed(pin.operands[1]);
            std::string ps_s = std::to_string(ps.p_slot);
            std::string chk = tmp("jpc"), cok = tmp("jpco");
            std::string l_try = "jpt_" + std::to_string(tmp_id_++);
            std::string l_ok = "jpo_" + std::to_string(tmp_id_++);
            std::string l_slow = "jps_" + std::to_string(tmp_id_++);
            std::string l_sf = "jpsf_" + std::to_string(tmp_id_++);
            std::string l_ss = "jpss_" + std::to_string(tmp_id_++);
            std::string l_sj = "jpsj_" + std::to_string(tmp_id_++);
            std::string l_done = "jpd_" + std::to_string(tmp_id_++);
            line("  " + chk + " = call i32 @aot_json_check_parse_raw(ptr %vm, i64 " + recv_b + ", i32 " + std::to_string(exp_fi) + ")");
            line("  " + cok + " = icmp ne i32 " + chk + ", 0");
            line("  br i1 " + cok + ", label %" + l_try + ", label %" + l_slow + ", !prof !7");
            line(l_try + ":");
            std::string sc = tmp("jpsc"), scok = tmp("jpsco");
            line(
                "  " + sc + " = call i32 @aot_json_parse_scalar_raw(i64 " + arg_b + ", ptr " + ps.desc_global + ", i32 " + std::to_string(ps.n_fields) +
                ", ptr %jpo_" + ps_s + ")"
            );
            line("  " + scok + " = icmp ne i32 " + sc + ", 0");
            line("  br i1 " + scok + ", label %" + l_ok + ", label %" + l_slow + ", !prof !7");
            line(l_ok + ":");
            line("  store i1 true, ptr %jpok_" + ps_s);
            line("  br label %" + l_done);
            line(l_slow + ":");
            line("  store i1 false, ptr %jpok_" + ps_s);
            std::string jv = tmp("jsu"), jok = tmp("jsok");
            line("  " + jv + " = call i64 @aot_json_parse_unwrap_raw(ptr %vm, i64 " + recv_b + ", i64 " + arg_b + ", i32 " + std::to_string(exp_fi) + ")");
            line("  " + jok + " = icmp ne i64 " + jv + ", -1");
            line("  br i1 " + jok + ", label %" + l_sf + ", label %" + l_ss + ", !prof !7");
            line(l_sf + ":");
            line("  store i64 " + jv + ", ptr %tmp_i64");
            line("  br label %" + l_sj);
            line(l_ss + ":");
            std::string res0 = emit_stack_helper("jit_call_method", pin.operands, ", i32 " + std::to_string(pin.imm_u32) + ", i32 1", true, Ty::Unknown, true);
            std::string base = tmp("hsp"), ep0 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
            line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
            line("  store i64 " + res0 + ", ptr " + ep0);
            line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 1");
            line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  store ptr " + ne + ", ptr " + epp);
            line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(midx) + ", i32 0) #0");
            emit_check_bail();
            std::string rpp = tmp("hrpp"), rp = tmp("hrp"), top = tmp("htop"), sv = tmp("hraw");
            line("  " + rpp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  " + rp + " = load ptr, ptr " + rpp);
            line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
            line("  " + sv + " = load i64, ptr " + top);
            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            line("  store i64 " + sv + ", ptr %tmp_i64");
            line("  br label %" + l_sj);
            line(l_sj + ":");
            std::string sres = tmp("jpsr");
            line("  " + sres + " = load i64, ptr %tmp_i64");
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string raw = tmp("jsur");
            line("  " + raw + " = phi i64 [ " + std::to_string(nb.none_tag) + ", %" + l_ok + " ], [ " + sres + ", %" + l_sj + " ]");
            vname[vid] = convert_from_boxed(raw, in.type);
            return;
        }
        const char *helper = is_str ? "@aot_json_stringify_unwrap_raw" : "@aot_json_parse_unwrap_raw";
        std::string recv_b = as_boxed(pin.operands[0]);
        std::string arg_b = as_boxed(pin.operands[1]);
        std::string jv = tmp("jsu"), jok = tmp("jsok");
        std::string l_fast = "jsuf_" + std::to_string(tmp_id_++);
        std::string l_slow = "jsus_" + std::to_string(tmp_id_++);
        std::string l_sjoin = "jsuj_" + std::to_string(tmp_id_++);
        std::string l_done = "jsud_" + std::to_string(tmp_id_++);
        line("  " + jv + " = call i64 " + std::string(helper) + "(ptr %vm, i64 " + recv_b + ", i64 " + arg_b + ", i32 " + std::to_string(exp_fi) + ")");
        line("  " + jok + " = icmp ne i64 " + jv + ", -1");
        line("  br i1 " + jok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
        line(l_fast + ":");
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string res0 = emit_stack_helper("jit_call_method", pin.operands, ", i32 " + std::to_string(pin.imm_u32) + ", i32 1", true, Ty::Unknown, true);
        std::string base = tmp("hsp"), ep0 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
        line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
        line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
        line("  store i64 " + res0 + ", ptr " + ep0);
        line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 1");
        line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
        line("  store ptr " + ne + ", ptr " + epp);
        line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(midx) + ", i32 0) #0");
        emit_check_bail();
        std::string rpp = tmp("hrpp"), rp = tmp("hrp"), top = tmp("htop"), sv = tmp("hraw");
        line("  " + rpp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
        line("  " + rp + " = load ptr, ptr " + rpp);
        line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
        line("  " + sv + " = load i64, ptr " + top);
        line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
        line("  br label %" + l_sjoin);
        line(l_sjoin + ":");
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("jsur");
        line("  " + raw + " = phi i64 [ " + jv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    // inline Result Ok unwrap
    if (argc == 0 && in.operands.size() == 1 && midx < chunk.strings.size() && chunk.strings[midx] == "unwrap") {
        std::string ob = as_boxed(in.operands[0]);
        std::string uv = tmp("unwv"), ok = tmp("unwok");
        std::string l_fast = "unwf_" + std::to_string(tmp_id_++);
        std::string l_slow = "unws_" + std::to_string(tmp_id_++);
        std::string l_sjoin = "unwj_" + std::to_string(tmp_id_++);
        std::string l_done = "unwd_" + std::to_string(tmp_id_++);
        line("  " + uv + " = call i64 @aot_result_unwrap_raw(ptr %vm, i64 " + ob + ")");
        line("  " + ok + " = icmp ne i64 " + uv + ", -1");
        line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
        line(l_fast + ":");
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string sv = emit_stack_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, Ty::Unknown, true);
        line("  br label %" + l_sjoin);
        line(l_sjoin + ":");
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("unwr");
        line("  " + raw + " = phi i64 [ " + uv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    // Direct fast-path helpers for common string/dict methods
    if (midx == methods.starts_with_idx && argc == 1 && in.operands.size() == 2) {
        // Inline str.starts_with("const_lit") for 1..8 byte literals.
        const Inst &parg = f.inst(in.operands[1]);
        std::string lit;
        bool has_lit = false;
        if (parg.op == Op::LoadConst && parg.imm_u32 < fm.constants.size() && fm.constants[parg.imm_u32].type == Constant::Type::STRING) {
            uint32_t sidx = fm.constants[parg.imm_u32].string_idx;
            if (sidx < chunk.strings.size() && chunk.strings[sidx].size() >= 1 && chunk.strings[sidx].size() <= 8) {
                lit = chunk.strings[sidx];
                has_lit = true;
            }
        }
        if (has_lit) {
            int ss_s = sstr_slot_of(in.operands[0]);
            int sl_s = sslice_slot_of(in.operands[0]);
            if (ss_s >= 0 || sl_s >= 0) {
                const size_t klen = lit.size();
                const std::string slot = "%tmp_i64";
                std::string ln = tmp("swsln"), okb = tmp("swsok");
                std::string l_buf = "swsb_" + std::to_string(tmp_id_++);
                std::string l_cmp = "swsc_" + std::to_string(tmp_id_++);
                std::string l_false = "swsf_" + std::to_string(tmp_id_++);
                std::string l_slow = "swssl_" + std::to_string(tmp_id_++);
                std::string l_done = "swsd_" + std::to_string(tmp_id_++);
                if (ss_s >= 0) {
                    line("  " + ln + " = load i64, ptr %ssl_" + std::to_string(ss_s));
                } else {
                    line("  " + ln + " = load i64, ptr %sll_" + std::to_string(sl_s));
                }
                line("  " + okb + " = icmp sge i64 " + ln + ", 0");
                line("  br i1 " + okb + ", label %" + l_buf + ", label %" + l_slow + ", !prof !7");
                line(l_buf + ":");
                std::string ge = tmp("swsge");
                line("  " + ge + " = icmp uge i64 " + ln + ", " + std::to_string(klen));
                line("  br i1 " + ge + ", label %" + l_cmp + ", label %" + l_false);
                line(l_cmp + ":");
                std::string d;
                if (ss_s >= 0) {
                    d = "%ssb_" + std::to_string(ss_s);
                } else {
                    d = tmp("swsd");
                    line("  " + d + " = load ptr, ptr %slp_" + std::to_string(sl_s));
                }
                std::string acc_eq;
                size_t off = 0;
                while (off < klen) {
                    size_t rem = klen - off;
                    size_t w = (rem >= 8) ? 8 : (rem >= 4) ? 4 : (rem >= 2) ? 2 : 1;
                    uint64_t expected = 0;
                    for (size_t bi = 0; bi < w; ++bi) {
                        expected |= static_cast<uint64_t>(static_cast<uint8_t>(lit[off + bi])) << (bi * 8);
                    }
                    const char *ity = (w == 8) ? "i64" : (w == 4) ? "i32" : (w == 2) ? "i16" : "i8";
                    std::string ptr_off = d;
                    if (off > 0) {
                        ptr_off = tmp("swspo");
                        line("  " + ptr_off + " = getelementptr inbounds i8, ptr " + d + ", i64 " + std::to_string(off));
                    }
                    std::string lv = tmp("swslv"), eq = tmp("swseq");
                    line("  " + lv + " = load " + std::string(ity) + ", ptr " + ptr_off + ", align 1");
                    line("  " + eq + " = icmp eq " + std::string(ity) + " " + lv + ", " + std::to_string(expected));
                    if (acc_eq.empty()) {
                        acc_eq = eq;
                    } else {
                        std::string na = tmp("swsa");
                        line("  " + na + " = and i1 " + acc_eq + ", " + eq);
                        acc_eq = na;
                    }
                    off += w;
                }
                std::string bx = tmp("swsbx");
                line("  " + bx + " = call i64 @nb_box_bool(i1 " + acc_eq + ")");
                line("  store i64 " + bx + ", ptr " + slot);
                line("  br label %" + l_done);
                line(l_false + ":");
                line("  store i64 " + std::to_string(Value::make_bool(false).raw_bits()) + ", ptr " + slot);
                line("  br label %" + l_done);
                line(l_slow + ":");
                std::string sv = emit_stack_helper("jit_method_starts_with", in.operands, "", true, Ty::Unknown, true);
                line("  store i64 " + sv + ", ptr " + slot);
                line("  br label %" + l_done);
                line(l_done + ":");
                std::string raw = tmp("swsr");
                line("  " + raw + " = load i64, ptr " + slot);
                vname[vid] = convert_from_boxed(raw, in.type);
                return;
            }
            std::string rb = as_boxed(in.operands[0]);
            const size_t klen = lit.size();
            const std::string slot = "%tmp_i64";
            std::string ih = tmp("swh");
            std::string l_hp = "swhp_" + std::to_string(tmp_id_++);
            std::string l_str = "sws_" + std::to_string(tmp_id_++);
            std::string l_cmp = "swc_" + std::to_string(tmp_id_++);
            std::string l_false = "swf_" + std::to_string(tmp_id_++);
            std::string l_slow = "swsl_" + std::to_string(tmp_id_++);
            std::string l_done = "swd_" + std::to_string(tmp_id_++);
            line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
            line(l_hp + ":");
            std::string hp = tmp("swhp"), ttp = tmp("swttp"), tt = tmp("swtt"), iss = tmp("swis");
            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
            line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
            line("  " + iss + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
            line("  br i1 " + iss + ", label %" + l_str + ", label %" + l_slow + ", !prof !7");
            line(l_str + ":");
            std::string lp = tmp("swlp"), ln = tmp("swln"), ge = tmp("swge");
            line("  " + lp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
            line("  " + ln + " = load i64, ptr " + lp + ", !tbaa !5");
            line("  " + ge + " = icmp uge i64 " + ln + ", " + std::to_string(klen));
            line("  br i1 " + ge + ", label %" + l_cmp + ", label %" + l_false);
            line(l_cmp + ":");
            std::string dp = tmp("swdp"), d = tmp("swd");
            line("  " + dp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(StringObjDataOff));
            line("  " + d + " = load ptr, ptr " + dp + ", !tbaa !5");
            // compare fixed-size chunks within bounds
            std::string acc_eq;
            size_t off = 0;
            while (off < klen) {
                size_t rem = klen - off;
                size_t w = (rem >= 8) ? 8 : (rem >= 4) ? 4 : (rem >= 2) ? 2 : 1;
                uint64_t expected = 0;
                for (size_t bi = 0; bi < w; ++bi) {
                    expected |= static_cast<uint64_t>(static_cast<uint8_t>(lit[off + bi])) << (bi * 8);
                }
                const char *ity = (w == 8) ? "i64" : (w == 4) ? "i32" : (w == 2) ? "i16" : "i8";
                std::string ptr_off = d;
                if (off > 0) {
                    ptr_off = tmp("swpo");
                    line("  " + ptr_off + " = getelementptr inbounds i8, ptr " + d + ", i64 " + std::to_string(off));
                }
                std::string lv = tmp("swlv"), eq = tmp("sweq");
                line("  " + lv + " = load " + std::string(ity) + ", ptr " + ptr_off + ", align 1");
                line("  " + eq + " = icmp eq " + std::string(ity) + " " + lv + ", " + std::to_string(expected));
                if (acc_eq.empty()) {
                    acc_eq = eq;
                } else {
                    std::string na = tmp("swa");
                    line("  " + na + " = and i1 " + acc_eq + ", " + eq);
                    acc_eq = na;
                }
                off += w;
            }
            std::string bx = tmp("swbx");
            line("  " + bx + " = call i64 @nb_box_bool(i1 " + acc_eq + ")");
            line("  store i64 " + bx + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_false + ":");
            line("  store i64 " + std::to_string(Value::make_bool(false).raw_bits()) + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_slow + ":");
            std::string sv = emit_stack_helper("jit_method_starts_with", in.operands, "", true, Ty::Unknown, true);
            line("  store i64 " + sv + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string raw = tmp("swr");
            line("  " + raw + " = load i64, ptr " + slot);
            vname[vid] = convert_from_boxed(raw, in.type);
            return;
        }
        vname[vid] = emit_stack_helper("jit_method_starts_with", in.operands, "", true, in.type);
        return;
    }
    if (midx == methods.substr_idx && (argc == 1 || argc == 2) && in.operands.size() == argc + 1) {
        vname[vid] = emit_stack_helper("jit_method_substr", in.operands, ", i32 " + std::to_string(argc), true, in.type);
        return;
    }
    if (midx == methods.split_idx && argc == 1 && in.operands.size() == 2) {
        auto spit = split_stack_slot.find(vid);
        if (spit != split_stack_slot.end()) {
            int ss_s = sstr_slot_of(in.operands[0]);
            const Inst &darg = f.inst(in.operands[1]);
            if (ss_s >= 0 && darg.op == Op::LoadConst && darg.imm_u32 < fm.constants.size() && fm.constants[darg.imm_u32].type == Constant::Type::STRING) {
                uint32_t dsidx = fm.constants[darg.imm_u32].string_idx;
                if (dsidx < chunk.strings.size() && chunk.strings[dsidx].size() == 1) {
                    uint8_t delim = static_cast<uint8_t>(chunk.strings[dsidx][0]);
                    std::string ss_id = std::to_string(ss_s);
                    std::string sp_id = std::to_string(spit->second);
                    std::string ln = tmp("spsln"), ok = tmp("spsok");
                    std::string l_fast = "spsf_" + std::to_string(tmp_id_++);
                    std::string l_slow = "spss_" + std::to_string(tmp_id_++);
                    std::string l_done = "spsd_" + std::to_string(tmp_id_++);
                    line("  " + ln + " = load i64, ptr %ssl_" + ss_id);
                    line("  " + ok + " = icmp sge i64 " + ln + ", 0");
                    line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                    line(l_fast + ":");
                    std::string cnt = tmp("spcnt"), cntok = tmp("spcntok");
                    line(
                        "  " + cnt + " = call i64 @aot_split_1char_to_slices(ptr %ssb_" + ss_id + ", i64 " + ln + ", i8 " + std::to_string(delim) +
                        ", ptr %spp_" + sp_id + ", ptr %spl_" + sp_id + ", i64 32)"
                    );
                    line("  store i64 " + cnt + ", ptr %spc_" + sp_id);
                    line("  " + cntok + " = icmp sge i64 " + cnt + ", 0");
                    line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %tmp_i64");
                    line("  br i1 " + cntok + ", label %" + l_done + ", label %" + l_slow + ", !prof !7");
                    line(l_slow + ":");
                    line("  store i64 -1, ptr %spc_" + sp_id);
                    std::string sv = emit_stack_helper("jit_method_split", in.operands, "", true, Ty::Unknown, true);
                    line("  store i64 " + sv + ", ptr %tmp_i64");
                    line("  br label %" + l_done);
                    line(l_done + ":");
                    std::string raw = tmp("spsr");
                    line("  " + raw + " = load i64, ptr %tmp_i64");
                    vname[vid] = raw;
                    return;
                }
            }
        }
        vname[vid] = emit_stack_helper("jit_method_split", in.operands, "", true, in.type);
        return;
    }
    if (midx == methods.has_key_idx && argc == 1 && in.operands.size() == 2) {
        std::string ob = as_boxed(in.operands[0]);
        std::string kb = as_boxed(in.operands[1]);
        std::string ih = tmp("hkih"), hp = tmp("hkhp"), ttp = tmp("hkttp"), tt = tmp("hktt"), isd = tmp("hkisd");
        std::string l_hp = "hkhp_" + std::to_string(tmp_id_++);
        std::string l_del = "hkdel_" + std::to_string(tmp_id_++);
        std::string l_djoin = "hkdj_" + std::to_string(tmp_id_++);
        std::string l_obj = "hkobj_" + std::to_string(tmp_id_++);
        std::string l_fast = "hkf_" + std::to_string(tmp_id_++);
        std::string l_fjoin = "hkfj_" + std::to_string(tmp_id_++);
        std::string l_slow = "hks_" + std::to_string(tmp_id_++);
        std::string l_sjoin = "hkj_" + std::to_string(tmp_id_++);
        std::string l_done = "hkd_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + ob + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_obj + ", !prof !7");
        line(l_hp + ":");
        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + ob + ")");
        line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
        line("  " + isd + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
        line("  br i1 " + isd + ", label %" + l_del + ", label %" + l_obj);
        line(l_del + ":");
        const bool prep_del = f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
        const uint32_t devirt_has = (prep_del && prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32))
                                        ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][2]
                                        : UINT32_MAX;
        std::string dv = emit_delegate_trap_fast(hp, 2, kb, std::to_string(nb.none_tag), l_slow, prep_del, devirt_has);
        line("  br label %" + l_djoin);
        line(l_djoin + ":");
        line("  br label %" + l_done);
        line(l_obj + ":");
        std::string hr = tmp("hkr"), ok = tmp("hkok");
        line("  " + hr + " = call i32 @aot_obj_has_key_raw(ptr %vm, i64 " + ob + ", i64 " + kb + ")");
        line("  " + ok + " = icmp sge i32 " + hr + ", 0");
        line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
        line(l_fast + ":");
        emit_check_bail();
        std::string b1 = tmp("hkb1"), bx = tmp("hkbx");
        line("  " + b1 + " = icmp ne i32 " + hr + ", 0");
        line("  " + bx + " = call i64 @nb_box_bool(i1 " + b1 + ")");
        line("  br label %" + l_fjoin);
        line(l_fjoin + ":");
        line("  br label %" + l_done);
        line(l_slow + ":");
        std::string sv = emit_stack_helper("jit_method_has_key", in.operands, "", true, Ty::Unknown, true);
        line("  br label %" + l_sjoin);
        line(l_sjoin + ":");
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("hkrw");
        line("  " + raw + " = phi i64 [ " + dv + ", %" + l_djoin + " ], [ " + bx + ", %" + l_fjoin + " ], [ " + sv + ", %" + l_sjoin + " ]");
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    // inline leaf class method calls by checking the instance layout
    if (argc == 0 && in.operands.size() == 1) {
        auto lmit = leaf_methods_by_name.find(midx);
        if (lmit != leaf_methods_by_name.end() && !lmit->second.empty()) {
            const auto &cands = lmit->second;
            std::string rb = as_boxed(in.operands[0]);
            const std::string slot = "%tmp_i64";
            std::string ih = tmp("cmh");
            std::string l_hp = "cmhp_" + std::to_string(tmp_id_++);
            std::string l_disp = "cmdp_" + std::to_string(tmp_id_++);
            std::string l_ic = "cmic_" + std::to_string(tmp_id_++);
            std::string l_h0 = "cmh0_" + std::to_string(tmp_id_++);
            std::string l_h1 = "cmh1_" + std::to_string(tmp_id_++);
            std::string l_sw = "cmsw_" + std::to_string(tmp_id_++);
            std::string l_slow = "cmsl_" + std::to_string(tmp_id_++);
            std::string l_done = "cmdn_" + std::to_string(tmp_id_++);
            std::vector<std::string> g_lays, clbls, cset_lbls;
            g_lays.reserve(cands.size());
            clbls.reserve(cands.size());
            cset_lbls.reserve(cands.size());
            for (size_t ci = 0; ci < cands.size(); ++ci) {
                uint64_t csid = obj_site_id_++;
                std::string gl = "@aot_cm_lay_" + std::to_string(csid);
                module_globals_.push_back(gl + " = internal global ptr null, align 8");
                g_lays.push_back(gl);
                clbls.push_back("cmlf_" + std::to_string(tmp_id_++));
                cset_lbls.push_back("cmst_" + std::to_string(tmp_id_++));
            }
            line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
            line(l_hp + ":");
            std::string inst = tmp("cmi"), ttp = tmp("cmttp"), tt = tmp("cmtt"), is_ci = tmp("cmci");
            line("  " + inst + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
            line("  " + ttp + " = getelementptr inbounds i8, ptr " + inst + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
            line("  " + is_ci + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::ClassInstance)));
            line("  br i1 " + is_ci + ", label %" + l_disp + ", label %" + l_slow + ", !prof !7");
            line(l_disp + ":");
            std::string lp = tmp("cmlp"), lay = tmp("cmlay");
            line("  " + lp + " = getelementptr inbounds i8, ptr " + inst + ", i64 " + std::to_string(ClassInstanceLayoutOff));
            line("  " + lay + " = load ptr, ptr " + lp + ", !tbaa !5");
            // check cached layouts first
            for (size_t ci = 0; ci < cands.size(); ++ci) {
                std::string glv = tmp("cmgl"), gcmp = tmp("cmgc");
                const bool is_last = (ci + 1 == cands.size());
                std::string l_next = !is_last ? ("cmnx_" + std::to_string(tmp_id_++)) : l_ic;
                line("  " + glv + " = load ptr, ptr " + g_lays[ci] + ", !tbaa !4");
                line("  " + gcmp + " = icmp eq ptr " + lay + ", " + glv);
                line("  br i1 " + gcmp + ", label %" + clbls[ci] + ", label %" + l_next + (is_last ? ", !prof !7" : ""));
                if (!is_last) {
                    line(l_next + ":");
                }
            }
            // fall back to the class method IC on a cache miss
            line(l_ic + ":");
            std::string icdp = tmp("cmidp"), icd = tmp("cmid");
            std::string ic = tmp("cmice"), l0p = tmp("cml0p"), l0 = tmp("cml0"), m0 = tmp("cmm0");
            line("  " + icdp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMClassMethodICDataOff));
            line("  " + icd + " = load ptr, ptr " + icdp + ", !tbaa !4");
            line("  " + ic + " = getelementptr inbounds i8, ptr " + icd + ", i64 " + std::to_string(static_cast<int64_t>(midx) * kCMICSize));
            line("  " + l0p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICLayout0Off));
            line("  " + l0 + " = load ptr, ptr " + l0p + ", !tbaa !4");
            line("  " + m0 + " = icmp eq ptr " + lay + ", " + l0);
            line("  br i1 " + m0 + ", label %" + l_h0 + ", label %" + l_h1);
            line(l_h0 + ":");
            std::string f0p = tmp("cmf0p"), f0 = tmp("cmf0");
            line("  " + f0p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICFuncIdx0Off));
            line("  " + f0 + " = load i32, ptr " + f0p + ", !tbaa !4");
            line("  br label %" + l_sw);
            line(l_h1 + ":");
            std::string l1p = tmp("cml1p"), l1 = tmp("cml1"), m1 = tmp("cmm1"), l_h1ok = "cmh1ok_" + std::to_string(tmp_id_++);
            line("  " + l1p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICLayout1Off));
            line("  " + l1 + " = load ptr, ptr " + l1p + ", !tbaa !4");
            line("  " + m1 + " = icmp eq ptr " + lay + ", " + l1);
            line("  br i1 " + m1 + ", label %" + l_h1ok + ", label %" + l_slow);
            line(l_h1ok + ":");
            std::string f1p = tmp("cmf1p"), f1 = tmp("cmf1");
            line("  " + f1p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICFuncIdx1Off));
            line("  " + f1 + " = load i32, ptr " + f1p + ", !tbaa !4");
            line("  br label %" + l_sw);
            line(l_sw + ":");
            std::string fidx_phi = tmp("cmfi");
            line("  " + fidx_phi + " = phi i32 [ " + f0 + ", %" + l_h0 + " ], [ " + f1 + ", %" + l_h1ok + " ]");
            std::string sw = "  switch i32 " + fidx_phi + ", label %" + l_slow + " [";
            for (size_t ci = 0; ci < cands.size(); ++ci) {
                sw += " i32 " + std::to_string(cands[ci].func_index) + ", label %" + cset_lbls[ci];
            }
            sw += " ]";
            line(sw);
            for (size_t ci = 0; ci < cands.size(); ++ci) {
                line(cset_lbls[ci] + ":");
                std::string cur_gl = tmp("cmcg"), is_null = tmp("cmcn");
                std::string l_wr = "cmwr_" + std::to_string(tmp_id_++);
                line("  " + cur_gl + " = load ptr, ptr " + g_lays[ci] + ", !tbaa !4");
                line("  " + is_null + " = icmp eq ptr " + cur_gl + ", null");
                line("  br i1 " + is_null + ", label %" + l_wr + ", label %" + clbls[ci]);
                line(l_wr + ":");
                line("  store ptr " + lay + ", ptr " + g_lays[ci] + ", !tbaa !4");
                if (!cands[ci].aos_symbol.empty()) {
                    line("  store ptr " + lay + ", ptr @" + cands[ci].symbol + "_lay, !tbaa !4");
                }
                line("  br label %" + clbls[ci]);
                line(clbls[ci] + ":");
                std::string lr = tmp("cmlr"), ok = tmp("cmok"), l_ok = "cmlok_" + std::to_string(tmp_id_++);
                line("  " + lr + " = call i64 @" + cands[ci].symbol + "(ptr %vm, ptr " + inst + ")");
                line("  " + ok + " = icmp ne i64 " + lr + ", -1");
                line("  br i1 " + ok + ", label %" + l_ok + ", label %" + l_slow + ", !prof !7");
                line(l_ok + ":");
                line("  store i64 " + lr + ", ptr " + slot);
                line("  br label %" + l_done);
            }
            line(l_slow + ":");
            std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, Ty::Unknown, true);
            line("  store i64 " + sv + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string raw = tmp("cmr");
            line("  " + raw + " = load i64, ptr " + slot);
            vname[vid] = convert_from_boxed(raw, in.type);
            return;
        }
    }
    vname[vid] = emit_stack_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 " + std::to_string(argc), true, in.type);
    return;
}

void LoweringContext::emit_call_case(const Block &b, ValueId vid, const Inst &in) {
    const uint32_t argc = in.imm_u32;
    const uint32_t callee_lbl = static_cast<uint32_t>(in.imm_int);
    if (argc == 1 && in.operands.size() == 2) {
        const Inst &cin = f.inst(in.operands[0]);
        if (cin.op == Op::LoadGlobal && methods.typeof_idx != UINT32_MAX && cin.imm_u32 == methods.typeof_idx) {
            vname[vid] = emit_stack_helper("jit_call_typeof", {in.operands[1]}, "", true, in.type);
            return;
        }
        if (cin.op == Op::LoadGlobal && methods.to_number_idx != UINT32_MAX && cin.imm_u32 == methods.to_number_idx) {
            vname[vid] = emit_stack_helper("jit_call_to_number", {in.operands[1]}, "", true, in.type);
            return;
        }
    }
    // Direct call to an unshadowable global builtin via its C thunk.
    if (!in.operands.empty() && in.operands.size() == argc + 1 && methods.frozen_global_builtins) {
        const Inst &cin = f.inst(in.operands[0]);
        if (cin.op == Op::LoadGlobal) {
            auto bit = methods.frozen_global_builtins->find(cin.imm_u32);
            if (bit != methods.frozen_global_builtins->end()) {
                std::string thunk = bit->second;
                const bool minimal_print = minimal_entry_ && thunk == "nari_aot_bg_builtin_print";
                if (minimal_print) {
                    thunk = debug_codegen_ ? "nari_aot_bg_builtin_print_debug" : "nari_aot_bg_builtin_print_min";
                }
                direct_builtin_decls_.insert(thunk);
                std::string base;
                std::string saved_sb = "%sb_idx";
                if (fast_no_stack || lazy_1slot_gc) {
                    std::string bgp = tmp("bbgp"), edp = tmp("bedp"), bg = tmp("bbg"), ed = tmp("bed");
                    std::string bgi = tmp("bbgi"), edi = tmp("bedi"), df = tmp("bdf");
                    line("  " + bgp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackStartOff));
                    line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                    line("  " + bg + " = load ptr, ptr " + bgp);
                    line("  " + ed + " = load ptr, ptr " + edp);
                    line("  " + bgi + " = ptrtoint ptr " + bg + " to i64");
                    line("  " + edi + " = ptrtoint ptr " + ed + " to i64");
                    line("  " + df + " = sub i64 " + edi + ", " + bgi);
                    saved_sb = tmp("bsb");
                    line("  " + saved_sb + " = lshr i64 " + df + ", 3");
                    base = ed;
                } else {
                    base = tmp("bsp");
                    line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                }
                for (uint32_t a = 0; a < argc; ++a) {
                    std::string bv = as_boxed(in.operands[1 + a]);
                    std::string ep = tmp("bap");
                    line("  " + ep + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(a));
                    line("  store i64 " + bv + ", ptr " + ep);
                }
                if (argc > 0 && !minimal_print) {
                    std::string nend = tmp("bne");
                    std::string epp = tmp("bepp");
                    line("  " + nend + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(argc));
                    line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                    line("  store ptr " + nend + ", ptr " + epp);
                }
                std::string raw = tmp("braw");
                if (minimal_print) {
                    line("  " + raw + " = call i64 @" + thunk + "(ptr null, ptr " + base + ", i64 " + std::to_string(argc) + ", ptr null)");
                } else {
                    const char *helper = thunk == "nari_aot_bg_builtin_panic" ? "aot_call_builtin_throw" : "aot_call_builtin";
                    line(
                        "  " + raw + " = call i64 @" + std::string(helper) + "(ptr %vm, ptr @" + thunk + ", ptr " + base + ", i64 " + std::to_string(argc) + ")"
                    );
                    emit_check_bail();
                }
                line(
                    "  call ptr @vm_reset_stack_end(ptr %vm, i64 " + saved_sb + ", i64 " + std::to_string((fast_no_stack || lazy_1slot_gc) ? 0 : num_slots) +
                    ")"
                );
                vname[vid] = convert_from_boxed(raw, in.type);
                return;
            }
        }
    }
    // direct fast call to immutable global functions
    if (!in.operands.empty() && in.operands.size() == argc + 1) {
        const Inst &cin = f.inst(in.operands[0]);
        if (cin.op == Op::LoadGlobal) {
            auto fit = immutable_global_funcs.find(cin.imm_u32);
            if (fit != immutable_global_funcs.end() && fast_call_funcs.count(fit->second) && fit->second < chunk.functions.size() &&
                chunk.functions[fit->second].param_count == argc) {
                const uint32_t target_idx = fit->second;
                const bool pass_raw_i48 = int48_param_fast_funcs.count(target_idx) > 0;
                const std::string slot = "%tmp_i64";
                std::string dp = tmp("fcdp"), d0 = tmp("fcd0"), dok = tmp("fcdok");
                std::string l_chk_args = "fcca_" + std::to_string(tmp_id_++);
                std::string l_fast = "fcf_" + std::to_string(tmp_id_++);
                std::string l_slow = "fcs_" + std::to_string(tmp_id_++);
                std::string l_done = "fcd_" + std::to_string(tmp_id_++);
                line("  " + dp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
                line("  " + d0 + " = load i32, ptr " + dp);
                line("  " + dok + " = icmp ult i32 " + d0 + ", 512");
                line("  br i1 " + dok + ", label %" + l_chk_args + ", label %" + l_slow + ", !prof !7");
                line(l_chk_args + ":");
                std::vector<std::string> fast_args;
                fast_args.reserve(argc);
                for (uint32_t a = 0; a < argc; ++a) {
                    ValueId arg_v = in.operands[1 + a];
                    if (!pass_raw_i48) {
                        fast_args.push_back(as_boxed(arg_v));
                    } else if (f.inst(arg_v).type == Ty::Int48) {
                        fast_args.push_back(as_i64(arg_v));
                    } else {
                        std::string ab = as_boxed(arg_v);
                        std::string ii = tmp("fcii");
                        std::string l_aok = "fcaok_" + std::to_string(tmp_id_++);
                        line("  " + ii + " = call i1 @nb_is_int(i64 " + ab + ")");
                        line("  br i1 " + ii + ", label %" + l_aok + ", label %" + l_slow + ", !prof !7");
                        line(l_aok + ":");
                        std::string ui = tmp("fcui");
                        line("  " + ui + " = call i64 @nb_unbox_int(i64 " + ab + ")");
                        fast_args.push_back(ui);
                    }
                }
                line("  br label %" + l_fast);
                line(l_fast + ":");
                std::string d1 = tmp("fcd1"), rv = tmp("fcrv");
                line("  " + d1 + " = add i32 " + d0 + ", 1");
                line("  store i32 " + d1 + ", ptr " + dp);
                called_fast_funcs_[target_idx] = argc;
                std::string call_str = "  " + rv + " = call fastcc i64 @nari_aot_fast_" + std::to_string(target_idx) + "(ptr %vm";
                for (uint32_t a = 0; a < argc; ++a) {
                    call_str += ", i64 " + fast_args[a];
                }
                call_str += ")";
                line(call_str);
                line("  store i32 " + d0 + ", ptr " + dp);
                emit_check_bail();
                line("  store i64 " + rv + ", ptr " + slot);
                line("  br label %" + l_done);
                line(l_slow + ":");
                {
                    std::string call_args;
                    for (uint32_t a = 0; a < 6; ++a) {
                        call_args += ", i64 ";
                        if (a < argc) {
                            call_args += as_boxed(in.operands[1 + a]);
                        } else {
                            call_args += std::to_string(nb.none_tag);
                        }
                    }
                    std::string sv = tmp("fslow");
                    line(
                        "  " + sv + " = call i64 @aot_call_user_slow(ptr %vm, i32 " + std::to_string(target_idx) + ", i32 " + std::to_string(argc) + call_args +
                        ")"
                    );
                    emit_check_bail();
                    line("  store i64 " + sv + ", ptr " + slot);
                }
                line("  br label %" + l_done);
                line(l_done + ":");
                std::string raw = tmp("fcr");
                line("  " + raw + " = load i64, ptr " + slot);
                vname[vid] = convert_from_boxed(raw, in.type);
                return;
            }
        }
    }
    // fast register path for 3-arg delegates
    if (argc == 3 && in.operands.size() == 4) {
        std::string cb = as_boxed(in.operands[0]);
        std::string a0 = as_boxed(in.operands[1]);
        std::string a1 = as_boxed(in.operands[2]);
        std::string a2 = as_boxed(in.operands[3]);
        std::string cih = tmp("cdih"), chp = tmp("cdhp"), ctp = tmp("cdtp"), ctt = tmp("cdtt"), cid = tmp("cdid");
        std::string dv = tmp("cdv"), dok = tmp("cdok");
        std::string l_chk = "cdc_" + std::to_string(tmp_id_++);
        std::string l_call = "cdf_" + std::to_string(tmp_id_++);
        std::string l_hit = "cdh_" + std::to_string(tmp_id_++);
        std::string l_slow = "cds_" + std::to_string(tmp_id_++);
        std::string l_sjoin = "cdj_" + std::to_string(tmp_id_++);
        std::string l_done = "cdd_" + std::to_string(tmp_id_++);
        line("  " + cih + " = call i1 @nb_is_heap(i64 " + cb + ")");
        line("  br i1 " + cih + ", label %" + l_chk + ", label %" + l_slow + ", !prof !7");
        line(l_chk + ":");
        line("  " + chp + " = call ptr @nb_heap_ptr(i64 " + cb + ")");
        line("  " + ctp + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + ctt + " = load i8, ptr " + ctp + ", !tbaa !5");
        line("  " + cid + " = icmp eq i8 " + ctt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
        line("  br i1 " + cid + ", label %" + l_call + ", label %" + l_slow);
        line(l_call + ":");
        const bool prep_del = f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
        if (prep_del) {
            // inline prepared 3-arg delegate call with a stack ArrayObj
            std::string fnp = tmp("dc3fp"), fn = tmp("dc3fn"), fn_ok = tmp("dc3fno");
            std::string nep = tmp("dc3np"), ne = tmp("dc3ne"), ne_ok = tmp("dc3neo");
            std::string h0 = tmp("dc3h0"), h1 = tmp("dc3h1"), h2 = tmp("dc3h2");
            std::string h01 = tmp("dc3h01"), h012 = tmp("dc3h012"), noh = tmp("dc3nh");
            std::string gbp = tmp("dc3gbp"), gbv = tmp("dc3gbv"), gb_ok = tmp("dc3gbo");
            std::string dpp = tmp("dc3dpp"), dpv = tmp("dc3dpv"), dp_ok = tmp("dc3dpo");
            std::string ok1 = tmp("dc3o1"), ok2 = tmp("dc3o2"), ok3 = tmp("dc3o3"), ok4 = tmp("dc3o4");
            std::string l_inl = "dc3i_" + std::to_string(tmp_id_++);
            std::string l_fb = "dc3f_" + std::to_string(tmp_id_++);
            std::string l_end = "dc3e_" + std::to_string(tmp_id_++);
            const bool s0 = is_provably_scalar(in.operands[1], 0);
            const bool s1 = is_provably_scalar(in.operands[2], 0);
            const bool s2 = is_provably_scalar(in.operands[3], 0);
            line("  " + fnp + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kDelegateTrapFastEntryOff + 24));
            line("  " + fn + " = load ptr, ptr " + fnp + ", !tbaa !5");
            line("  " + fn_ok + " = icmp ne ptr " + fn + ", null");
            line("  " + nep + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kDelegateTrapCallNoEscapeOff));
            line("  " + ne + " = load i8, ptr " + nep + ", !tbaa !5");
            line("  " + ne_ok + " = icmp ne i8 " + ne + ", 0");
            if (!s0) {
                line("  " + h0 + " = call i1 @nb_is_heap(i64 " + a0 + ")");
            }
            if (!s1) {
                line("  " + h1 + " = call i1 @nb_is_heap(i64 " + a1 + ")");
            }
            if (!s2) {
                line("  " + h2 + " = call i1 @nb_is_heap(i64 " + a2 + ")");
            }
            const std::string c0 = s0 ? "false" : h0;
            const std::string c1 = s1 ? "false" : h1;
            const std::string c2 = s2 ? "false" : h2;
            if (s0 && s1 && s2) {
                line("  " + noh + " = add i1 true, false");
            } else {
                line("  " + h01 + " = or i1 " + c0 + ", " + c1);
                line("  " + h012 + " = or i1 " + h01 + ", " + c2);
                line("  " + noh + " = xor i1 " + h012 + ", true");
            }
            line("  " + gbp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMGdbNariActiveOff));
            line("  " + gbv + " = load i8, ptr " + gbp + ", !tbaa !4");
            line("  " + gb_ok + " = icmp eq i8 " + gbv + ", 0");
            line("  " + dpp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
            line("  " + dpv + " = load i32, ptr " + dpp + ", !tbaa !4");
            line("  " + dp_ok + " = icmp slt i32 " + dpv + ", 512");
            line("  " + ok1 + " = and i1 " + fn_ok + ", " + ne_ok);
            line("  " + ok2 + " = and i1 " + ok1 + ", " + noh);
            line("  " + ok3 + " = and i1 " + ok2 + ", " + gb_ok);
            line("  " + ok4 + " = and i1 " + ok3 + ", " + dp_ok);
            line("  br i1 " + ok4 + ", label %" + l_inl + ", label %" + l_fb + ", !prof !7");
            line(l_inl + ":");
            std::string abuf = "%dc3_buf", aobj = "%dc3_arr";
            std::string bp0 = tmp("dc3p0"), bp1 = tmp("dc3p1"), bp2 = tmp("dc3p2"), bend = tmp("dc3be");
            std::string vst = tmp("dc3vs"), ven = tmp("dc3ve"), ttp = tmp("dc3tt");
            std::string aoi = tmp("dc3ai"), abits = tmp("dc3ab");
            std::string tgp = tmp("dc3tgp"), tgv = tmp("dc3tgv");
            std::string dp1 = tmp("dc3dp1"), res = tmp("dc3rv"), dp2 = tmp("dc3dp2");
            line("  " + bp0 + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 0");
            line("  " + bp1 + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 1");
            line("  " + bp2 + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 2");
            line("  " + bend + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 3");
            line("  store i64 " + a0 + ", ptr " + bp0);
            line("  store i64 " + a1 + ", ptr " + bp1);
            line("  store i64 " + a2 + ", ptr " + bp2);
            line("  " + ttp + " = getelementptr inbounds i8, ptr " + aobj + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
            line("  store i8 " + std::to_string(tag._array) + ", ptr " + ttp);
            line("  " + vst + " = getelementptr inbounds i8, ptr " + aobj + ", i64 " + std::to_string(ArrayVecStartOff));
            line("  " + ven + " = getelementptr inbounds i8, ptr " + aobj + ", i64 " + std::to_string(ArrayVecFinishOff));
            line("  store ptr " + bp0 + ", ptr " + vst);
            line("  store ptr " + bend + ", ptr " + ven);
            line("  " + aoi + " = ptrtoint ptr " + aobj + " to i64");
            line("  " + abits + " = or i64 " + aoi + ", " + std::to_string(Value::NB_HEAP_TAG));
            line("  " + tgp + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kDelegateTargetOff));
            line("  " + tgv + " = load i64, ptr " + tgp + ", !tbaa !5");
            line("  " + dp1 + " = add i32 " + dpv + ", 1");
            line("  store i32 " + dp1 + ", ptr " + dpp + ", !tbaa !4");
            std::string l_inl_exit = l_inl;
            const uint32_t devirt_call =
                prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32) ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][3] : UINT32_MAX;
            if (devirt_call != UINT32_MAX && !sharded_) {
                std::string dsym = "@nari_aot_cfast_" + std::to_string(devirt_call);
                std::string isd = tmp("dc3id"), rvd = tmp("dc3rvd"), rvi = tmp("dc3rvi");
                std::string l_dir = "dc3dir_" + std::to_string(tmp_id_++);
                std::string l_ind = "dc3ind_" + std::to_string(tmp_id_++);
                std::string l_jn = "dc3jn_" + std::to_string(tmp_id_++);
                l_inl_exit = l_jn;
                line("  " + isd + " = icmp eq ptr " + fn + ", " + dsym);
                line("  br i1 " + isd + ", label %" + l_dir + ", label %" + l_ind + ", !prof !7");
                line(l_dir + ":");
                line(
                    "  " + rvd + " = call i64 " + dsym + "(ptr %vm, i64 " + tgv + ", i64 " + abits + ", i64 " + std::to_string(nb.none_tag) + ") alwaysinline"
                );
                line("  br label %" + l_jn);
                line(l_ind + ":");
                line("  " + rvi + " = call i64 " + fn + "(ptr %vm, i64 " + tgv + ", i64 " + abits + ", i64 " + std::to_string(nb.none_tag) + ")");
                line("  br label %" + l_jn);
                line(l_jn + ":");
                line("  " + res + " = phi i64 [ " + rvd + ", %" + l_dir + " ], [ " + rvi + ", %" + l_ind + " ]");
            } else {
                line("  " + res + " = call i64 " + fn + "(ptr %vm, i64 " + tgv + ", i64 " + abits + ", i64 " + std::to_string(nb.none_tag) + ")");
            }
            line("  " + dp2 + " = load i32, ptr " + dpp + ", !tbaa !4");
            std::string dp3 = tmp("dc3dp3");
            line("  " + dp3 + " = sub i32 " + dp2 + ", 1");
            line("  store i32 " + dp3 + ", ptr " + dpp + ", !tbaa !4");
            std::string bp_p = tmp("dc3bp"), bp_v = tmp("dc3bv"), b_ok = tmp("dc3bk");
            line("  " + bp_p + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
            line("  " + bp_v + " = load i8, ptr " + bp_p);
            line("  " + b_ok + " = icmp eq i8 " + bp_v + ", 0");
            line("  br i1 " + b_ok + ", label %" + l_end + ", label %" + l_slow + ", !prof !7");
            line(l_fb + ":");
            std::string fbrv = tmp("dc3fr"), fbok = tmp("dc3fk");
            line("  " + fbrv + " = call i64 @aot_call_delegate_3_prepared(ptr %vm, i64 " + cb + ", i64 " + a0 + ", i64 " + a1 + ", i64 " + a2 + ")");
            line("  " + fbok + " = icmp ne i64 " + fbrv + ", -1");
            line("  br i1 " + fbok + ", label %" + l_end + ", label %" + l_slow + ", !prof !7");
            line(l_end + ":");
            line("  " + dv + " = phi i64 [ " + res + ", %" + l_inl_exit + " ], [ " + fbrv + ", %" + l_fb + " ]");
            line("  br label %" + l_hit);
        } else {
            line("  " + dv + " = call i64 @aot_call_delegate_3_raw(ptr %vm, i64 " + cb + ", i64 " + a0 + ", i64 " + a1 + ", i64 " + a2 + ")");
            line("  " + dok + " = icmp ne i64 " + dv + ", -1");
            line("  br i1 " + dok + ", label %" + l_hit + ", label %" + l_slow + ", !prof !7");
        }
        line(l_hit + ":");
        line("  br label %" + l_done);
        line(l_slow + ":");
        emit_check_bail();
        std::string sv =
            emit_stack_helper("jit_call_value", in.operands, ", i32 " + std::to_string(argc) + ", i32 " + std::to_string(callee_lbl), true, Ty::Unknown, true);
        line("  br label %" + l_sjoin);
        line(l_sjoin + ":");
        line("  br label %" + l_done);
        line(l_done + ":");
        std::string raw = tmp("cdr");
        line("  " + raw + " = phi i64 [ " + dv + ", %" + l_hit + " ], [ " + sv + ", %" + l_sjoin + " ]");
        vname[vid] = convert_from_boxed(raw, in.type);
        return;
    }
    vname[vid] = emit_stack_helper("jit_call_value", in.operands, ", i32 " + std::to_string(argc) + ", i32 " + std::to_string(callee_lbl), true, in.type);
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
