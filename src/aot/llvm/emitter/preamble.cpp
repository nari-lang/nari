// clang-format off

#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <unordered_map>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {

using namespace detail;

LlvmModuleEmitter::LlvmModuleEmitter(const std::string &source_name, bool sharded, bool minimal_entry, bool debug_codegen)
    : source_name_(source_name), sharded_(sharded), minimal_entry_(minimal_entry), debug_codegen_(debug_codegen) {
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

void LlvmModuleEmitter::emit_private_bytes_global(const std::string &symbol, const uint8_t *data, size_t len, int align) {
    std::string decl = symbol + " = private unnamed_addr constant [" + std::to_string(len) + " x i8] c\"";
    char hex[4];
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = data[i];
        if (c >= 32 && c < 127 && c != '"' && c != '\\') {
            decl.push_back(static_cast<char>(c));
        } else {
            std::snprintf(hex, sizeof(hex), "\\%02X", c);
            decl += hex;
        }
    }
    decl += "\", align " + std::to_string(align);
    module_globals_.push_back(std::move(decl));
}

void LlvmModuleEmitter::emit_preamble() {
    TextBuilder ss;
    ss.append("; Nari LLVM IR module\n");
    ss.append("source_filename = \"").append(source_name_).append("\"\n");
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    ss.append("target datalayout = \"e-m:w-p270:32:32-p271:32:32-p272:64:64-p:64:64-i32:32-i64:64-i128:128-n32:64-S128-Fn32\"\n");
    ss.append("target triple = \"aarch64-pc-windows-msvc\"\n\n");
#else
    ss.append("target datalayout = \"e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n");
    ss.append("target triple = \"x86_64-pc-windows-msvc\"\n\n");
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    ss.append("target datalayout = \"e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32\"\n");
    ss.append("target triple = \"arm64-apple-macosx11.0.0\"\n\n");
#else
    ss.append("target datalayout = \"e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n");
    ss.append("target triple = \"x86_64-apple-macosx11.0.0\"\n\n");
#endif
#elif defined(__aarch64__)
    ss.append("target datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128-Fn32\"\n");
    ss.append("target triple = \"aarch64-unknown-linux-gnu\"\n\n");
#else
    ss.append("target datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n");
    ss.append("target triple = \"x86_64-pc-linux-gnu\"\n\n");
#endif

    // runtime entry point and LLVM intrinsics
    ss.append("declare i32 @nari_aot_run(ptr, i32, ptr)\n");
    ss.append("declare i32 @nari_aot_run_minimal(ptr, i32, ptr)\n");
    ss.append("declare void @nari_aot_load_types(ptr, ptr)\n");
    ss.append("declare void @nari_aot_load_classes(ptr, ptr)\n");
    ss.append("declare void @nari_aot_load_enums(ptr, ptr)\n");
    ss.append("declare i32 @nari_aot_instantiate_class(ptr, ptr, i64, ptr, i64, ptr)\n");
    ss.append("declare void @nari_aot_register_enums(ptr)\n");
    ss.append("declare ptr @nari_aot_static_fields()\n");
    ss.append("declare void @nari_aot_run_event_loop(ptr)\n");
    ss.append("declare i64 @nari_aot_make_variant(ptr, i64, ptr, i64)\n");
    ss.append("declare i64 @nari_aot_delegate_call(ptr, i64, ptr, i64)\n");
    ss.append("declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n\n");

    // External C runtime helpers (defined in libnari_runtime_min.a / libnari_runtime.a)
    auto declare_fns = [&](const char *ret, const char *params, std::initializer_list<const char *> names) {
        for (const char *name : names) {
            ss.append("declare ").append(ret).append(" @").append(name).append(params).append("\n");
        }
    };
    declare_fns("void", "(ptr, i32)", {
        "jit_reserve",      "jit_load_const",      "jit_load_var",          "jit_store_var",    "jit_load_global",
        "jit_store_global", "jit_load_capture",    "jit_store_capture",     "jit_load_builtin", "jit_close_upvalues",
        "jit_call_spread",  "jit_method_substr",   "jit_make_array",        "jit_get_property", "jit_set_property",
        "jit_str_concat_n", "jit_str_append_slot", "jit_str_append_global", "jit_format_value", "jit_object_set"
    });
    declare_fns("void", "(ptr)", {
         "jit_load_this",        "jit_add_op",         "jit_sub_op",        "jit_mul_op",                "jit_div_op",
         "jit_mod_op",           "jit_neg_op",         "jit_pow",           "jit_bit_and",               "jit_bit_or", 
         "jit_bit_xor",          "jit_bit_not",        "jit_lshift",        "jit_rshift",                "jit_eq",
         "jit_ne",               "jit_strict_eq",      "jit_strict_ne",     "jit_lt",                    "jit_le", 
         "jit_gt",               "jit_ge",             "jit_call_typeof",   "jit_call_to_number",        "jit_method_starts_with",
         "jit_method_split",     "jit_method_has_key", "jit_array_push",    "jit_array_spread",          "jit_iter_array",
         "jit_get_index",        "jit_set_index",      "jit_str_concat",    "jit_str_concat_chain_head", "jit_str_concat_inplace",
         "jit_substr_to_number", "jit_variant_tag",    "jit_variant_enum",  "jit_variant_data",          "jit_object_spread",
         "jit_throw",            "jit_spawn",          "jit_make_kv_pairs", "jit_safepoint_keep",        "free"
    });
    declare_fns("i64", "(ptr)", {"jit_check_truthy"});
    declare_fns("void", "(ptr, i32, i32)", {"jit_call_value", "jit_call_method", "jit_new_instance", "jit_make_regex"});
    declare_fns("void", "(ptr, i32, ptr)", {"aot_make_object_site"});
    declare_fns("void", "(ptr, ptr)", {"jit_make_closure"});
    declare_fns("ptr", "(ptr, ptr, i32, i64, i64)", {"aot_object_shape_for_site"});
    declare_fns("i64", "(ptr, i32, ptr, i64)", {"aot_str_concat_to_buf"});
    declare_fns("i64", "(i64)", {"aot_coerce_index_raw"});
    declare_fns("i64", "(i64, i64)", {"aot_substr_to_number_raw", "aot_str_concat_str_int_raw"});
    declare_fns("i64", "(ptr, i64, i8, ptr, ptr, i64)", {"aot_split_1char_to_slices"});
    declare_fns("i64", "(ptr, i64, i64)", {"aot_slice_substr_to_number_raw", "aot_obj_get_raw"});
    declare_fns("i32", "(ptr, i64, i64)", {"aot_obj_has_key_raw"});
    declare_fns("i32", "(ptr, i64, i64, i64)", {"aot_obj_set_raw"});
    declare_fns("i64", "(ptr, i64)", {"aot_result_unwrap_raw", "aot_make_string_from_buf"});
    declare_fns("i64", "(ptr, i64, i64, i32)", {"aot_json_stringify_unwrap_raw", "aot_json_parse_unwrap_raw"});
    declare_fns("i32", "(ptr, i64, i32)", {"aot_json_check_stringify_raw", "aot_json_check_parse_raw"});
    declare_fns("ptr", "(ptr, i64)", {"aot_json_buf_put_int", "realloc"});
    declare_fns("ptr", "(ptr, ptr, i64)", {"aot_json_buf_put_str"});
    declare_fns("i32", "(i64, ptr, i32, ptr)", {"aot_json_parse_scalar_raw"});
    declare_fns("i64", "(ptr, i32)", {"aot_load_global_slow"});
    declare_fns("i64", "(ptr, i64, i32, ptr, ptr)", {"aot_load_prop_slow"});
    declare_fns("i64", "(ptr, i64, i64, i64, i64)", {"aot_call_delegate_3_raw", "aot_call_delegate_3_prepared"});
    declare_fns("void", "(ptr, i64)", {"aot_delegate_prepare"});
    declare_fns("i64", "(i64, i64, i64)", {"aot_make_array_3_raw"});
    declare_fns("i64", "(ptr, ptr, ptr, i64)", {"aot_call_builtin", "aot_call_builtin_throw"});
    declare_fns("i64", "(ptr, i32, i32, i64, i64, i64, i64, i64, i64, i64)", {"aot_call_user_slow"});
    declare_fns("void", "(ptr, i32, i64)", {"jit_check_type", "jit_check_type_aot"});
    declare_fns("i64", "(ptr, i32, i64, i64, i64, i64)", {"jit_make_object_shaped_raw"});
    declare_fns("i64", "(ptr, i32, i64, i64, i64, i64, i64, i64)", {"jit_make_object_shaped_raw6"});
    if (!minimal_entry_) {
        ss.append("declare void @llvm.prefetch.p0(ptr, i32, i32, i32)\n");
        ss.append("declare void @nari_aot_gc_grow_tracked(ptr)\n");
#if defined(_WIN32)
        ss.append("@nari_aot_object_pool_ptr = external global ptr\n");
        ss.append("@nari_aot_gc_singleton_ptr = external global ptr\n");
#else
        ss.append("@_ZN16PooledHeapObjectI9ObjectObjE4poolE = external global i8\n");
        ss.append("@_ZN16GarbageCollector9singletonE = external global i8\n");
#endif
    }
    declare_fns("ptr", "(ptr, ptr, i32, i64, i64, i64)", {"aot_object_shape_for_site6"});
    declare_fns("i64", "(i32)", {"jit_make_array_reserved_raw"});
    declare_fns("ptr", "(i64)", {"malloc"});
    ss.append("declare void @llvm.memcpy.p0.p0.i64(ptr noalias nocapture writeonly, ptr noalias nocapture readonly, i64, i1 immarg)\n\n");

    ss.append("define internal i64 @nb_box_bool(i1 %b) alwaysinline {\n")
        .append("  %z = zext i1 %b to i64\n")
        .append("  %r = or i64 %z, ")
        .append(nb.bool_tag)
        .append("\n")
        .append("  ret i64 %r\n")
        .append("}\n\n");

    if (!minimal_entry_) {

        // cold slow paths for dynamic arithmetic
        for (const char *opname : {"add", "sub", "mul", "mod"}) {
            ss.append("define internal i64 @aot_dyn_")
                .append(opname)
                .append("_slow(ptr %vm, i64 %a, i64 %b) #0 noinline {\n")
                .append("  %bgp = getelementptr i8, ptr %vm, i64 ")
                .append(VMStackStartOff)
                .append("\n")
                .append("  %edp = getelementptr i8, ptr %vm, i64 ")
                .append(VMStackFinishOff)
                .append("\n")
                .append("  %bg = load ptr, ptr %bgp\n")
                .append("  %ed = load ptr, ptr %edp\n")
                .append("  %bgi = ptrtoint ptr %bg to i64\n")
                .append("  %edi = ptrtoint ptr %ed to i64\n")
                .append("  %df = sub i64 %edi, %bgi\n")
                .append("  %sb = lshr i64 %df, 3\n")
                .append("  store i64 %a, ptr %ed\n")
                .append("  %p1 = getelementptr i64, ptr %ed, i64 1\n")
                .append("  store i64 %b, ptr %p1\n")
                .append("  %ne = getelementptr i64, ptr %ed, i64 2\n")
                .append("  store ptr %ne, ptr %edp\n")
                .append("  call void @jit_")
                .append(opname)
                .append("_op(ptr %vm)\n")
                .append("  %bg2 = load ptr, ptr %bgp\n")
                .append("  %ed2 = load ptr, ptr %edp\n")
                .append("  %top = getelementptr i8, ptr %ed2, i64 -8\n")
                .append("  %res = load i64, ptr %top\n")
                .append("  %rst = getelementptr i64, ptr %bg2, i64 %sb\n")
                .append("  store ptr %rst, ptr %edp\n")
                .append("  ret i64 %res\n")
                .append("}\n\n");
        }

        // Cold growth helpers for local int arrays return updated
        // { ptr, cap } / { ptr, len, cap } by value so allocas stay in registers.
        auto emit_ua_grow = [&](const char *fname, int elem_shift) {
            ss.append("define internal { ptr, i64 } @")
                .append(fname)
                .append("(ptr %cur, ptr %sbuf, i64 %len, i64 %cap, i64 %need) #0 noinline {\n")
                .append("  %dbl = shl i64 %cap, 1\n")
                .append("  %gt = icmp sgt i64 %dbl, %need\n")
                .append("  %ncap = select i1 %gt, i64 %dbl, i64 %need\n")
                .append("  %bytes = shl i64 %ncap, ")
                .append(elem_shift)
                .append("\n")
                .append("  %is_st = icmp eq ptr %cur, %sbuf\n")
                .append("  br i1 %is_st, label %from_stack, label %from_heap\n")
                .append("from_stack:\n")
                .append("  %nb = call ptr @malloc(i64 %bytes)\n")
                .append("  %cbytes = shl i64 %len, ")
                .append(elem_shift)
                .append("\n")
                .append("  call void @llvm.memcpy.p0.p0.i64(ptr %nb, ptr %sbuf, i64 %cbytes, i1 false)\n")
                .append("  %r1 = insertvalue { ptr, i64 } undef, ptr %nb, 0\n")
                .append("  %r2 = insertvalue { ptr, i64 } %r1, i64 %ncap, 1\n")
                .append("  ret { ptr, i64 } %r2\n")
                .append("from_heap:\n")
                .append("  %rb = call ptr @realloc(ptr %cur, i64 %bytes)\n")
                .append("  %r3 = insertvalue { ptr, i64 } undef, ptr %rb, 0\n")
                .append("  %r4 = insertvalue { ptr, i64 } %r3, i64 %ncap, 1\n")
                .append("  ret { ptr, i64 } %r4\n")
                .append("}\n\n");
        };
        emit_ua_grow("aot_ua_grow", 3);
        emit_ua_grow("aot_ua_grow32", 2);

        ss.append("define internal void @aot_ua_free(ptr %cur, ptr %sbuf) alwaysinline {\n")
            .append("  %is_st = icmp eq ptr %cur, %sbuf\n")
            .append("  br i1 %is_st, label %done, label %do_free, !prof !7\n")
            .append("do_free:\n")
            .append("  call void @free(ptr %cur)\n")
            .append("  br label %done\n")
            .append("done:\n")
            .append("  ret void\n")
            .append("}\n\n");

        ss.append("define internal { ptr, i64 } @aot_f2d_grow(ptr %cur, i64 %cap, i64 %need, i64 %esz) #0 noinline {\n")
            .append("  %dbl = shl i64 %cap, 1\n")
            .append("  %gt = icmp sgt i64 %dbl, %need\n")
            .append("  %ncap = select i1 %gt, i64 %dbl, i64 %need\n")
            .append("  %min_gt = icmp sgt i64 %ncap, 256\n")
            .append("  %fcap = select i1 %min_gt, i64 %ncap, i64 256\n")
            .append("  %bytes = mul i64 %fcap, %esz\n")
            .append("  %rb = call ptr @realloc(ptr %cur, i64 %bytes)\n")
            .append("  %r1 = insertvalue { ptr, i64 } undef, ptr %rb, 0\n")
            .append("  %r2 = insertvalue { ptr, i64 } %r1, i64 %fcap, 1\n")
            .append("  ret { ptr, i64 } %r2\n")
            .append("}\n\n");

        auto emit_ua_store_slow = [&](const char *fname, const char *grow_fn, const char *ety, const char *vty, const char *extra_sig, const char *hole_store) {
            ss.append("define internal { ptr, i64, i64 } @")
                .append(fname)
                .append("(ptr %p, ptr %sbuf, i64 %ln, i64 %cap, i64 %idx, ")
                .append(vty)
                .append(" %val")
                .append(extra_sig)
                .append(") #0 noinline {\n")
                .append("  %nn = icmp sge i64 %idx, 0\n")
                .append("  br i1 %nn, label %grow, label %neg\n")
                .append("grow:\n")
                .append("  %need = add i64 %idx, 1\n")
                .append("  %ok = icmp ule i64 %need, %cap\n")
                .append("  br i1 %ok, label %fill_init, label %do_grow\n")
                .append("do_grow:\n")
                .append("  %gr = call { ptr, i64 } @")
                .append(grow_fn)
                .append("(ptr %p, ptr %sbuf, i64 %ln, i64 %cap, i64 %need)\n")
                .append("  %gp = extractvalue { ptr, i64 } %gr, 0\n")
                .append("  %gc = extractvalue { ptr, i64 } %gr, 1\n")
                .append("  br label %fill_init\n")
                .append("fill_init:\n")
                .append("  %fp = phi ptr [ %p, %grow ], [ %gp, %do_grow ]\n")
                .append("  %fc_out = phi i64 [ %cap, %grow ], [ %gc, %do_grow ]\n")
                .append("  br label %fill_loop\n")
                .append("fill_loop:\n")
                .append("  %fi = phi i64 [ %ln, %fill_init ], [ %fi1, %fill_step ]\n")
                .append("  %fc = icmp slt i64 %fi, %idx\n")
                .append("  br i1 %fc, label %fill_step, label %write_ext\n")
                .append("fill_step:\n")
                .append("  %fep = getelementptr inbounds ")
                .append(ety)
                .append(", ptr %fp, i64 %fi\n")
                .append("  store ")
                .append(hole_store)
                .append(", ptr %fep\n")
                .append("  %fi1 = add i64 %fi, 1\n")
                .append("  br label %fill_loop\n")
                .append("write_ext:\n")
                .append("  %wep = getelementptr inbounds ")
                .append(ety)
                .append(", ptr %fp, i64 %idx\n")
                .append("  store ")
                .append(vty)
                .append(" %val, ptr %wep\n")
                .append("  %w1 = insertvalue { ptr, i64, i64 } undef, ptr %fp, 0\n")
                .append("  %w2 = insertvalue { ptr, i64, i64 } %w1, i64 %need, 1\n")
                .append("  %w3 = insertvalue { ptr, i64, i64 } %w2, i64 %fc_out, 2\n")
                .append("  ret { ptr, i64, i64 } %w3\n")
                .append("neg:\n")
                .append("  %nidx = add i64 %idx, %ln\n")
                .append("  %ninb = icmp ult i64 %nidx, %ln\n")
                .append("  br i1 %ninb, label %neg_ok, label %done\n")
                .append("neg_ok:\n")
                .append("  %nep = getelementptr inbounds ")
                .append(ety)
                .append(", ptr %p, i64 %nidx\n")
                .append("  store ")
                .append(vty)
                .append(" %val, ptr %nep\n")
                .append("  br label %done\n")
                .append("done:\n")
                .append("  %d1 = insertvalue { ptr, i64, i64 } undef, ptr %p, 0\n")
                .append("  %d2 = insertvalue { ptr, i64, i64 } %d1, i64 %ln, 1\n")
                .append("  %d3 = insertvalue { ptr, i64, i64 } %d2, i64 %cap, 2\n")
                .append("  ret { ptr, i64, i64 } %d3\n")
                .append("}\n\n");
        };
        emit_ua_store_slow("aot_ua_store_slow", "aot_ua_grow", "i64", "i64", ", i64 %hole", "i64 %hole");
        emit_ua_store_slow("aot_ua_store_slow32", "aot_ua_grow32", "i32", "i32", "", "i32 -2147483648");

        // inline NaN boxing and VM helpers
        ss.append("define internal i64 @nb_box_int(i64 %v) alwaysinline {\n")
            .append("  %m = and i64 %v, ")
            .append(nb.ptr_mask)
            .append("\n")
            .append("  %r = or i64 %m, ")
            .append(nb.int_tag)
            .append("\n")
            .append("  ret i64 %r\n")
            .append("}\n\n");

        ss.append("define internal i64 @nb_unbox_int(i64 %v) alwaysinline {\n")
            .append("  %s = shl i64 %v, 16\n")
            .append("  %r = ashr i64 %s, 16\n")
            .append("  ret i64 %r\n")
            .append("}\n\n");

        ss.append("define internal i1 @nb_is_int(i64 %v) alwaysinline {\n")
            .append("  %t = lshr i64 %v, 48\n")
            .append("  %r = icmp eq i64 %t, ")
            .append(tag._int)
            .append("\n")
            .append("  ret i1 %r\n")
            .append("}\n\n");

        const uint64_t heap_tag_bits = static_cast<uint64_t>(tag._heap) << 48;
        ss.append("define internal i1 @nb_is_heap(i64 %v) alwaysinline {\n")
            .append("  %d = xor i64 %v, ")
            .append(heap_tag_bits)
            .append("\n")
            .append("  %r = icmp ult i64 %d, ")
            .append((nb.ptr_mask + 1ULL))
            .append("\n")
            .append("  ret i1 %r\n")
            .append("}\n\n");

        // Inline the always-inline object allocation fast path so LTO-only
        // allocation inlining is preserved with native shard objects.
        ss.append("define internal i64 @aot_make_object_shaped_direct(ptr %shape, i32 %size, i64 %v0, i64 %v1, i64 %v2, i64 %v3) alwaysinline {\n");
#if defined(_WIN32)
        ss.append("entry:\n").append("  %pool = load ptr, ptr @nari_aot_object_pool_ptr\n").append("  %gc = load ptr, ptr @nari_aot_gc_singleton_ptr\n");
#else
        ss.append("entry:\n")
            .append("  %pool = getelementptr i8, ptr @_ZN16PooledHeapObjectI9ObjectObjE4poolE, i64 0\n")
            .append("  %gc = getelementptr i8, ptr @_ZN16GarbageCollector9singletonE, i64 0\n");
#endif
        ss.append("  %pool_cur_p = getelementptr inbounds i8, ptr %pool, i64 8\n")
            .append("  %pool_cur = load ptr, ptr %pool_cur_p, align 8\n")
            .append("  %pool_beg = load ptr, ptr %pool, align 8\n")
            .append("  %has_free = icmp ne ptr %pool_cur, %pool_beg\n")
            .append("  br i1 %has_free, label %pop, label %slow, !prof !7\n")
            .append("pop:\n")
            .append("  %cur_i = ptrtoint ptr %pool_cur to i64\n")
            .append("  %beg_i = ptrtoint ptr %pool_beg to i64\n")
            .append("  %span = sub i64 %cur_i, %beg_i\n")
            .append("  %far = icmp sgt i64 %span, 24\n")
            .append("  br i1 %far, label %prefetch, label %next_slot, !prof !7\n")
            .append("prefetch:\n")
            .append("  %pf_slot = getelementptr i8, ptr %pool_cur, i64 -32\n")
            .append("  %pf_obj = load ptr, ptr %pf_slot, align 8\n")
            .append("  call void @llvm.prefetch.p0(ptr %pf_obj, i32 1, i32 3, i32 1)\n")
            .append("  %pf_obj2 = getelementptr i8, ptr %pf_obj, i64 64\n")
            .append("  call void @llvm.prefetch.p0(ptr %pf_obj2, i32 1, i32 3, i32 1)\n")
            .append("  br label %next_slot\n")
            .append("next_slot:\n")
            .append("  %slot = getelementptr i8, ptr %pool_cur, i64 -8\n")
            .append("  store ptr %slot, ptr %pool_cur_p, align 8\n")
            .append("  %oobj = load ptr, ptr %slot, align 8\n")
            .append("  %nonnull = icmp ne ptr %oobj, null\n")
            .append("  br i1 %nonnull, label %chk_fast, label %undo_slow, !prof !7\n")
            .append("chk_fast:\n")
            .append("  %fast_p = getelementptr inbounds i8, ptr %oobj, i64 3\n")
            .append("  %fast_v = load i8, ptr %fast_p, align 1\n")
            .append("  %is_fast = icmp eq i8 %fast_v, 1\n")
            .append("  br i1 %is_fast, label %fast, label %undo_slow, !prof !7\n")
            .append("undo_slow:\n")
            .append("  store ptr %pool_cur, ptr %pool_cur_p, align 8\n")
            .append("  br label %slow\n")
            .append("slow:\n")
            .append("  %slow_v = call i64 @jit_make_object_shaped_raw(ptr %shape, i32 %size, i64 %v0, i64 %v1, i64 %v2, i64 %v3)\n")
            .append("  ret i64 %slow_v\n")
            .append("fast:\n")
            .append("  %shape_p = getelementptr inbounds i8, ptr %oobj, i64 16\n")
            .append("  store ptr %shape, ptr %shape_p, align 8\n")
            .append("  %dst = getelementptr inbounds i8, ptr %oobj, i64 24\n")
            .append("  %sz64 = zext i32 %size to i64\n")
            .append("  %sz8 = shl nuw nsw i64 %sz64, 3\n")
            .append("  %end = getelementptr inbounds i8, ptr %dst, i64 %sz8\n")
            .append("  %end_p = getelementptr inbounds i8, ptr %oobj, i64 80\n")
            .append("  store ptr %end, ptr %end_p, align 8\n")
            .append("  %ver_p = getelementptr inbounds i8, ptr %oobj, i64 120\n")
            .append("  %ver = load i32, ptr %ver_p, align 8\n")
            .append("  %ver_ok = icmp eq i32 %ver, %size\n")
            .append("  br i1 %ver_ok, label %fields, label %set_ver, !prof !7\n")
            .append("set_ver:\n")
            .append("  store i32 %size, ptr %ver_p, align 8\n")
            .append("  br label %fields\n")
            .append("fields:\n")
            .append("  %ge1 = icmp uge i32 %size, 1\n")
            .append("  br i1 %ge1, label %st0, label %tracking\n")
            .append("st0:\n")
            .append("  store i64 %v0, ptr %dst, align 8\n")
            .append("  %ge2 = icmp uge i32 %size, 2\n")
            .append("  br i1 %ge2, label %st1, label %tracking\n")
            .append("st1:\n")
            .append("  %dst1 = getelementptr inbounds i8, ptr %dst, i64 8\n")
            .append("  store i64 %v1, ptr %dst1, align 8\n")
            .append("  %ge3 = icmp uge i32 %size, 3\n")
            .append("  br i1 %ge3, label %st2, label %tracking\n")
            .append("st2:\n")
            .append("  %dst2 = getelementptr inbounds i8, ptr %dst, i64 16\n")
            .append("  store i64 %v2, ptr %dst2, align 8\n")
            .append("  %ge4 = icmp uge i32 %size, 4\n")
            .append("  br i1 %ge4, label %st3, label %tracking\n")
            .append("st3:\n")
            .append("  %dst3 = getelementptr inbounds i8, ptr %dst, i64 24\n")
            .append("  store i64 %v3, ptr %dst3, align 8\n")
            .append("  br label %tracking\n")
            .append("tracking:\n")
            .append("  %est_sh = shl nuw i32 %size, 3\n")
            .append("  %est32 = add nuw i32 %est_sh, 128\n")
            .append("  %en_p = getelementptr inbounds i8, ptr %gc, i64 129\n")
            .append("  %en_v = load i8, ptr %en_p, align 1\n")
            .append("  %enabled = icmp ne i8 %en_v, 0\n")
            .append("  br i1 %enabled, label %track, label %done, !prof !7\n")
            .append("track:\n")
            .append("  %count_p = getelementptr inbounds i8, ptr %gc, i64 16\n")
            .append("  %cap_p = getelementptr inbounds i8, ptr %gc, i64 24\n")
            .append("  %count = load i64, ptr %count_p, align 8\n")
            .append("  %cap = load i64, ptr %cap_p, align 8\n")
            .append("  %has_cap = icmp ult i64 %count, %cap\n")
            .append("  br i1 %has_cap, label %record, label %grow, !prof !7\n")
            .append("grow:\n")
            .append("  call void @nari_aot_gc_grow_tracked(ptr %gc)\n")
            .append("  br label %record\n")
            .append("record:\n")
            .append("  %est_p = getelementptr inbounds i8, ptr %oobj, i64 4\n")
            .append("  store i32 %est32, ptr %est_p, align 4\n")
            .append("  %idx_p = getelementptr inbounds i8, ptr %oobj, i64 8\n")
            .append("  store i64 %count, ptr %idx_p, align 8\n")
            .append("  %tracked_p = getelementptr inbounds i8, ptr %oobj, i64 2\n")
            .append("  store i8 1, ptr %tracked_p, align 2\n")
            .append("  %objs = load ptr, ptr %gc, align 8\n")
            .append("  %objs_e = getelementptr inbounds i64, ptr %objs, i64 %count\n")
            .append("  store ptr %oobj, ptr %objs_e, align 8\n")
            .append("  %fbits = and i32 %size, 7\n")
            .append("  %fl_sh = shl nuw i32 %fbits, 2\n")
            .append("  %fl32 = or i32 %fl_sh, 2\n")
            .append("  %fl8 = trunc i32 %fl32 to i8\n")
            .append("  %fls_p = getelementptr inbounds i8, ptr %gc, i64 8\n")
            .append("  %fls = load ptr, ptr %fls_p, align 8\n")
            .append("  %fls_e = getelementptr inbounds i8, ptr %fls, i64 %count\n")
            .append("  store i8 %fl8, ptr %fls_e, align 1\n")
            .append("  %next = add i64 %count, 1\n")
            .append("  store i64 %next, ptr %count_p, align 8\n")
            .append("  %ac_p = getelementptr inbounds i8, ptr %gc, i64 104\n")
            .append("  %ac = load i64, ptr %ac_p, align 8\n")
            .append("  %ac1 = add i64 %ac, 1\n")
            .append("  store i64 %ac1, ptr %ac_p, align 8\n")
            .append("  %ta_p = getelementptr inbounds i8, ptr %gc, i64 152\n")
            .append("  %ta = load i64, ptr %ta_p, align 8\n")
            .append("  %ta1 = add i64 %ta, 1\n")
            .append("  store i64 %ta1, ptr %ta_p, align 8\n")
            .append("  %em_p = getelementptr inbounds i8, ptr %gc, i64 184\n")
            .append("  %em = load i64, ptr %em_p, align 8\n")
            .append("  %est64 = zext i32 %est32 to i64\n")
            .append("  %em1 = add i64 %em, %est64\n")
            .append("  store i64 %em1, ptr %em_p, align 8\n")
            .append("  %ct_p = getelementptr inbounds i8, ptr %gc, i64 120\n")
            .append("  %target = load i64, ptr %ct_p, align 8\n")
            .append("  %over_target = icmp uge i64 %next, %target\n")
            .append("  br i1 %over_target, label %trigger, label %check_mem\n")
            .append("check_mem:\n")
            .append("  %mt_p = getelementptr inbounds i8, ptr %gc, i64 176\n")
            .append("  %mt = load i64, ptr %mt_p, align 8\n")
            .append("  %mt_on = icmp ne i64 %mt, 0\n")
            .append("  %over_mem = icmp ugt i64 %em1, %mt\n")
            .append("  %trig2 = and i1 %mt_on, %over_mem\n")
            .append("  br i1 %trig2, label %trigger, label %done, !prof !7\n")
            .append("trigger:\n")
            .append("  %tr_p = getelementptr inbounds i8, ptr %gc, i64 128\n")
            .append("  store i8 1, ptr %tr_p, align 1\n")
            .append("  br label %done\n")
            .append("done:\n")
            .append("  %o_int = ptrtoint ptr %oobj to i64\n")
            .append("  %tagged = or i64 %o_int, ")
            .append(heap_tag_bits)
            .append("\n")
            .append("  ret i64 %tagged\n")
            .append("}\n\n");

        // shared helpers for global loads, property loads and dynamic arithmetic
        ss.append("define internal i64 @aot_load_global(ptr %vm, i32 %idx) {\n")
            .append("  %i64 = zext i32 %idx to i64\n")
            .append("  %vbp = getelementptr inbounds i8, ptr %vm, i64 ")
            .append(VMGlobalCacheValidStartOff)
            .append("\n")
            .append("  %vep = getelementptr inbounds i8, ptr %vm, i64 ")
            .append(VMGlobalCacheValidFinishOff)
            .append("\n")
            .append("  %vb = load ptr, ptr %vbp\n")
            .append("  %ve = load ptr, ptr %vep\n")
            .append("  %vbi = ptrtoint ptr %vb to i64\n")
            .append("  %vei = ptrtoint ptr %ve to i64\n")
            .append("  %vlen = sub i64 %vei, %vbi\n")
            .append("  %inb = icmp ult i64 %i64, %vlen\n")
            .append("  br i1 %inb, label %chk, label %miss, !prof !7\n")
            .append("chk:\n")
            .append("  %vp = getelementptr inbounds i8, ptr %vb, i64 %i64\n")
            .append("  %vv = load i8, ptr %vp\n")
            .append("  %val = icmp ne i8 %vv, 0\n")
            .append("  br i1 %val, label %hit, label %miss, !prof !7\n")
            .append("hit:\n")
            .append("  %cbp = getelementptr inbounds i8, ptr %vm, i64 ")
            .append(VMGlobalCacheStartOff)
            .append("\n")
            .append("  %cb = load ptr, ptr %cbp\n")
            .append("  %cp = getelementptr inbounds i64, ptr %cb, i64 %i64\n")
            .append("  %cv = load i64, ptr %cp\n")
            .append("  ret i64 %cv\n")
            .append("miss:\n")
            .append("  %sv = tail call i64 @aot_load_global_slow(ptr %vm, i32 %idx) #0\n")
            .append("  ret i64 %sv\n")
            .append("}\n\n");

        ss.append("define internal i64 @aot_load_prop(ptr %vm, i64 %ob, i32 %name_idx, ptr %g_shape, ptr %g_slot) {\n")
            .append("  %ih = call i1 @nb_is_heap(i64 %ob)\n")
            .append("  br i1 %ih, label %hp, label %slow, !prof !7\n")
            .append("hp:\n")
            .append("  %op = call ptr @nb_heap_ptr(i64 %ob)\n")
            .append("  %gfp = getelementptr inbounds i8, ptr %op, i64 ")
            .append(kHeapHeaderGcFastObjOff)
            .append("\n")
            .append("  %gf = load i8, ptr %gfp, !tbaa !5\n")
            .append("  %isgf = icmp eq i8 %gf, 1\n")
            .append("  br i1 %isgf, label %obj_inl, label %chk_gen, !prof !7\n")
            .append("obj_inl:\n")
            .append("  %cshi = load ptr, ptr %g_shape, !tbaa !4\n")
            .append("  %oshpi = getelementptr inbounds i8, ptr %op, i64 ")
            .append(ObjShapeOff)
            .append("\n")
            .append("  %oshi = load ptr, ptr %oshpi, !tbaa !5\n")
            .append("  %eqsi = icmp eq ptr %cshi, %oshi\n")
            .append("  br i1 %eqsi, label %fast_inl, label %slow, !prof !7\n")
            .append("fast_inl:\n")
            .append("  %sl32i = load i32, ptr %g_slot, !tbaa !4\n")
            .append("  %sl64i = zext i32 %sl32i to i64\n")
            .append("  %fbi = getelementptr inbounds i8, ptr %op, i64 ")
            .append(kObjInlineFieldsOff)
            .append("\n")
            .append("  %fpi = getelementptr inbounds i64, ptr %fbi, i64 %sl64i\n")
            .append("  %fvi = load i64, ptr %fpi, !tbaa !6\n")
            .append("  ret i64 %fvi\n")
            .append("chk_gen:\n")
            .append("  %ttp = getelementptr inbounds i8, ptr %op, i64 ")
            .append(kHeapHeaderTypeTagOff)
            .append("\n")
            .append("  %tt = load i8, ptr %ttp, !tbaa !5\n")
            .append("  %iso = icmp eq i8 %tt, ")
            .append(static_cast<int>(ValueTag::Object))
            .append("\n")
            .append("  br i1 %iso, label %obj_g, label %slow\n")
            .append("obj_g:\n")
            .append("  %dmp = getelementptr inbounds i8, ptr %op, i64 ")
            .append(ObjDictModeOff)
            .append("\n")
            .append("  %dm = load i8, ptr %dmp, !tbaa !5\n")
            .append("  %lmp = getelementptr inbounds i8, ptr %op, i64 ")
            .append(ObjLazyFieldMaskOff)
            .append("\n")
            .append("  %lm = load i64, ptr %lmp, !tbaa !5\n")
            .append("  %ndm = icmp eq i8 %dm, 0\n")
            .append("  %nlm = icmp eq i64 %lm, 0\n")
            .append("  %ok1 = and i1 %ndm, %nlm\n")
            .append("  br i1 %ok1, label %obj, label %slow\n")
            .append("obj:\n")
            .append("  %csh = load ptr, ptr %g_shape, !tbaa !4\n")
            .append("  %oshp = getelementptr inbounds i8, ptr %op, i64 ")
            .append(ObjShapeOff)
            .append("\n")
            .append("  %osh = load ptr, ptr %oshp, !tbaa !5\n")
            .append("  %eqs = icmp eq ptr %csh, %osh\n")
            .append("  br i1 %eqs, label %fast, label %slow, !prof !7\n")
            .append("fast:\n")
            .append("  %sl32 = load i32, ptr %g_slot, !tbaa !4\n")
            .append("  %sl64 = zext i32 %sl32 to i64\n")
            .append("  %fbp = getelementptr inbounds i8, ptr %op, i64 ")
            .append(ObjFieldsStartOff)
            .append("\n")
            .append("  %fb = load ptr, ptr %fbp, !tbaa !5\n")
            .append("  %fp = getelementptr inbounds i64, ptr %fb, i64 %sl64\n")
            .append("  %fv = load i64, ptr %fp, !tbaa !6\n")
            .append("  ret i64 %fv\n")
            .append("slow:\n")
            .append("  %sv = tail call i64 @aot_load_prop_slow(ptr %vm, i64 %ob, i32 %name_idx, ptr %g_shape, ptr %g_slot) #0\n")
            .append("  ret i64 %sv\n")
            .append("}\n\n");

        auto emit_dyn_binop_helper = [&](const char *fname, const char *slow_fn, int kind) {
            ss.append("define internal i64 @")
                .append(fname)
                .append("(ptr %vm, i64 %a, i64 %b) {\n")
                .append("  %ia = call i1 @nb_is_int(i64 %a)\n")
                .append("  %ib = call i1 @nb_is_int(i64 %b)\n")
                .append("  %both = and i1 %ia, %ib\n")
                .append("  br i1 %both, label %fast, label %slow, !prof !7\n")
                .append("fast:\n")
                .append("  %ua = call i64 @nb_unbox_int(i64 %a)\n")
                .append("  %ub = call i64 @nb_unbox_int(i64 %b)\n");
            if (kind == 0 || kind == 1) { // add / sub
                ss.append("  %rv = ")
                    .append((kind == 0 ? "add" : "sub"))
                    .append(" i64 %ua, %ub\n")
                    .append("  %sh = shl i64 %rv, 16\n")
                    .append("  %as = ashr i64 %sh, 16\n")
                    .append("  %ov = icmp ne i64 %as, %rv\n")
                    .append("  br i1 %ov, label %slow, label %ok, !prof !8\n");
            } else if (kind == 2) { // mul
                ss.append("  %pr = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 %ua, i64 %ub)\n")
                    .append("  %rv = extractvalue { i64, i1 } %pr, 0\n")
                    .append("  %ov64 = extractvalue { i64, i1 } %pr, 1\n")
                    .append("  %sh = shl i64 %rv, 16\n")
                    .append("  %as = ashr i64 %sh, 16\n")
                    .append("  %ov48 = icmp ne i64 %as, %rv\n")
                    .append("  %ov = or i1 %ov64, %ov48\n")
                    .append("  br i1 %ov, label %slow, label %ok, !prof !8\n");
            } else { // mod
                ss.append("  %z = icmp eq i64 %ub, 0\n")
                    .append("  br i1 %z, label %slow, label %nz, !prof !8\n")
                    .append("nz:\n")
                    .append("  %rv = srem i64 %ua, %ub\n")
                    .append("  br label %ok\n");
            }
            ss.append("ok:\n")
                .append("  %bx = call i64 @nb_box_int(i64 %rv)\n")
                .append("  ret i64 %bx\n")
                .append("slow:\n")
                .append("  %sv = tail call i64 @")
                .append(slow_fn)
                .append("(ptr %vm, i64 %a, i64 %b) #0\n")
                .append("  ret i64 %sv\n")
                .append("}\n\n");
        };
        emit_dyn_binop_helper("aot_dyn_add", "aot_dyn_add_slow", 0);
        emit_dyn_binop_helper("aot_dyn_sub", "aot_dyn_sub_slow", 1);
        emit_dyn_binop_helper("aot_dyn_mul", "aot_dyn_mul_slow", 2);
        emit_dyn_binop_helper("aot_dyn_mod", "aot_dyn_mod_slow", 3);

        ss.append("define internal i64 @aot_dyn_mod_m31(ptr %vm, i64 %a) {\n")
            .append("  %ia = call i1 @nb_is_int(i64 %a)\n")
            .append("  br i1 %ia, label %fast, label %slow, !prof !7\n")
            .append("fast:\n")
            .append("  %ua = call i64 @nb_unbox_int(i64 %a)\n")
            .append("  %nn = icmp sge i64 %ua, 0\n")
            .append("  br i1 %nn, label %pos, label %neg, !prof !7\n")
            .append("pos:\n")
            .append("  %lo1 = and i64 %ua, 2147483647\n")
            .append("  %hi1 = lshr i64 %ua, 31\n")
            .append("  %t1 = add nuw nsw i64 %lo1, %hi1\n")
            .append("  %lo2 = and i64 %t1, 2147483647\n")
            .append("  %hi2 = lshr i64 %t1, 31\n")
            .append("  %t2 = add nuw nsw i64 %lo2, %hi2\n")
            .append("  %ism = icmp eq i64 %t2, 2147483647\n")
            .append("  %rp = select i1 %ism, i64 0, i64 %t2\n")
            .append("  %bxp = call i64 @nb_box_int(i64 %rp)\n")
            .append("  ret i64 %bxp\n")
            .append("neg:\n")
            .append("  %rn = srem i64 %ua, 2147483647\n")
            .append("  %bxn = call i64 @nb_box_int(i64 %rn)\n")
            .append("  ret i64 %bxn\n")
            .append("slow:\n")
            .append("  %sv = tail call i64 @aot_dyn_mod_slow(ptr %vm, i64 %a, i64 ")
            .append(Value::make_int(2147483647LL).raw_bits())
            .append(") #0\n")
            .append("  ret i64 %sv\n")
            .append("}\n\n");

        ss.append("define internal i64 @aot_dyn_add_mod_m31(ptr %vm, i64 %a, i64 %b) {\n")
            .append("  %ia = call i1 @nb_is_int(i64 %a)\n")
            .append("  %ib = call i1 @nb_is_int(i64 %b)\n")
            .append("  %both = and i1 %ia, %ib\n")
            .append("  br i1 %both, label %fast, label %slow, !prof !7\n")
            .append("fast:\n")
            .append("  %ua = call i64 @nb_unbox_int(i64 %a)\n")
            .append("  %ub = call i64 @nb_unbox_int(i64 %b)\n")
            .append("  %sum = add nsw i64 %ua, %ub\n")
            .append("  %nn = icmp sge i64 %sum, 0\n")
            .append("  br i1 %nn, label %pos, label %neg, !prof !7\n")
            .append("pos:\n")
            .append("  %lo1 = and i64 %sum, 2147483647\n")
            .append("  %hi1 = lshr i64 %sum, 31\n")
            .append("  %t1 = add nuw nsw i64 %lo1, %hi1\n")
            .append("  %lo2 = and i64 %t1, 2147483647\n")
            .append("  %hi2 = lshr i64 %t1, 31\n")
            .append("  %t2 = add nuw nsw i64 %lo2, %hi2\n")
            .append("  %ism = icmp eq i64 %t2, 2147483647\n")
            .append("  %rp = select i1 %ism, i64 0, i64 %t2\n")
            .append("  %bxp = call i64 @nb_box_int(i64 %rp)\n")
            .append("  ret i64 %bxp\n")
            .append("neg:\n")
            .append("  %rn = srem i64 %sum, 2147483647\n")
            .append("  %bxn = call i64 @nb_box_int(i64 %rn)\n")
            .append("  ret i64 %bxn\n")
            .append("slow:\n")
            .append("  %sv0 = call i64 @aot_dyn_add_slow(ptr %vm, i64 %a, i64 %b) #0\n")
            .append("  %sv = tail call i64 @aot_dyn_mod_m31(ptr %vm, i64 %sv0)\n")
            .append("  ret i64 %sv\n")
            .append("}\n\n");

        ss.append("define internal ptr @nb_heap_ptr(i64 %v) alwaysinline {\n")
            .append("  %d = xor i64 %v, ")
            .append(heap_tag_bits)
            .append("\n")
            .append("  %p = inttoptr i64 %d to ptr\n")
            .append("  ret ptr %p\n")
            .append("}\n\n");

        ss.append("define internal i64 @nb_box_float(double %d) alwaysinline {\n")
            .append("  %u = fcmp uno double %d, %d\n")
            .append("  %b = bitcast double %d to i64\n")
            .append("  %r = select i1 %u, i64 9221120237041090560, i64 %b\n")
            .append("  ret i64 %r\n")
            .append("}\n\n");

        ss.append("define internal double @nb_to_double(i64 %v) alwaysinline {\n")
            .append("  %ii = call i1 @nb_is_int(i64 %v)\n")
            .append("  br i1 %ii, label %int_c, label %flt_c\n")
            .append("int_c:\n")
            .append("  %iv = call i64 @nb_unbox_int(i64 %v)\n")
            .append("  %fd = sitofp i64 %iv to double\n")
            .append("  ret double %fd\n")
            .append("flt_c:\n")
            .append("  %dd = bitcast i64 %v to double\n")
            .append("  ret double %dd\n")
            .append("}\n\n");

        // truthiness check with scalar fast paths
        ss.append("define internal i1 @nb_is_truthy(ptr %vm, i64 %v) alwaysinline {\n")
            .append("  %tag = lshr i64 %v, 48\n")
            .append("  %is_bool = icmp eq i64 %tag, ")
            .append(tag._bool)
            .append("\n")
            .append("  br i1 %is_bool, label %l_bool, label %l_chk_int\n")
            .append("l_bool:\n")
            .append("  %bv = trunc i64 %v to i1\n")
            .append("  ret i1 %bv\n")
            .append("l_chk_int:\n")
            .append("  %is_int = icmp eq i64 %tag, ")
            .append(tag._int)
            .append("\n")
            .append("  br i1 %is_int, label %l_int, label %l_chk_none\n")
            .append("l_int:\n")
            .append("  %iv = and i64 %v, ")
            .append(nb.ptr_mask)
            .append("\n")
            .append("  %nz = icmp ne i64 %iv, 0\n")
            .append("  ret i1 %nz\n")
            .append("l_chk_none:\n")
            .append("  %is_none = icmp eq i64 %tag, ")
            .append(tag._none)
            .append("\n")
            .append("  br i1 %is_none, label %l_none, label %l_slow\n")
            .append("l_none:\n")
            .append("  ret i1 false\n")
            .append("l_slow:\n")
            .append("  %endp_ptr = getelementptr i8, ptr %vm, i64 ")
            .append(VMStackFinishOff)
            .append("\n")
            .append("  %endp = load ptr, ptr %endp_ptr\n")
            .append("  store i64 %v, ptr %endp\n")
            .append("  %endp1 = getelementptr i8, ptr %endp, i64 8\n")
            .append("  store ptr %endp1, ptr %endp_ptr\n")
            .append("  %r = call i64 @jit_check_truthy(ptr %vm)\n")
            .append("  %rb = icmp ne i64 %r, 0\n")
            .append("  ret i1 %rb\n")
            .append("}\n\n");
    }
    // inline function return helper
    ss.append("define internal void @vm_inline_return(ptr %vm, i64 %ret_val) alwaysinline {\n")
        .append("  %ff_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(FramesFinishOff)
        .append("\n")
        .append("  %ff_old = load ptr, ptr %ff_ptr\n")
        .append("  %ff = getelementptr i8, ptr %ff_old, i64 ")
        .append((-FrameSize))
        .append("\n")
        .append("  store ptr %ff, ptr %ff_ptr\n")
        .append("  %sb_ptr = getelementptr i8, ptr %ff, i64 ")
        .append(SlotBaseOff)
        .append("\n")
        .append("  %sb_idx = load i64, ptr %sb_ptr\n")
        .append("  %st_start_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackStartOff)
        .append("\n")
        .append("  %st_start = load ptr, ptr %st_start_ptr\n")
        .append("  %dst = getelementptr i64, ptr %st_start, i64 %sb_idx\n")
        .append("  store i64 %ret_val, ptr %dst\n")
        .append("  %new_end = getelementptr i64, ptr %dst, i64 1\n")
        .append("  %st_end_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackFinishOff)
        .append("\n")
        .append("  store ptr %new_end, ptr %st_end_ptr\n")
        .append("  ret void\n")
        .append("}\n\n");

    // load a VM slot pointer
    ss.append("define internal ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 %slot) alwaysinline {\n")
        .append("  %st_start_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackStartOff)
        .append("\n")
        .append("  %st_start = load ptr, ptr %st_start_ptr\n")
        .append("  %idx = add i64 %sb_idx, %slot\n")
        .append("  %p = getelementptr i64, ptr %st_start, i64 %idx\n")
        .append("  ret ptr %p\n")
        .append("}\n\n");

    // reset vm->stack.end for a frame
    ss.append("define internal ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 %num_slots) alwaysinline {\n")
        .append("  %p = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 %num_slots)\n")
        .append("  %st_end_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackFinishOff)
        .append("\n")
        .append("  store ptr %p, ptr %st_end_ptr\n")
        .append("  ret ptr %p\n")
        .append("}\n\n");

    out_.append(ss.str());
}

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT

// clang-format on