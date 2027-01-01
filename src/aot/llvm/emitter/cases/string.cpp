#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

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

void LoweringContext::emit_strconcat_case(const Block &b, ValueId vid, const Inst &in) {
    if (in.imm_u32 == 0 && in.operands.size() == 2 && f.inst(in.operands[1]).type == Ty::Int48) {
        std::string sb = as_boxed(in.operands[0]);
        std::string iv = as_i64(in.operands[1]);
        // per-site cache for short constant string plus small int concatenation
        const Inst &lhs_in = f.inst(in.operands[0]);
        bool has_site_cache = false;
        std::string sc_gname;
        if (lhs_in.op == Op::LoadConst && lhs_in.imm_u32 < fm.constants.size() && fm.constants[lhs_in.imm_u32].type == Constant::Type::STRING) {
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
                "  " + raw + " = phi i64 [ " + sc_v + ", %" + l_hit + " ], [ " + cv + ", %" + l_st + " ], [ " + cv + ", %" + l_nost + " ], [ " + sv + ", %" +
                l_msjoin + " ]"
            );
            vname[vid] = convert_from_boxed(raw, in.type);
            return;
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
        return;
    }
    // choose the concat mode for in-place or chain heads
    const char *fn = (in.imm_u32 == 1) ? "jit_str_concat_inplace" : (in.imm_u32 == 2) ? "jit_str_concat_chain_head" : "jit_str_concat";
    vname[vid] = emit_stack_helper(fn, in.operands, "", true, in.type);
    return;
}

void LoweringContext::emit_strconcatn_case(const Block &b, ValueId vid, const Inst &in) {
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
            "  " + rlen + " = call i64 @aot_str_concat_to_buf(ptr %ssa_" + ss_id + ", i32 " + std::to_string(in.imm_u32) + ", ptr %ssb_" + ss_id + ", i64 512)"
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
        return;
    }
    vname[vid] = emit_stack_helper("jit_str_concat_n", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
    return;
}

void LoweringContext::emit_substrtonumber_case(const Block &b, ValueId vid, const Inst &in) {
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
            return;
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
        return;
    }
    vname[vid] = emit_stack_helper("jit_substr_to_number", in.operands, "", true, in.type);
    return;
}

void LoweringContext::emit_iterarray_case(const Block &b, ValueId vid, const Inst &in) {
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
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
