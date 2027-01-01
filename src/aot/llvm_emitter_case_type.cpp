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

void LoweringContext::emit_checktype_case(const Block &b, ValueId vid, const Inst &in) {
    if (skipped_json_transparent.count(vid)) {
        const ValueId src = in.operands[0];
        if (in.type == f.inst(src).type) {
            vname[vid] = get_val(src);
        } else if (in.type == Ty::Int48) {
            vname[vid] = as_i64(src);
        } else if (in.type == Ty::Float) {
            vname[vid] = as_f64(src);
        } else if (in.type == Ty::Bool) {
            vname[vid] = as_i1(src);
        } else {
            vname[vid] = as_boxed(src);
        }
        return;
    }
    const std::string tn = (in.imm_u32 < chunk.strings.size()) ? chunk.strings[in.imm_u32] : "";
    if (!in.operands.empty()) {
        const Inst &src = f.inst(in.operands[0]);
        if (src.op == Op::LoadSlot && src.imm_u32 < orig_slots && slot_unboxed_arr[src.imm_u32] &&
            ua_check_type_satisfied(in.imm_u32, !slot_ua_is_boxed[src.imm_u32])) {
            vname[vid] = "0";
            return;
        }
    }
    if (tn == "any" || tn == "unknown") {
        // top types are always satisfied
        if (in.type == f.inst(in.operands[0]).type) {
            vname[vid] = vname[in.operands[0]];
        } else {
            vname[vid] = convert_from_boxed(as_boxed(in.operands[0]), in.type);
        }
        return;
    }
    Ty expected_ty = Ty::Unknown;
    if (tn == "int") {
        expected_ty = Ty::Int48;
    } else if (tn == "float") {
        expected_ty = Ty::Float;
    } else if (tn == "number") {
        expected_ty = Ty::Number;
    } else if (tn == "bool") {
        expected_ty = Ty::Bool;
    } else if (tn == "null") {
        expected_ty = Ty::None;
    }

    const Ty src_ty = f.inst(in.operands[0]).type;
    const bool satisfied = (expected_ty != Ty::Unknown && src_ty == expected_ty) ||
                           ((expected_ty == Ty::Float || expected_ty == Ty::Number) && (src_ty == Ty::Int48 || src_ty == Ty::Float || src_ty == Ty::Number));
    if (satisfied) {
        // type check is known at compile time
        if (in.type == src_ty) {
            vname[vid] = vname[in.operands[0]];
        } else {
            vname[vid] = convert_from_boxed(as_boxed(in.operands[0]), in.type);
        }
        return;
    }
    auto emit_check_fail_slow = [&](const std::string &bx, const std::string &l_ok, const std::string &l_fail) {
        line(l_fail + ":");
        const uint64_t ctx_pc = (static_cast<uint64_t>(static_cast<uint32_t>(in.imm_int)) << 32) | static_cast<uint32_t>(in.bytecode_pc);
        emit_stack_helper(
            "jit_check_type_aot", in.operands, ", i32 " + std::to_string(in.imm_u32) + ", i64 " + std::to_string(ctx_pc), true, Ty::Unknown, true
        );
        line("  br label %" + l_ok);
        line(l_ok + ":");
        vname[vid] = convert_from_boxed(bx, in.type);
    };
    if (tn == "string" || tn == "array" || tn == "Array" || tn == "any[]") {
        const auto expected_tag = (tn == "string") ? tag._string : tag._array;
        std::string bx = as_boxed(in.operands[0]);
        std::string ih = tmp("cts_h"), hp = tmp("cts_p"), ttp = tmp("cts_tp"), tt = tmp("cts_t"), iss = tmp("cts_ok");
        std::string l_hp = "ctsh_" + std::to_string(tmp_id_++);
        std::string l_ok = "ctok_" + std::to_string(tmp_id_++);
        std::string l_fail = "ctfl_" + std::to_string(tmp_id_++);
        line("  " + ih + " = call i1 @nb_is_heap(i64 " + bx + ")");
        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_fail + ", !prof !7");
        line(l_hp + ":");
        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + bx + ")");
        line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
        line("  " + iss + " = icmp eq i8 " + tt + ", " + std::to_string(expected_tag));
        line("  br i1 " + iss + ", label %" + l_ok + ", label %" + l_fail + ", !prof !7");
        emit_check_fail_slow(bx, l_ok, l_fail);
        return;
    }
    if (expected_ty != Ty::Unknown) {
        // inline tag check with cold helper fallback
        std::string bx = as_boxed(in.operands[0]);
        std::string ok_c;
        if (expected_ty == Ty::Int48) {
            ok_c = tmp("cti");
            line("  " + ok_c + " = call i1 @nb_is_int(i64 " + bx + ")");
        } else if (expected_ty == Ty::Bool) {
            std::string sh = tmp("ctsh");
            ok_c = tmp("ctb");
            line("  " + sh + " = lshr i64 " + bx + ", 48");
            line("  " + ok_c + " = icmp eq i64 " + sh + ", " + std::to_string(tag._bool));
        } else if (expected_ty == Ty::None) {
            std::string sh = tmp("ctsh");
            ok_c = tmp("ctn");
            line("  " + sh + " = lshr i64 " + bx + ", 48");
            line("  " + ok_c + " = icmp eq i64 " + sh + ", " + std::to_string(tag._none));
        } else if (expected_ty == Ty::Number || expected_ty == Ty::Float) {
            std::string sh = tmp("ctsh"), isf = tmp("ctfl"), isi = tmp("ctin");
            ok_c = tmp("ctnm");
            line("  " + sh + " = lshr i64 " + bx + ", 48");
            line("  " + isf + " = icmp ult i64 " + sh + ", " + std::to_string(tag._heap));
            line("  " + isi + " = call i1 @nb_is_int(i64 " + bx + ")");
            line("  " + ok_c + " = or i1 " + isf + ", " + isi);
        }
        std::string l_ok = "ctok_" + std::to_string(tmp_id_++);
        std::string l_fail = "ctfl_" + std::to_string(tmp_id_++);
        line("  br i1 " + ok_c + ", label %" + l_ok + ", label %" + l_fail + ", !prof !7");
        emit_check_fail_slow(bx, l_ok, l_fail);
        return;
    }
    const uint64_t ctx_pc = (static_cast<uint64_t>(static_cast<uint32_t>(in.imm_int)) << 32) | static_cast<uint32_t>(in.bytecode_pc);
    const char *chk_helper = aot_type_check_is_simple(tn) ? "jit_check_type_aot" : "jit_check_type";
    vname[vid] = emit_stack_helper(chk_helper, in.operands, ", i32 " + std::to_string(in.imm_u32) + ", i64 " + std::to_string(ctx_pc), true, in.type);
    return;
}

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
