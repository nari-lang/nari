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

void LoweringContext::emit_iadd_case(const Block &b, ValueId vid, const Inst &in) {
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
    return;
}

void LoweringContext::emit_imod_case(const Block &b, ValueId vid, const Inst &in) {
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
            return;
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
    return;
}

void LoweringContext::emit_ineg_case(const Block &b, ValueId vid, const Inst &in) {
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
    return;
}

void LoweringContext::emit_iand_case(const Block &b, ValueId vid, const Inst &in) {
    if (f.inst(in.operands[0]).type != Ty::Int48 || f.inst(in.operands[1]).type != Ty::Int48) {
        const char *helper = (in.op == Op::IAnd)   ? "jit_bit_and"
                             : (in.op == Op::IOr)  ? "jit_bit_or"
                             : (in.op == Op::IXor) ? "jit_bit_xor"
                             : (in.op == Op::IShl) ? "jit_lshift"
                                                   : "jit_rshift";
        vname[vid] = emit_stack_helper(helper, in.operands, "", true, in.type);
        return;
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
    return;
}

void LoweringContext::emit_inot_case(const Block &b, ValueId vid, const Inst &in) {
    if (f.inst(in.operands[0]).type != Ty::Int48) {
        vname[vid] = emit_stack_helper("jit_bit_not", in.operands, "", true, in.type);
        return;
    }
    std::string a = as_i64(in.operands[0]);
    std::string a32 = tmp("a32"), r32 = tmp("r32"), r64 = tmp("r64");
    line("  " + a32 + " = trunc i64 " + a + " to i32");
    line("  " + r32 + " = xor i32 " + a32 + ", -1");
    line("  " + r64 + " = sext i32 " + r32 + " to i64");
    vname[vid] = r64;
    return;
}

void LoweringContext::emit_fadd_case(const Block &b, ValueId vid, const Inst &in) {
    std::string a = as_f64(in.operands[0]);
    std::string b_op = as_f64(in.operands[1]);
    std::string r = tmp("f");
    const char *fop = (in.op == Op::FAdd) ? "fadd contract" : (in.op == Op::FSub ? "fsub contract" : (in.op == Op::FMul ? "fmul contract" : "fdiv"));
    line("  " + r + " = " + std::string(fop) + " double " + a + ", " + b_op);
    if (in.type == Ty::Float) {
        vname[vid] = r;
    } else {
        std::string bx = tmp("fb");
        line("  " + bx + " = call i64 @nb_box_float(double " + r + ")");
        vname[vid] = bx;
    }
    return;
}

void LoweringContext::emit_icmplt_case(const Block &b, ValueId vid, const Inst &in) {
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
    return;
}

void LoweringContext::emit_fcmplt_case(const Block &b, ValueId vid, const Inst &in) {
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
    return;
}

void LoweringContext::emit_not_case(const Block &b, ValueId vid, const Inst &in) {
    std::string c = as_i1(in.operands[0]);
    std::string r = tmp("not");
    line("  " + r + " = xor i1 " + c + ", true");
    vname[vid] = r;
    return;
}

void LoweringContext::emit_isnone_case(const Block &b, ValueId vid, const Inst &in) {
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
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
