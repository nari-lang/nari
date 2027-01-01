#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

#include <string>

using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {
namespace detail {

std::string LoweringContext::emit_delegate_trap_fast(
    const std::string &dptr, int trap_id, const std::string &a1, const std::string &a2, const std::string &l_miss, bool prepared, uint32_t devirt_fn_idx
) {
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
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
