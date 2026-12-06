#ifndef DISABLE_JIT

#include "aot/llvm_emitter.h"
#include "aot/aot_abi.h"
#include "core_types.h"
#include "jit/abi.h"
#include "jit/ir_build.h"
#include "jit/jit_helpers.h"
#include "runtime.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#include <unordered_map>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {

namespace {

static const char *llvm_ty_for(Ty t) {
    switch (t) {
        case Ty::Int48:
            return "i64";
        case Ty::Float:
            return "double";
        case Ty::Bool:
            return "i1";
        default:
            return "i64"; // NaN-boxed Value
    }
}

static bool is_unboxed_ty(Ty t) {
    return t == Ty::Int48 || t == Ty::Float || t == Ty::Bool;
}

static std::string fmt_double_hex(double d) {
    // LLVM IR accepts exact 64-bit IEEE-754 hex floats: 0x<16 hex digits>.
    // For NaN/Inf/subnormals/exact constants this is always bit-exact.
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
    return std::string(buf);
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
static constexpr int64_t kHeapHeaderTypeTagOff = static_cast<int64_t>(__builtin_offsetof(HeapHeader, type_tag));
static constexpr int64_t kHeapHeaderGcFastObjOff = static_cast<int64_t>(__builtin_offsetof(HeapHeader, gc_fast_obj));
static constexpr int64_t kCMICSize = static_cast<int64_t>(sizeof(VM::ClassMethodIC));
static constexpr int64_t kCMICLayout0Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, layout0));
static constexpr int64_t kCMICFuncIdx0Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, func_idx0));
static constexpr int64_t kCMICLayout1Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, layout1));
static constexpr int64_t kCMICFuncIdx1Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, func_idx1));
static constexpr int64_t kVMJitCallDepthOff = static_cast<int64_t>(__builtin_offsetof(VM, jit_call_depth));
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

} // namespace

LlvmModuleEmitter::LlvmModuleEmitter(const std::string &source_name, bool sharded)
    : source_name_(source_name), sharded_(sharded) {
    out_.reserve(256 * 1024);
    emit_preamble();
}

std::string LlvmModuleEmitter::tmp(const char *prefix) {
    return std::string("%") + prefix + std::to_string(tmp_id_++);
}

void LlvmModuleEmitter::line(const std::string &s) {
    out_.append(s);
    out_.push_back('\n');
}

void LlvmModuleEmitter::emit_preamble() {
    std::ostringstream ss;
    ss << "; Nari AOT LLVM IR module\n";
    ss << "source_filename = \"" << source_name_ << "\"\n";
    ss << "target datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n";
    ss << "target triple = \"x86_64-pc-linux-gnu\"\n\n";

    // runtime entry point + LLVM intrinsics
    ss << "declare i32 @nari_aot_run(ptr, i32, ptr)\n";
    ss << "declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n\n";

    // the mountain of external C runtime helpers (libnari_runtime_min.a / libnari_runtime.a)
    ss << "declare void @jit_reserve(ptr, i32)\n";
    ss << "declare void @jit_poll_shutdown(ptr)\n";
    ss << "declare void @jit_load_const(ptr, i32)\n";
    ss << "declare void @jit_load_var(ptr, i32)\n";
    ss << "declare void @jit_store_var(ptr, i32)\n";
    ss << "declare void @jit_load_global(ptr, i32)\n";
    ss << "declare void @jit_store_global(ptr, i32)\n";
    ss << "declare void @jit_load_capture(ptr, i32)\n";
    ss << "declare void @jit_store_capture(ptr, i32)\n";
    ss << "declare void @jit_load_builtin(ptr, i32)\n";
    ss << "declare void @jit_load_this(ptr)\n";
    ss << "declare void @jit_close_upvalues(ptr, i32)\n";
    ss << "declare void @jit_add_op(ptr)\n";
    ss << "declare void @jit_sub_op(ptr)\n";
    ss << "declare void @jit_mul_op(ptr)\n";
    ss << "declare void @jit_div_op(ptr)\n";
    ss << "declare void @jit_mod_op(ptr)\n";
    ss << "declare void @jit_neg_op(ptr)\n";
    ss << "declare void @jit_pow(ptr)\n";
    ss << "declare void @jit_bit_and(ptr)\n";
    ss << "declare void @jit_bit_or(ptr)\n";
    ss << "declare void @jit_bit_xor(ptr)\n";
    ss << "declare void @jit_bit_not(ptr)\n";
    ss << "declare void @jit_lshift(ptr)\n";
    ss << "declare void @jit_rshift(ptr)\n";
    ss << "declare void @jit_not(ptr)\n";
    ss << "declare void @jit_eq(ptr)\n";
    ss << "declare void @jit_ne(ptr)\n";
    ss << "declare void @jit_strict_eq(ptr)\n";
    ss << "declare void @jit_strict_ne(ptr)\n";
    ss << "declare void @jit_lt(ptr)\n";
    ss << "declare void @jit_le(ptr)\n";
    ss << "declare void @jit_gt(ptr)\n";
    ss << "declare void @jit_ge(ptr)\n";
    ss << "declare i64 @jit_check_truthy(ptr)\n";
    ss << "declare i64 @jit_check_none(ptr)\n";
    ss << "declare void @jit_call_value(ptr, i32, i32)\n";
    ss << "declare void @jit_call_spread(ptr, i32)\n";
    ss << "declare void @jit_call_method(ptr, i32, i32)\n";
    ss << "declare void @jit_call_typeof(ptr)\n";
    ss << "declare void @jit_call_to_number(ptr)\n";
    ss << "declare void @jit_method_starts_with(ptr)\n";
    ss << "declare void @jit_method_substr(ptr, i32)\n";
    ss << "declare void @jit_method_split(ptr)\n";
    ss << "declare void @jit_method_has_key(ptr)\n";
    ss << "declare ptr @jit_aot_object_shape_for_site(ptr, i64, i64, i64)\n";
    ss << "declare void @jit_new_instance(ptr, i32, i32)\n";
    ss << "declare void @jit_make_array(ptr, i32)\n";
    ss << "declare void @jit_array_push(ptr)\n";
    ss << "declare void @jit_array_spread(ptr)\n";
    ss << "declare void @jit_iter_array(ptr)\n";
    ss << "declare void @jit_make_object_site_aot(ptr, i32, i32)\n";
    ss << "declare void @jit_make_closure_aot(ptr, i32)\n";
    ss << "declare void @jit_get_index(ptr)\n";
    ss << "declare void @jit_set_index(ptr)\n";
    ss << "declare void @jit_get_property(ptr, i32)\n";
    ss << "declare void @jit_set_property(ptr, i32)\n";
    ss << "declare void @jit_str_concat(ptr)\n";
    ss << "declare void @jit_str_concat_chain_head(ptr)\n";
    ss << "declare void @jit_str_concat_inplace(ptr)\n";
    ss << "declare void @jit_str_concat_n(ptr, i32)\n";
    ss << "declare i64 @aot_str_concat_to_buf(ptr, i32, ptr, i64)\n";
    ss << "declare i64 @aot_substr_to_number_raw(i64, i64)\n";
    ss << "declare i64 @aot_split_1char_to_slices(ptr, i64, i8, ptr, ptr, i64)\n";
    ss << "declare i64 @aot_slice_substr_to_number_raw(ptr, i64, i64)\n";
    ss << "declare i32 @aot_obj_has_key_raw(ptr, i64, i64)\n";
    ss << "declare i64 @aot_obj_get_raw(ptr, i64, i64)\n";
    ss << "declare i32 @aot_obj_set_raw(ptr, i64, i64, i64)\n";
    ss << "declare i64 @aot_result_unwrap_raw(ptr, i64)\n";
    ss << "declare i64 @aot_json_stringify_unwrap_raw(ptr, i64, i64, i32)\n";
    ss << "declare i64 @aot_json_parse_unwrap_raw(ptr, i64, i64, i32)\n";
    ss << "declare i64 @aot_load_global_slow(ptr, i32)\n";
    ss << "declare i64 @aot_load_prop_slow(ptr, i64, i32, ptr, ptr)\n";
    ss << "declare i64 @aot_call_delegate_3_raw(ptr, i64, i64, i64, i64)\n";
    ss << "declare i64 @aot_make_array_3_raw(i64, i64, i64)\n";
    ss << "declare i64 @aot_str_concat_str_int_raw(i64, i64)\n";
    ss << "declare void @jit_str_append_slot(ptr, i32)\n";
    ss << "declare void @jit_str_append_global(ptr, i32)\n";
    ss << "declare void @jit_substr_to_number(ptr)\n";
    ss << "declare void @jit_format_value(ptr, i32)\n";
    ss << "declare void @jit_variant_tag(ptr)\n";
    ss << "declare void @jit_variant_enum(ptr)\n";
    ss << "declare void @jit_variant_data(ptr)\n";
    ss << "declare void @jit_make_regex(ptr, i32, i32)\n";
    ss << "declare void @jit_object_spread(ptr)\n";
    ss << "declare void @jit_object_set(ptr, i32)\n";
    ss << "declare void @jit_check_type(ptr, i32, i64)\n";
    ss << "declare void @jit_throw(ptr)\n";
    ss << "declare void @jit_spawn(ptr)\n";
    ss << "declare void @jit_make_kv_pairs(ptr)\n";
    ss << "declare i64 @jit_make_object_shaped_raw(ptr, i32, i64, i64, i64, i64)\n";
    ss << "declare i64 @jit_make_object_shaped_raw6(ptr, i32, i64, i64, i64, i64, i64, i64)\n";
    ss << "declare ptr @jit_aot_object_shape_for_site6(ptr, i64, i64, i64, i64)\n";
    ss << "declare i64 @jit_make_array_reserved_raw(i32)\n";
    ss << "declare void @jit_safepoint_keep(ptr)\n";
    ss << "declare ptr @malloc(i64)\n";
    ss << "declare ptr @realloc(ptr, i64)\n";
    ss << "declare void @free(ptr)\n";
    ss << "declare void @llvm.memcpy.p0.p0.i64(ptr noalias nocapture writeonly, ptr noalias nocapture readonly, i64, i1 immarg)\n\n";

    // compact cold noinline slow-path wrappers for DynAdd/Sub/Mul/Mod 
    // so loops stay tiny and LLVM can unroll and register allocate cleanly!
    for (const char *opname : { "add", "sub", "mul", "mod" }) {
        ss << "define internal i64 @aot_dyn_" << opname << "_slow(ptr %vm, i64 %a, i64 %b) #0 noinline {\n"
           << "  %bgp = getelementptr i8, ptr %vm, i64 " << VMStackStartOff << "\n"
           << "  %edp = getelementptr i8, ptr %vm, i64 " << VMStackFinishOff << "\n"
           << "  %bg = load ptr, ptr %bgp\n"
           << "  %ed = load ptr, ptr %edp\n"
           << "  %bgi = ptrtoint ptr %bg to i64\n"
           << "  %edi = ptrtoint ptr %ed to i64\n"
           << "  %df = sub i64 %edi, %bgi\n"
           << "  %sb = lshr i64 %df, 3\n"
           << "  store i64 %a, ptr %ed\n"
           << "  %p1 = getelementptr i64, ptr %ed, i64 1\n"
           << "  store i64 %b, ptr %p1\n"
           << "  %ne = getelementptr i64, ptr %ed, i64 2\n"
           << "  store ptr %ne, ptr %edp\n"
           << "  call void @jit_" << opname << "_op(ptr %vm)\n"
           << "  %bg2 = load ptr, ptr %bgp\n"
           << "  %ed2 = load ptr, ptr %edp\n"
           << "  %top = getelementptr i8, ptr %ed2, i64 -8\n"
           << "  %res = load i64, ptr %top\n"
           << "  %rst = getelementptr i64, ptr %bg2, i64 %sb\n"
           << "  store ptr %rst, ptr %edp\n"
           << "  ret i64 %res\n"
           << "}\n\n";
    }

    // cold growth / cleanup helpers for non-escaping unboxed int64_t local arrays
    ss << "define internal { ptr, i64 } @aot_ua_grow(ptr %cur, ptr %sbuf, i64 %len, i64 %cap, i64 %need) #0 noinline {\n"
       << "  %dbl = shl i64 %cap, 1\n"
       << "  %gt = icmp sgt i64 %dbl, %need\n"
       << "  %ncap = select i1 %gt, i64 %dbl, i64 %need\n"
       << "  %bytes = shl i64 %ncap, 3\n"
       << "  %is_st = icmp eq ptr %cur, %sbuf\n"
       << "  br i1 %is_st, label %from_stack, label %from_heap\n"
       << "from_stack:\n"
       << "  %nb = call ptr @malloc(i64 %bytes)\n"
       << "  %cbytes = shl i64 %len, 3\n"
       << "  call void @llvm.memcpy.p0.p0.i64(ptr %nb, ptr %sbuf, i64 %cbytes, i1 false)\n"
       << "  %r1 = insertvalue { ptr, i64 } undef, ptr %nb, 0\n"
       << "  %r2 = insertvalue { ptr, i64 } %r1, i64 %ncap, 1\n"
       << "  ret { ptr, i64 } %r2\n"
       << "from_heap:\n"
       << "  %rb = call ptr @realloc(ptr %cur, i64 %bytes)\n"
       << "  %r3 = insertvalue { ptr, i64 } undef, ptr %rb, 0\n"
       << "  %r4 = insertvalue { ptr, i64 } %r3, i64 %ncap, 1\n"
       << "  ret { ptr, i64 } %r4\n"
       << "}\n\n";

    ss << "define internal void @aot_ua_free(ptr %cur, ptr %sbuf) alwaysinline {\n"
       << "  %is_st = icmp eq ptr %cur, %sbuf\n"
       << "  br i1 %is_st, label %done, label %do_free, !prof !7\n"
       << "do_free:\n"
       << "  call void @free(ptr %cur)\n"
       << "  br label %done\n"
       << "done:\n"
       << "  ret void\n"
       << "}\n\n";

    ss << "define internal { ptr, i64, i64 } @aot_ua_store_slow(ptr %p, ptr %sbuf, i64 %ln, i64 %cap, i64 %idx, i64 %val, i64 %hole) #0 noinline {\n"
       << "  %nn = icmp sge i64 %idx, 0\n"
       << "  br i1 %nn, label %grow, label %neg\n"
       << "grow:\n"
       << "  %need = add i64 %idx, 1\n"
       << "  %ok = icmp ule i64 %need, %cap\n"
       << "  br i1 %ok, label %fill_init, label %do_grow\n"
       << "do_grow:\n"
       << "  %gr = call { ptr, i64 } @aot_ua_grow(ptr %p, ptr %sbuf, i64 %ln, i64 %cap, i64 %need)\n"
       << "  %gp = extractvalue { ptr, i64 } %gr, 0\n"
       << "  %gc = extractvalue { ptr, i64 } %gr, 1\n"
       << "  br label %fill_init\n"
       << "fill_init:\n"
       << "  %fp = phi ptr [ %p, %grow ], [ %gp, %do_grow ]\n"
       << "  %fc_out = phi i64 [ %cap, %grow ], [ %gc, %do_grow ]\n"
       << "  br label %fill_loop\n"
       << "fill_loop:\n"
       << "  %fi = phi i64 [ %ln, %fill_init ], [ %fi1, %fill_step ]\n"
       << "  %fc = icmp slt i64 %fi, %idx\n"
       << "  br i1 %fc, label %fill_step, label %write_ext\n"
       << "fill_step:\n"
       << "  %fep = getelementptr inbounds i64, ptr %fp, i64 %fi\n"
       << "  store i64 %hole, ptr %fep\n"
       << "  %fi1 = add i64 %fi, 1\n"
       << "  br label %fill_loop\n"
       << "write_ext:\n"
       << "  %wep = getelementptr inbounds i64, ptr %fp, i64 %idx\n"
       << "  store i64 %val, ptr %wep\n"
       << "  %w1 = insertvalue { ptr, i64, i64 } undef, ptr %fp, 0\n"
       << "  %w2 = insertvalue { ptr, i64, i64 } %w1, i64 %need, 1\n"
       << "  %w3 = insertvalue { ptr, i64, i64 } %w2, i64 %fc_out, 2\n"
       << "  ret { ptr, i64, i64 } %w3\n"
       << "neg:\n"
       << "  %nidx = add i64 %idx, %ln\n"
       << "  %ninb = icmp ult i64 %nidx, %ln\n"
       << "  br i1 %ninb, label %neg_ok, label %done\n"
       << "neg_ok:\n"
       << "  %nep = getelementptr inbounds i64, ptr %p, i64 %nidx\n"
       << "  store i64 %val, ptr %nep\n"
       << "  br label %done\n"
       << "done:\n"
       << "  %d1 = insertvalue { ptr, i64, i64 } undef, ptr %p, 0\n"
       << "  %d2 = insertvalue { ptr, i64, i64 } %d1, i64 %ln, 1\n"
       << "  %d3 = insertvalue { ptr, i64, i64 } %d2, i64 %cap, 2\n"
       << "  ret { ptr, i64, i64 } %d3\n"
       << "}\n\n";

    // Inline NaN-boxing & VM helpers
    ss << "define internal i64 @nb_box_int(i64 %v) alwaysinline {\n"
       << "  %m = and i64 %v, " << nb.ptr_mask << "\n"
       << "  %r = or i64 %m, " << nb.int_tag << "\n"
       << "  ret i64 %r\n"
       << "}\n\n";

    ss << "define internal i64 @nb_unbox_int(i64 %v) alwaysinline {\n"
       << "  %s = shl i64 %v, 16\n"
       << "  %r = ashr i64 %s, 16\n"
       << "  ret i64 %r\n"
       << "}\n\n";

    ss << "define internal i1 @nb_is_int(i64 %v) alwaysinline {\n"
       << "  %t = lshr i64 %v, 48\n"
       << "  %r = icmp eq i64 %t, " << tag._int << "\n"
       << "  ret i1 %r\n"
       << "}\n\n";

    const uint64_t heap_tag_bits = static_cast<uint64_t>(tag._heap) << 48;
    ss << "define internal i1 @nb_is_heap(i64 %v) alwaysinline {\n"
       << "  %d = xor i64 %v, " << heap_tag_bits << "\n"
       << "  %r = icmp ult i64 %d, " << (nb.ptr_mask + 1ULL) << "\n"
       << "  ret i1 %r\n"
       << "}\n\n";

    // Compact shared internal helpers for LoadGlobal, LoadProperty IC, and DynArith.
    // keeps debug code small where LLVM would normally automatically handle this at higher opt tiers
    ss << "define internal i64 @aot_load_global(ptr %vm, i32 %idx) {\n"
       << "  %i64 = zext i32 %idx to i64\n"
       << "  %vbp = getelementptr inbounds i8, ptr %vm, i64 " << VMGlobalCacheValidStartOff << "\n"
       << "  %vep = getelementptr inbounds i8, ptr %vm, i64 " << VMGlobalCacheValidFinishOff << "\n"
       << "  %vb = load ptr, ptr %vbp\n"
       << "  %ve = load ptr, ptr %vep\n"
       << "  %vbi = ptrtoint ptr %vb to i64\n"
       << "  %vei = ptrtoint ptr %ve to i64\n"
       << "  %vlen = sub i64 %vei, %vbi\n"
       << "  %inb = icmp ult i64 %i64, %vlen\n"
       << "  br i1 %inb, label %chk, label %miss, !prof !7\n"
       << "chk:\n"
       << "  %vp = getelementptr inbounds i8, ptr %vb, i64 %i64\n"
       << "  %vv = load i8, ptr %vp\n"
       << "  %val = icmp ne i8 %vv, 0\n"
       << "  br i1 %val, label %hit, label %miss, !prof !7\n"
       << "hit:\n"
       << "  %cbp = getelementptr inbounds i8, ptr %vm, i64 " << VMGlobalCacheStartOff << "\n"
       << "  %cb = load ptr, ptr %cbp\n"
       << "  %cp = getelementptr inbounds i64, ptr %cb, i64 %i64\n"
       << "  %cv = load i64, ptr %cp\n"
       << "  ret i64 %cv\n"
       << "miss:\n"
       << "  %sv = tail call i64 @aot_load_global_slow(ptr %vm, i32 %idx) #0\n"
       << "  ret i64 %sv\n"
       << "}\n\n";

    ss << "define internal i64 @aot_load_prop(ptr %vm, i64 %ob, i32 %name_idx, ptr %g_shape, ptr %g_slot) {\n"
       << "  %ih = call i1 @nb_is_heap(i64 %ob)\n"
       << "  br i1 %ih, label %hp, label %slow, !prof !7\n"
       << "hp:\n"
       << "  %op = call ptr @nb_heap_ptr(i64 %ob)\n"
       << "  %gfp = getelementptr inbounds i8, ptr %op, i64 " << kHeapHeaderGcFastObjOff << "\n"
       << "  %gf = load i8, ptr %gfp, !tbaa !5\n"
       << "  %isgf = icmp eq i8 %gf, 1\n"
       << "  br i1 %isgf, label %obj, label %chk_gen, !prof !7\n"
       << "chk_gen:\n"
       << "  %ttp = getelementptr inbounds i8, ptr %op, i64 " << kHeapHeaderTypeTagOff << "\n"
       << "  %tt = load i8, ptr %ttp, !tbaa !5\n"
       << "  %iso = icmp eq i8 %tt, " << static_cast<int>(ValueTag::Object) << "\n"
       << "  br i1 %iso, label %obj_g, label %slow\n"
       << "obj_g:\n"
       << "  %dmp = getelementptr inbounds i8, ptr %op, i64 " << ObjDictModeOff << "\n"
       << "  %dm = load i8, ptr %dmp, !tbaa !5\n"
       << "  %lmp = getelementptr inbounds i8, ptr %op, i64 " << ObjLazyFieldMaskOff << "\n"
       << "  %lm = load i64, ptr %lmp, !tbaa !5\n"
       << "  %ndm = icmp eq i8 %dm, 0\n"
       << "  %nlm = icmp eq i64 %lm, 0\n"
       << "  %ok1 = and i1 %ndm, %nlm\n"
       << "  br i1 %ok1, label %obj, label %slow\n"
       << "obj:\n"
       << "  %csh = load ptr, ptr %g_shape, !tbaa !4\n"
       << "  %oshp = getelementptr inbounds i8, ptr %op, i64 " << ObjShapeOff << "\n"
       << "  %osh = load ptr, ptr %oshp, !tbaa !5\n"
       << "  %eqs = icmp eq ptr %csh, %osh\n"
       << "  br i1 %eqs, label %fast, label %slow, !prof !7\n"
       << "fast:\n"
       << "  %sl32 = load i32, ptr %g_slot, !tbaa !4\n"
       << "  %sl64 = zext i32 %sl32 to i64\n"
       << "  %fbp = getelementptr inbounds i8, ptr %op, i64 " << ObjFieldsStartOff << "\n"
       << "  %fb = load ptr, ptr %fbp, !tbaa !5\n"
       << "  %fp = getelementptr inbounds i64, ptr %fb, i64 %sl64\n"
       << "  %fv = load i64, ptr %fp, !tbaa !6\n"
       << "  ret i64 %fv\n"
       << "slow:\n"
       << "  %sv = tail call i64 @aot_load_prop_slow(ptr %vm, i64 %ob, i32 %name_idx, ptr %g_shape, ptr %g_slot) #0\n"
       << "  ret i64 %sv\n"
       << "}\n\n";

    auto emit_dyn_binop_helper = [&](const char *fname, const char *slow_fn, int kind) {
        ss << "define internal i64 @" << fname << "(ptr %vm, i64 %a, i64 %b) {\n"
           << "  %ia = call i1 @nb_is_int(i64 %a)\n"
           << "  %ib = call i1 @nb_is_int(i64 %b)\n"
           << "  %both = and i1 %ia, %ib\n"
           << "  br i1 %both, label %fast, label %slow, !prof !7\n"
           << "fast:\n"
           << "  %ua = call i64 @nb_unbox_int(i64 %a)\n"
           << "  %ub = call i64 @nb_unbox_int(i64 %b)\n";
        if (kind == 0 || kind == 1) { // add / sub
            ss << "  %rv = " << (kind == 0 ? "add" : "sub") << " i64 %ua, %ub\n"
               << "  %sh = shl i64 %rv, 16\n"
               << "  %as = ashr i64 %sh, 16\n"
               << "  %ov = icmp ne i64 %as, %rv\n"
               << "  br i1 %ov, label %slow, label %ok, !prof !8\n";
        } else if (kind == 2) { // mul
            ss << "  %pr = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 %ua, i64 %ub)\n"
               << "  %rv = extractvalue { i64, i1 } %pr, 0\n"
               << "  %ov64 = extractvalue { i64, i1 } %pr, 1\n"
               << "  %sh = shl i64 %rv, 16\n"
               << "  %as = ashr i64 %sh, 16\n"
               << "  %ov48 = icmp ne i64 %as, %rv\n"
               << "  %ov = or i1 %ov64, %ov48\n"
               << "  br i1 %ov, label %slow, label %ok, !prof !8\n";
        } else { // mod
            ss << "  %z = icmp eq i64 %ub, 0\n"
               << "  br i1 %z, label %slow, label %nz, !prof !8\n"
               << "nz:\n"
               << "  %rv = srem i64 %ua, %ub\n"
               << "  br label %ok\n";
        }
        ss << "ok:\n"
           << "  %bx = call i64 @nb_box_int(i64 %rv)\n"
           << "  ret i64 %bx\n"
           << "slow:\n"
           << "  %sv = tail call i64 @" << slow_fn << "(ptr %vm, i64 %a, i64 %b) #0\n"
           << "  ret i64 %sv\n"
           << "}\n\n";
    };
    emit_dyn_binop_helper("aot_dyn_add", "aot_dyn_add_slow", 0);
    emit_dyn_binop_helper("aot_dyn_sub", "aot_dyn_sub_slow", 1);
    emit_dyn_binop_helper("aot_dyn_mul", "aot_dyn_mul_slow", 2);
    emit_dyn_binop_helper("aot_dyn_mod", "aot_dyn_mod_slow", 3);

    ss << "define internal i64 @aot_dyn_mod_m31(ptr %vm, i64 %a) {\n"
       << "  %ia = call i1 @nb_is_int(i64 %a)\n"
       << "  br i1 %ia, label %fast, label %slow, !prof !7\n"
       << "fast:\n"
       << "  %ua = call i64 @nb_unbox_int(i64 %a)\n"
       << "  %nn = icmp sge i64 %ua, 0\n"
       << "  br i1 %nn, label %pos, label %neg, !prof !7\n"
       << "pos:\n"
       << "  %lo1 = and i64 %ua, 2147483647\n"
       << "  %hi1 = lshr i64 %ua, 31\n"
       << "  %t1 = add nuw nsw i64 %lo1, %hi1\n"
       << "  %lo2 = and i64 %t1, 2147483647\n"
       << "  %hi2 = lshr i64 %t1, 31\n"
       << "  %t2 = add nuw nsw i64 %lo2, %hi2\n"
       << "  %ism = icmp eq i64 %t2, 2147483647\n"
       << "  %rp = select i1 %ism, i64 0, i64 %t2\n"
       << "  %bxp = call i64 @nb_box_int(i64 %rp)\n"
       << "  ret i64 %bxp\n"
       << "neg:\n"
       << "  %rn = srem i64 %ua, 2147483647\n"
       << "  %bxn = call i64 @nb_box_int(i64 %rn)\n"
       << "  ret i64 %bxn\n"
       << "slow:\n"
       << "  %sv = tail call i64 @aot_dyn_mod_slow(ptr %vm, i64 %a, i64 " << Value::make_int(2147483647LL).raw_bits() << ") #0\n"
       << "  ret i64 %sv\n"
       << "}\n\n";

    ss << "define internal ptr @nb_heap_ptr(i64 %v) alwaysinline {\n"
       << "  %d = xor i64 %v, " << heap_tag_bits << "\n"
       << "  %p = inttoptr i64 %d to ptr\n"
       << "  ret ptr %p\n"
       << "}\n\n";

    ss << "define internal i64 @nb_box_bool(i1 %b) alwaysinline {\n"
       << "  %z = zext i1 %b to i64\n"
       << "  %r = or i64 %z, " << nb.bool_tag << "\n"
       << "  ret i64 %r\n"
       << "}\n\n";

    ss << "define internal i64 @nb_box_float(double %d) alwaysinline {\n"
       << "  %u = fcmp uno double %d, %d\n"
       << "  %b = bitcast double %d to i64\n"
       << "  %r = select i1 %u, i64 9221120237041090560, i64 %b\n"
       << "  ret i64 %r\n"
       << "}\n\n";

    ss << "define internal double @nb_to_double(i64 %v) alwaysinline {\n"
       << "  %ii = call i1 @nb_is_int(i64 %v)\n"
       << "  br i1 %ii, label %int_c, label %flt_c\n"
       << "int_c:\n"
       << "  %iv = call i64 @nb_unbox_int(i64 %v)\n"
       << "  %fd = sitofp i64 %iv to double\n"
       << "  ret double %fd\n"
       << "flt_c:\n"
       << "  %dd = bitcast i64 %v to double\n"
       << "  ret double %dd\n"
       << "}\n\n";

    // inline truthiness check (fast for bool/int/none, slow fallback for heap/float)
    ss << "define internal i1 @nb_is_truthy(ptr %vm, i64 %v) alwaysinline {\n"
       << "  %tag = lshr i64 %v, 48\n"
       << "  %is_bool = icmp eq i64 %tag, " << tag._bool << "\n"
       << "  br i1 %is_bool, label %l_bool, label %l_chk_int\n"
       << "l_bool:\n"
       << "  %bv = trunc i64 %v to i1\n"
       << "  ret i1 %bv\n"
       << "l_chk_int:\n"
       << "  %is_int = icmp eq i64 %tag, " << tag._int << "\n"
       << "  br i1 %is_int, label %l_int, label %l_chk_none\n"
       << "l_int:\n"
       << "  %iv = and i64 %v, " << nb.ptr_mask << "\n"
       << "  %nz = icmp ne i64 %iv, 0\n"
       << "  ret i1 %nz\n"
       << "l_chk_none:\n"
       << "  %is_none = icmp eq i64 %tag, " << tag._none << "\n"
       << "  br i1 %is_none, label %l_none, label %l_slow\n"
       << "l_none:\n"
       << "  ret i1 false\n"
       << "l_slow:\n"
       << "  %endp_ptr = getelementptr i8, ptr %vm, i64 " << VMStackFinishOff << "\n"
       << "  %endp = load ptr, ptr %endp_ptr\n"
       << "  store i64 %v, ptr %endp\n"
       << "  %endp1 = getelementptr i8, ptr %endp, i64 8\n"
       << "  store ptr %endp1, ptr %endp_ptr\n"
       << "  %r = call i64 @jit_check_truthy(ptr %vm)\n"
       << "  %rb = icmp ne i64 %r, 0\n"
       << "  ret i1 %rb\n"
       << "}\n\n";

    // inline return, pop top CallFrame, write ret_val to slot_base, update stack.end.
    ss << "define internal void @vm_inline_return(ptr %vm, i64 %ret_val) alwaysinline {\n"
       << "  %ff_ptr = getelementptr i8, ptr %vm, i64 " << FramesFinishOff << "\n"
       << "  %ff_old = load ptr, ptr %ff_ptr\n"
       << "  %ff = getelementptr i8, ptr %ff_old, i64 " << (-FrameSize) << "\n"
       << "  store ptr %ff, ptr %ff_ptr\n"
       << "  %sb_ptr = getelementptr i8, ptr %ff, i64 " << SlotBaseOff << "\n"
       << "  %sb_idx = load i64, ptr %sb_ptr\n"
       << "  %st_start_ptr = getelementptr i8, ptr %vm, i64 " << VMStackStartOff << "\n"
       << "  %st_start = load ptr, ptr %st_start_ptr\n"
       << "  %dst = getelementptr i64, ptr %st_start, i64 %sb_idx\n"
       << "  store i64 %ret_val, ptr %dst\n"
       << "  %new_end = getelementptr i64, ptr %dst, i64 1\n"
       << "  %st_end_ptr = getelementptr i8, ptr %vm, i64 " << VMStackFinishOff << "\n"
       << "  store ptr %new_end, ptr %st_end_ptr\n"
       << "  ret void\n"
       << "}\n\n";

    // reload slot_base pointer from vm->stack.begin + sb_idx * 8
    ss << "define internal ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 %slot) alwaysinline {\n"
       << "  %st_start_ptr = getelementptr i8, ptr %vm, i64 " << VMStackStartOff << "\n"
       << "  %st_start = load ptr, ptr %st_start_ptr\n"
       << "  %idx = add i64 %sb_idx, %slot\n"
       << "  %p = getelementptr i64, ptr %st_start, i64 %idx\n"
       << "  ret ptr %p\n"
       << "}\n\n";

    // set vm->stack.end = vm->stack.begin + (sb_idx + num_slots) * 8
    ss << "define internal ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 %num_slots) alwaysinline {\n"
       << "  %p = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 %num_slots)\n"
       << "  %st_end_ptr = getelementptr i8, ptr %vm, i64 " << VMStackFinishOff << "\n"
       << "  store ptr %p, ptr %st_end_ptr\n"
       << "  ret ptr %p\n"
       << "}\n\n";

    out_.append(ss.str());
}

void LlvmModuleEmitter::emit_module_entry(
    const nari::bytecode::Chunk &chunk,
    const std::vector<uint8_t> &chunk_bytes,
    const std::string &source_path,
    const std::vector<LlvmFunctionDesc> &functions,
    const std::vector<LlvmLeafDesc> &leaves
) {
    // Emit chunk_bytes as a compact LLVM byte-string constant.
    auto emit_bytes_const = [&](const char *name, const uint8_t *data, size_t len) {
        out_.append("@");
        out_.append(name);
        out_.append(" = private unnamed_addr constant [");
        out_.append(std::to_string(len));
        out_.append(" x i8] c\"");
        char hex[4];
        for (size_t i = 0; i < len; ++i) {
            uint8_t c = data[i];
            if (c >= 32 && c < 127 && c != '"' && c != '\\') {
                out_.push_back(static_cast<char>(c));
            } else {
                std::snprintf(hex, sizeof(hex), "\\%02X", c);
                out_.append(hex);
            }
        }
        out_.append("\", align 8\n");
    };

    if (chunk_bytes.empty()) {
        line("@nari_aot_chunk_data = private unnamed_addr constant [1 x i8] zeroinitializer, align 8");
    } else {
        emit_bytes_const("nari_aot_chunk_data", chunk_bytes.data(), chunk_bytes.size());
    }

    std::vector<uint8_t> src_bytes(source_path.begin(), source_path.end());
    src_bytes.push_back(0);
    emit_bytes_const("nari_aot_source_path", src_bytes.data(), src_bytes.size());

    // struct NariAotFunction { i32 func_index, i32 reserved, ptr entry, ptr fast_entry }
    line("%struct.NariAotFunction = type { i32, i32, ptr, ptr }");
    line("%struct.NariAotLeafFunction = type { i32, i32, ptr }");
    if (functions.empty()) {
        line("@nari_aot_fn_table = private unnamed_addr constant [1 x %struct.NariAotFunction] zeroinitializer, align 8");
    } else {
        out_.append("@nari_aot_fn_table = private unnamed_addr constant [");
        out_.append(std::to_string(functions.size()));
        out_.append(" x %struct.NariAotFunction] [\n");
        for (size_t i = 0; i < functions.size(); ++i) {
            out_.append("  %struct.NariAotFunction { i32 ");
            out_.append(std::to_string(functions[i].func_index));
            out_.append(", i32 0, ptr @");
            out_.append(functions[i].symbol);
            out_.append(", ptr ");
            if (functions[i].fast_symbol.empty()) {
                out_.append("null");
            } else {
                out_.append("@");
                out_.append(functions[i].fast_symbol);
            }
            out_.append(i + 1 < functions.size() ? " },\n" : " }\n");
        }
        out_.append("], align 8\n");
    }

    if (leaves.empty()) {
        line("@nari_aot_leaf_table = private unnamed_addr constant [1 x %struct.NariAotLeafFunction] zeroinitializer, align 8");
    } else {
        out_.append("@nari_aot_leaf_table = private unnamed_addr constant [");
        out_.append(std::to_string(leaves.size()));
        out_.append(" x %struct.NariAotLeafFunction] [\n");
        for (size_t i = 0; i < leaves.size(); ++i) {
            out_.append("  %struct.NariAotLeafFunction { i32 ");
            out_.append(std::to_string(leaves[i].func_index));
            out_.append(", i32 0, ptr @");
            out_.append(leaves[i].symbol);
            out_.append(i + 1 < leaves.size() ? " },\n" : " }\n");
        }
        out_.append("], align 8\n");
    }

    // struct NariAotModule { i32 abi_version, i32 flags, ptr chunk_data, i64 chunk_size,
    //                        ptr functions, i64 function_count, ptr source_path,
    //                        ptr leaf_functions, i64 leaf_function_count }
    line("%struct.NariAotModule = type { i32, i32, ptr, i64, ptr, i64, ptr, ptr, i64 }");
    std::ostringstream ms;
    ms << "@nari_aot_module = private unnamed_addr constant %struct.NariAotModule {\n"
       << "  i32 " << NARI_AOT_ABI_VERSION << ",\n"
       << "  i32 0,\n"
       << "  ptr @nari_aot_chunk_data,\n"
       << "  i64 " << chunk_bytes.size() << ",\n"
       << "  ptr @nari_aot_fn_table,\n"
       << "  i64 " << functions.size() << ",\n"
       << "  ptr @nari_aot_source_path,\n"
       << "  ptr @nari_aot_leaf_table,\n"
       << "  i64 " << leaves.size() << "\n"
       << "}, align 8\n\n";
    ms << "define i32 @main(i32 %argc, ptr %argv) {\n"
       << "  %rc = call i32 @nari_aot_run(ptr @nari_aot_module, i32 %argc, ptr %argv)\n"
       << "  ret i32 %rc\n"
       << "}\n";

    // emit selective builtin tables so --gc-sections drops all unused builtins
    std::unordered_set<std::string> used_names;
    used_names.insert("__format_value");
    std::unordered_set<uint16_t> used_internal_ids;
    auto add_str_idx = [&](uint16_t sidx) {
        if (sidx < chunk.strings.size()) {
            const std::string &s = chunk.strings[sidx];
            used_names.insert(s);
            if (s.rfind("<std>/", 0) == 0) {
                const auto &native = native_module_exports(nari::module_origin_for_std_name(s.substr(6)));
                for (const auto &e : native) {
                    used_internal_ids.insert(e.builtin_id);
                }
            }
        }
    };
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        if (code.empty()) continue;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (sz == 0) break;
            if (pc + 3 <= code.size()) {
                uint16_t op16 = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2]);
                switch (op) {
                    case OpCode::OP_LOAD_BUILTIN:
                        used_internal_ids.insert(op16);
                        break;
                    case OpCode::OP_LOAD_CONST:
                        if (op16 < fn.constants.size() && fn.constants[op16].type == Constant::Type::STRING) {
                            add_str_idx(static_cast<uint16_t>(fn.constants[op16].string_idx));
                        }
                        break;
                    case OpCode::OP_LOAD_GLOBAL:
                    case OpCode::OP_STORE_GLOBAL:
                    case OpCode::OP_STR_APPEND_GLOBAL:
                    case OpCode::OP_GET_PROPERTY:
                    case OpCode::OP_SET_PROPERTY:
                    case OpCode::OP_CALL_METHOD:
                    case OpCode::OP_OBJECT_SET:
                    case OpCode::OP_NEW_INSTANCE:
                    case OpCode::OP_CHECK_TYPE:
                        add_str_idx(op16);
                        break;
                    default:
                        break;
                }
            }
            pc += sz;
        }
    }

    struct NamedB {
        const char *name;
        const char *sym;
    };
    struct IntB {
        uint32_t id;
        const char *name;
        const char *sym;
    };
    std::vector<NamedB> used_globals;
    std::vector<NamedB> used_methods;
    std::vector<IntB> used_internals;
    std::unordered_set<std::string> declared_thunks;

#define COLLECT_AOT_GLOBAL(bname, method) \
    if (used_names.count(bname)) { \
        used_globals.push_back({ bname, "nari_aot_bg_" #method }); \
    }
    BUILTIN_FUNCTIONS(COLLECT_AOT_GLOBAL)
#undef COLLECT_AOT_GLOBAL

#define COLLECT_AOT_METHOD(bname, method) \
    if (used_names.count(bname)) { \
        used_methods.push_back({ bname, "nari_aot_bm_" #method }); \
    }
    METHOD_ONLY_BUILTINS(COLLECT_AOT_METHOD)
#undef COLLECT_AOT_METHOD

#define COLLECT_AOT_INTERNAL(bname, method) \
    if (used_internal_ids.count(static_cast<uint16_t>(InternalBuiltin::method)) || used_names.count(bname)) { \
        used_internals.push_back({ static_cast<uint32_t>(InternalBuiltin::method), bname, "nari_aot_bi_" #method }); \
    }
    INTERNAL_BUILTIN_ALL_LISTS(COLLECT_AOT_INTERNAL)
#undef COLLECT_AOT_INTERNAL

    auto declare_thunk = [&](const char *sym) {
        if (declared_thunks.insert(sym).second) {
            line(std::string("declare i64 @") + sym + "(ptr, ptr, i64, ptr)");
        }
    };
    size_t bstr_id = 0;
    auto emit_bstr = [&](const char *s) -> std::string {
        std::string gname = "@.nbstr_" + std::to_string(bstr_id++);
        size_t slen = std::strlen(s);
        out_.append(gname);
        out_.append(" = private unnamed_addr constant [");
        out_.append(std::to_string(slen + 1));
        out_.append(" x i8] c\"");
        for (size_t i = 0; i < slen; ++i) {
            uint8_t c = static_cast<uint8_t>(s[i]);
            if (c >= 32 && c < 127 && c != '"' && c != '\\') {
                out_.push_back(static_cast<char>(c));
            } else {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "\\%02X", c);
                out_.append(hex);
            }
        }
        out_.append("\\00\", align 1\n");
        return gname;
    };

    line("%struct.NariAotNamedBuiltin = type { ptr, ptr }");
    line("%struct.NariAotInternalBuiltin = type { i32, i32, ptr, ptr }");

    auto emit_named_table = [&](const char *tbl_sym, const char *cnt_sym, const std::vector<NamedB> &items) {
        if (items.empty()) {
            line(std::string("@") + tbl_sym + " = constant [1 x %struct.NariAotNamedBuiltin] zeroinitializer, align 8");
        } else {
            std::vector<std::string> str_syms;
            str_syms.reserve(items.size());
            for (const auto &it : items) {
                declare_thunk(it.sym);
                str_syms.push_back(emit_bstr(it.name));
            }
            out_.append("@");
            out_.append(tbl_sym);
            out_.append(" = constant [");
            out_.append(std::to_string(items.size()));
            out_.append(" x %struct.NariAotNamedBuiltin] [\n");
            for (size_t i = 0; i < items.size(); ++i) {
                out_.append("  %struct.NariAotNamedBuiltin { ptr ");
                out_.append(str_syms[i]);
                out_.append(", ptr @");
                out_.append(items[i].sym);
                out_.append(i + 1 < items.size() ? " },\n" : " }\n");
            }
            out_.append("], align 8\n");
        }
        line(std::string("@") + cnt_sym + " = constant i64 " + std::to_string(items.size()) + ", align 8");
    };

    emit_named_table("nari_aot_global_builtins", "nari_aot_global_builtin_count", used_globals);
    emit_named_table("nari_aot_method_builtins", "nari_aot_method_builtin_count", used_methods);

    if (used_internals.empty()) {
        line("@nari_aot_internal_builtins = constant [1 x %struct.NariAotInternalBuiltin] zeroinitializer, align 8");
    } else {
        std::vector<std::string> str_syms;
        str_syms.reserve(used_internals.size());
        for (const auto &it : used_internals) {
            declare_thunk(it.sym);
            str_syms.push_back(emit_bstr(it.name));
        }
        out_.append("@nari_aot_internal_builtins = constant [");
        out_.append(std::to_string(used_internals.size()));
        out_.append(" x %struct.NariAotInternalBuiltin] [\n");
        for (size_t i = 0; i < used_internals.size(); ++i) {
            out_.append("  %struct.NariAotInternalBuiltin { i32 ");
            out_.append(std::to_string(used_internals[i].id));
            out_.append(", i32 0, ptr ");
            out_.append(str_syms[i]);
            out_.append(", ptr @");
            out_.append(used_internals[i].sym);
            out_.append(i + 1 < used_internals.size() ? " },\n" : " }\n");
        }
        out_.append("], align 8\n");
    }
    line("@nari_aot_internal_builtin_count = constant i64 " + std::to_string(used_internals.size()) + ", align 8");
    if (sharded_) {
        for (const auto &fd : functions) {
            if (!defined_fn_funcs_.count(fd.func_index)) {
                line("declare void @" + fd.symbol + "(ptr)");
            }
            if (!fd.fast_symbol.empty() && !defined_fast_funcs_.count(fd.func_index)) {
                line("declare hidden i64 @" + fd.fast_symbol + "(ptr, i64, i64, i64)");
            }
        }
    }
    emit_cross_shard_fast_decls();
    emit_common_metadata();
    out_.append(ms.str());
}

void LlvmModuleEmitter::emit_cross_shard_fast_decls() {
    if (!sharded_) {
        return;
    }
    for (const auto &kv : called_fast_funcs_) {
        if (!defined_fast_funcs_.count(kv.first)) {
            std::string decl = "declare hidden fastcc i64 @nari_aot_fast_" + std::to_string(kv.first) + "(ptr";
            for (uint32_t a = 0; a < kv.second; ++a) {
                decl += ", i64";
            }
            decl += ")";
            line(decl);
        }
    }
}

void LlvmModuleEmitter::emit_common_metadata() {
    for (const std::string &g : module_globals_) {
        line(g);
    }
    line("attributes #0 = { cold }");
    line("!0 = !{!\"nari_tbaa\"}");
    line("!1 = !{!\"vm_meta\", !0, i64 0}");
    line("!2 = !{!\"heap_hdr\", !0, i64 0}");
    line("!3 = !{!\"val_elem\", !0, i64 0}");
    line("!4 = !{!1, !1, i64 0}");
    line("!5 = !{!2, !2, i64 0}");
    line("!6 = !{!3, !3, i64 0}");
    line("!7 = !{!\"branch_weights\", i32 2000, i32 1}");
    line("!8 = !{!\"branch_weights\", i32 1, i32 2000}");
    line("!9 = distinct !{!9, !10}");
    line("!10 = !{!\"llvm.loop.unroll.full\"}");
    line("!11 = !{!\"llvm.loop.unroll.count\", i32 2}");
}

void LlvmModuleEmitter::emit_shard_footer() {
    emit_cross_shard_fast_decls();
    emit_common_metadata();
}

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
