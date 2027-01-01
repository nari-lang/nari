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

void LoweringContext::emit_dynadd_case(const Block &b, ValueId vid, const Inst &in) {
    auto is_scalar_numeric = [&](ValueId v) {
        const Ty t = f.inst(v).type;
        return (t == Ty::Int48 || t == Ty::Float || t == Ty::Number) && is_provably_scalar(v, 0);
    };
    if (in.type == Ty::Float && in.operands.size() == 2 && is_scalar_numeric(in.operands[0]) && is_scalar_numeric(in.operands[1])) {
        const std::string a = as_f64(in.operands[0]);
        const std::string b_op = as_f64(in.operands[1]);
        const std::string r = tmp("f");
        if (in.op == Op::DynDiv) {
            const std::string nz = tmp("fdnz"), q = tmp("fdq"), nanv = tmp("fdnan");
            line("  " + nz + " = fcmp une double " + b_op + ", 0.000000e+00");
            line("  " + q + " = fdiv double " + a + ", " + b_op);
            line("  " + nanv + " = bitcast i64 9221120237041090560 to double");
            line("  " + r + " = select i1 " + nz + ", double " + q + ", double " + nanv);
        } else if (in.op == Op::DynMod) {
            line("  " + r + " = frem double " + a + ", " + b_op);
        } else {
            const char *fop = (in.op == Op::DynAdd) ? "fadd contract" : (in.op == Op::DynSub ? "fsub contract" : "fmul contract");
            line("  " + r + " = " + std::string(fop) + " double " + a + ", " + b_op);
        }
        vname[vid] = r;
        return;
    }
    if (in.op == Op::DynDiv) {
        vname[vid] = emit_stack_helper("jit_div_op", in.operands, "", true, in.type);
        return;
    }
    // skip DynAdd when its only real use is a fused modulo 2147483647
    if (in.op == Op::DynAdd && in.operands.size() == 2) {
        int uses = 0;
        bool fused_to_m31 = false;
        for (const Block &ub : f.blocks) {
            for (ValueId uvid : ub.insts) {
                const Inst &ui = f.inst(uvid);
                if (ui.op == Op::Pop) {
                    continue;
                }
                for (size_t oi = 0; oi < ui.operands.size(); ++oi) {
                    if (ui.operands[oi] == vid) {
                        uses++;
                        if (oi == 0 && ui.op == Op::DynMod && ui.operands.size() == 2) {
                            const Inst &mbi = f.inst(ui.operands[1]);
                            int64_t mc = 0;
                            if (mbi.op == Op::IConst) {
                                mc = mbi.imm_int;
                            } else if (mbi.op == Op::LoadGlobal && global_const_ints.count(mbi.imm_u32)) {
                                mc = global_const_ints.at(mbi.imm_u32);
                            }
                            if (mc == 2147483647LL) {
                                fused_to_m31 = true;
                            }
                        }
                    }
                }
            }
            if (ub.terminator != InvalidValue) {
                const Inst &ti = f.inst(ub.terminator);
                for (ValueId opv : ti.operands) {
                    if (opv == vid) {
                        uses++;
                    }
                }
            }
        }
        if (uses == 1 && fused_to_m31) {
            return;
        }
    }
    const bool both_scalar = is_provably_scalar(in.operands[0], 0) && is_provably_scalar(in.operands[1], 0);
    std::string raw = tmp("dar");
    if (in.op == Op::DynMod) {
        int64_t mod_c = 0;
        const Inst &bi = f.inst(in.operands[1]);
        if (bi.op == Op::IConst) {
            mod_c = bi.imm_int;
        } else if (bi.op == Op::LoadGlobal && global_const_ints.count(bi.imm_u32)) {
            mod_c = global_const_ints.at(bi.imm_u32);
        }
        if (mod_c == 2147483647LL) {
            // fused Int48 add, sub or small mul with mod M31 always fits in Int48
            const Inst &ai = f.inst(in.operands[0]);
            bool fused = false;
            if ((ai.op == Op::IAdd || ai.op == Op::ISub || ai.op == Op::IMul) && ai.operands.size() == 2 && f.inst(ai.operands[0]).type == Ty::Int48 &&
                f.inst(ai.operands[1]).type == Ty::Int48) {
                bool safe_i64 = (ai.op != Op::IMul);
                if (ai.op == Op::IMul) {
                    const Inst &mc0 = f.inst(ai.operands[0]);
                    const Inst &mc1 = f.inst(ai.operands[1]);
                    if (mc1.op == Op::IConst && mc1.imm_int >= -65535 && mc1.imm_int <= 65535) {
                        safe_i64 = true;
                    } else if (mc0.op == Op::IConst && mc0.imm_int >= -65535 && mc0.imm_int <= 65535) {
                        safe_i64 = true;
                    }
                }
                if (safe_i64) {
                    std::string x = as_i64(ai.operands[0]);
                    std::string y = as_i64(ai.operands[1]);
                    std::string av = tmp("mfa");
                    const char *aop = (ai.op == Op::IAdd) ? "add nsw" : (ai.op == Op::ISub) ? "sub nsw" : "mul nsw";
                    line("  " + av + " = " + std::string(aop) + " i64 " + x + ", " + y);
                    std::string nn = tmp("mfnn"), l_p = "mfp_" + std::to_string(tmp_id_++);
                    std::string l_n = "mfn_" + std::to_string(tmp_id_++), l_d = "mfd_" + std::to_string(tmp_id_++);
                    std::string lo1 = tmp("mfl1"), hi1 = tmp("mfh1"), t1 = tmp("mft1");
                    std::string lo2 = tmp("mfl2"), hi2 = tmp("mfh2"), t2 = tmp("mft2");
                    std::string ism = tmp("mfi"), rp = tmp("mfrp"), rn = tmp("mfrn"), res = tmp("mfr");
                    line("  " + nn + " = icmp sge i64 " + av + ", 0");
                    line("  br i1 " + nn + ", label %" + l_p + ", label %" + l_n + ", !prof !7");
                    line(l_p + ":");
                    line("  " + lo1 + " = and i64 " + av + ", 2147483647");
                    line("  " + hi1 + " = lshr i64 " + av + ", 31");
                    line("  " + t1 + " = add nuw nsw i64 " + lo1 + ", " + hi1);
                    line("  " + lo2 + " = and i64 " + t1 + ", 2147483647");
                    line("  " + hi2 + " = lshr i64 " + t1 + ", 31");
                    line("  " + t2 + " = add nuw nsw i64 " + lo2 + ", " + hi2);
                    line("  " + ism + " = icmp eq i64 " + t2 + ", 2147483647");
                    line("  " + rp + " = select i1 " + ism + ", i64 0, i64 " + t2);
                    line("  br label %" + l_d);
                    line(l_n + ":");
                    line("  " + rn + " = srem i64 " + av + ", 2147483647");
                    line("  br label %" + l_d);
                    line(l_d + ":");
                    line("  " + res + " = phi i64 [ " + rp + ", %" + l_p + " ], [ " + rn + ", %" + l_n + " ]");
                    if (in.type == Ty::Int48) {
                        vname[vid] = res;
                    } else {
                        std::string bx = tmp("mfbx");
                        line("  " + bx + " = call i64 @nb_box_int(i64 " + res + ")");
                        vname[vid] = convert_from_boxed(bx, in.type);
                    }
                    fused = true;
                }
            }
            if (fused) {
                return;
            }
            if (ai.op == Op::DynAdd && ai.operands.size() == 2) {
                std::string da = as_boxed(ai.operands[0]);
                std::string db = as_boxed(ai.operands[1]);
                line("  " + raw + " = call i64 @aot_dyn_add_mod_m31(ptr %vm, i64 " + da + ", i64 " + db + ")");
                if (!both_scalar) {
                    emit_check_bail();
                }
                vname[vid] = convert_from_boxed(raw, in.type);
                return;
            }
            std::string ab = as_boxed(in.operands[0]);
            line("  " + raw + " = call i64 @aot_dyn_mod_m31(ptr %vm, i64 " + ab + ")");
        } else {
            std::string ab = as_boxed(in.operands[0]);
            std::string bb = as_boxed(in.operands[1]);
            line("  " + raw + " = call i64 @aot_dyn_mod(ptr %vm, i64 " + ab + ", i64 " + bb + ")");
        }
    } else {
        const char *dfn = (in.op == Op::DynAdd) ? "@aot_dyn_add" : (in.op == Op::DynSub) ? "@aot_dyn_sub" : "@aot_dyn_mul";
        std::string ab = as_boxed(in.operands[0]);
        std::string bb = as_boxed(in.operands[1]);
        line("  " + raw + " = call i64 " + std::string(dfn) + "(ptr %vm, i64 " + ab + ", i64 " + bb + ")");
    }
    if (!both_scalar) {
        emit_check_bail();
    }
    vname[vid] = convert_from_boxed(raw, in.type);
    return;
}

void LoweringContext::emit_dyncmplt_case(const Block &b, ValueId vid, const Inst &in) {
    const bool is_eq_op = (in.op == Op::DynCmpEq || in.op == Op::DynCmpNe || in.op == Op::DynStrictCmpEq || in.op == Op::DynStrictCmpNe);
    const bool eq_true = (in.op == Op::DynCmpEq || in.op == Op::DynStrictCmpEq);
    // unboxed int array element never equals Int48 for a hole or out of bounds value
    if (is_eq_op) {
        const ValueId op0 = in.operands[0];
        const ValueId op1 = in.operands[1];
        const bool l_ua_r_i48 = !ua_raw_i64[op0].empty() && f.inst(op1).type == Ty::Int48;
        const bool l_i48_r_ua = !ua_raw_i64[op1].empty() && f.inst(op0).type == Ty::Int48;
        if (l_ua_r_i48 || l_i48_r_ua) {
            const std::string lhs = l_ua_r_i48 ? ua_raw_i64[op0] : as_i64(op0);
            const std::string rhs = l_ua_r_i48 ? as_i64(op1) : ua_raw_i64[op1];
            std::string r = tmp("uaeq");
            line("  " + r + " = icmp " + std::string(eq_true ? "eq" : "ne") + " i64 " + lhs + ", " + rhs);
            vname[vid] = r;
            return;
        }
    }
    std::string ab = as_boxed(in.operands[0]);
    std::string bb = as_boxed(in.operands[1]);
    const char *pred = (in.op == Op::DynCmpLt)                                  ? "slt"
                       : (in.op == Op::DynCmpLe)                                ? "sle"
                       : (in.op == Op::DynCmpGt)                                ? "sgt"
                       : (in.op == Op::DynCmpGe)                                ? "sge"
                       : (in.op == Op::DynCmpEq || in.op == Op::DynStrictCmpEq) ? "eq"
                                                                                : "ne";
    const char *helper = (in.op == Op::DynCmpLt)         ? "jit_lt"
                         : (in.op == Op::DynCmpLe)       ? "jit_le"
                         : (in.op == Op::DynCmpGt)       ? "jit_gt"
                         : (in.op == Op::DynCmpGe)       ? "jit_ge"
                         : (in.op == Op::DynCmpEq)       ? "jit_eq"
                         : (in.op == Op::DynCmpNe)       ? "jit_ne"
                         : (in.op == Op::DynStrictCmpEq) ? "jit_strict_eq"
                                                         : "jit_strict_ne";
    const std::string slot = "%tmp_i1";
    std::string l_fast = "dcf_" + std::to_string(tmp_id_++);
    std::string l_slow = "dcs_" + std::to_string(tmp_id_++);
    std::string l_done = "dcd_" + std::to_string(tmp_id_++);
    if (is_eq_op) {
        // fast equality for equal non-float values
        std::string er = tmp("dcer"), nf = tmp("dcnf"), eok = tmp("dceok");
        std::string l_eq_hit = "dceh_" + std::to_string(tmp_id_++);
        std::string l_chk_int = "dcci_" + std::to_string(tmp_id_++);
        line("  " + er + " = icmp eq i64 " + ab + ", " + bb);
        line("  " + nf + " = icmp uge i64 " + ab + ", 18445336698825998336");
        line("  " + eok + " = and i1 " + er + ", " + nf);
        line("  br i1 " + eok + ", label %" + l_eq_hit + ", label %" + l_chk_int);
        line(l_eq_hit + ":");
        line("  store i1 " + std::string(eq_true ? "true" : "false") + ", ptr " + slot);
        line("  br label %" + l_done);
        line(l_chk_int + ":");
        // fast unequal check for string literals
        const Inst &in0 = f.inst(in.operands[0]);
        const Inst &in1 = f.inst(in.operands[1]);
        const bool a_cstr =
            (in0.op == Op::LoadConst && in0.imm_u32 < fm.constants.size() && fm.constants[in0.imm_u32].type == Constant::Type::STRING &&
             fm.constants[in0.imm_u32].string_idx < chunk.strings.size());
        const bool b_cstr =
            (in1.op == Op::LoadConst && in1.imm_u32 < fm.constants.size() && fm.constants[in1.imm_u32].type == Constant::Type::STRING &&
             fm.constants[in1.imm_u32].string_idx < chunk.strings.size());
        if (a_cstr != b_cstr) {
            const std::string &other = a_cstr ? bb : ab;
            const uint32_t lit_len = static_cast<uint32_t>(chunk.strings[fm.constants[(a_cstr ? in0 : in1).imm_u32].string_idx].size());
            std::string oih = tmp("dsoh"), ohp = tmp("dshp"), ottp = tmp("dstp"), ott = tmp("dstt"), ois = tmp("dsis");
            std::string oslp = tmp("dslp"), osl = tmp("dsll"), dlen = tmp("dsdl");
            std::string l_chk_str = "dcschk_" + std::to_string(tmp_id_++);
            std::string l_chk_len = "dcslen_" + std::to_string(tmp_id_++);
            std::string l_ne_str = "dcsne_" + std::to_string(tmp_id_++);
            line("  " + oih + " = call i1 @nb_is_heap(i64 " + other + ")");
            line("  br i1 " + oih + ", label %" + l_chk_str + ", label %" + l_slow + ", !prof !7");
            line(l_chk_str + ":");
            line("  " + ohp + " = call ptr @nb_heap_ptr(i64 " + other + ")");
            line("  " + ottp + " = getelementptr inbounds i8, ptr " + ohp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
            line("  " + ott + " = load i8, ptr " + ottp + ", !tbaa !5");
            line("  " + ois + " = icmp eq i8 " + ott + ", " + std::to_string(tag._string));
            line("  br i1 " + ois + ", label %" + l_chk_len + ", label %" + l_slow + ", !prof !7");
            line(l_chk_len + ":");
            line("  " + oslp + " = getelementptr inbounds i8, ptr " + ohp + ", i64 " + std::to_string(StringObjLenOff));
            line("  " + osl + " = load i64, ptr " + oslp + ", !tbaa !5");
            line("  " + dlen + " = icmp ne i64 " + osl + ", " + std::to_string(lit_len));
            line("  br i1 " + dlen + ", label %" + l_ne_str + ", label %" + l_slow + ", !prof !7");
            line(l_ne_str + ":");
            line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_slow + ":");
            std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
            line("  store i1 " + sv + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string r = tmp("dcr");
            line("  " + r + " = load i1, ptr " + slot);
            vname[vid] = r;
            return;
        }
        // fast check against None for Int48 and Bool values
        const bool a_none = (f.inst(in.operands[0]).type == Ty::None);
        const bool b_none = (f.inst(in.operands[1]).type == Ty::None);
        if (a_none || b_none) {
            std::string other = a_none ? bb : ab;
            std::string oii = tmp("dcoi");
            std::string l_ne_hit = "dcnh_" + std::to_string(tmp_id_++);
            line("  " + oii + " = call i1 @nb_is_int(i64 " + other + ")");
            line("  br i1 " + oii + ", label %" + l_ne_hit + ", label %" + l_slow);
            line(l_ne_hit + ":");
            line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_slow + ":");
            std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
            line("  store i1 " + sv + ", ptr " + slot);
            line("  br label %" + l_done);
            line(l_done + ":");
            std::string r = tmp("dcr");
            line("  " + r + " = load i1, ptr " + slot);
            vname[vid] = r;
            return;
        }
    }
    std::string ia = tmp("dc_ia"), ib = tmp("dc_ib"), both = tmp("dc_b");
    line("  " + ia + " = call i1 @nb_is_int(i64 " + ab + ")");
    line("  " + ib + " = call i1 @nb_is_int(i64 " + bb + ")");
    line("  " + both + " = and i1 " + ia + ", " + ib);
    line("  br i1 " + both + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
    line(l_fast + ":");
    if (is_eq_op) {
        // unequal Int48 values are guaranteed not equal
        line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
        line("  br label %" + l_done);
    } else {
        std::string ua = tmp("ua"), ub = tmp("ub"), cr = tmp("cr");
        line("  " + ua + " = call i64 @nb_unbox_int(i64 " + ab + ")");
        line("  " + ub + " = call i64 @nb_unbox_int(i64 " + bb + ")");
        line("  " + cr + " = icmp " + std::string(pred) + " i64 " + ua + ", " + ub);
        line("  store i1 " + cr + ", ptr " + slot);
        line("  br label %" + l_done);
    }
    line(l_slow + ":");
    std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
    line("  store i1 " + sv + ", ptr " + slot);
    line("  br label %" + l_done);
    line(l_done + ":");
    std::string r = tmp("dcr");
    line("  " + r + " = load i1, ptr " + slot);
    vname[vid] = r;
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
