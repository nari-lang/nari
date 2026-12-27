#include "asmjit/core/cpuinfo.h"
#ifndef DISABLE_JIT
#include "asmjit_dump.h"
#include "asmjit_jit.h"
#include "asmjit_jit_async.h"
#include "core_types.h"
#include "ir.h"
#include "ir_build.h"
#include "ir_opt.h"
#include "jit_arch.h"
#include "jit_helpers.h"
#include "jit_layout.h"
#include "stl_layout.h"
#include "util.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

#include "ir_emit.h"

using namespace asmjit;
using namespace nari::bytecode;

namespace nari {
namespace jit {

void AsmJITMethodCompiler::emit_direct_call_guarded(IrEmitContext &ctx, uint32_t argc, uint32_t callee_label_idx, const DirectCallee &d) {
    auto &cc = ctx.cc;
    auto &fc = ctx.fc;
    auto &vm_arg_scratch = ctx.vm_arg_scratch;
    auto &vm_reg = ctx.vm_reg;
    Label slow = cc.new_label();
    Label done = cc.new_label();
    // Every temporary below is written and consumed within two instructions, so one virtual register per role is enough.
    arch::Gp dc_tmp = cc.new_gp64("dc_tmp");

    arch::Gp endp = fc.get();

    // callee identity, pinned on FunctionMeta rather than on one closure value.
    const int callee_off = static_cast<int>((-static_cast<int64_t>((argc + 1)) * ValSize));
    arch::Gp closure = cc.new_gp64("dc_closure");
    arch::load(cc, closure, arch::ptr(endp, callee_off));
    arch::cmp_mem16_imm(cc, arch::ptr16(endp, callee_off + tag.word_off), Imm(static_cast<int>(tag._heap)));
    arch::jcc(cc, arch::CC::kNE, slow);
    arch::Gp dc_fd = cc.new_gp64("dc_fd");
    cc.mov(dc_fd, closure);
    arch::zero_extend_48(cc, dc_fd);
    arch::cmp_mem8_imm(cc, arch::ptr8(dc_fd, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))), Imm(static_cast<int>(tag._function)));
    arch::jcc(cc, arch::CC::kNE, slow);
    // jit_func_idx is a 32-bit chunk-unique function id, so this is a single
    // cmp-with-immediate: no vreg for the expected value.
    arch::cmp_mem32_imm(cc, arch::ptr32(dc_fd, FDFuncIdxOff), Imm(static_cast<int>(d.fidx)));
    arch::jcc(cc, arch::CC::kNE, slow);

    // compiled entry, from a fixed slot in the stable fn table
    assert_tables_stable();
    arch::Gp cslot = cc.new_gp64("dc_cslot");
    cc.mov(cslot, Imm(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(compiled_fn_vec.get() + d.fidx))));
    arch::Gp callee = cc.new_gp64("dc_callee");
    arch::load_acquire(cc, callee, arch::ptr(cslot));
    arch::test_zero(cc, callee);
    arch::jcc(cc, arch::CC::kEQ, slow);

    // frame headroom and call depth
    arch::Gp ff = cc.new_gp64("dc_ff");
    arch::Gp fcap = cc.new_gp64("dc_fcap");
    arch::load(cc, ff, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)));
    arch::load(cc, fcap, arch::ptr(vm_reg, static_cast<int>(VMFramesCapacityOff)));
    arch::sub2(cc, fcap, ff);
    arch::cmp_imm(cc, fcap, Imm(static_cast<int>(FrameSize)));
    arch::jcc(cc, arch::CC::kULT, slow);
    arch::Gp frame_begin = cc.new_gp64("dc_fbegin");
    arch::load(cc, frame_begin, arch::ptr(vm_reg, static_cast<int>(FramesStartOff)));
    arch::add_imm(cc, frame_begin, static_cast<int64_t>(MAX_CALL_DEPTH) * FrameSize);
    cc.cmp(ff, frame_begin);
    arch::jcc(cc, arch::CC::kUGE, slow);

    // the raw frame slot may be reused only if it owns no C++ objects OR all 7 pointer/owner words together into a single branch.
    arch::load(cc, dc_tmp, arch::ptr(ff, static_cast<int>(FrameCapturesOff)));
    arch::or_mem(cc, dc_tmp, arch::ptr(ff, static_cast<int>(FrameCapturesOff + 8)));
    arch::or_mem(cc, dc_tmp, arch::ptr(ff, static_cast<int>(FrameInlineUpvalueOff)));
    arch::or_mem(cc, dc_tmp, arch::ptr(ff, static_cast<int>(FrameInlineUpvalueOff + 8)));
    arch::or_mem(cc, dc_tmp, arch::ptr(ff, static_cast<int>(FrameOpenUpvalOff)));
    arch::or_mem(cc, dc_tmp, arch::ptr(ff, static_cast<int>(FrameSingleCaptureCacheOff)));
    arch::or_mem(cc, dc_tmp, arch::ptr(ff, static_cast<int>(FrameSingleCaptureCacheOff + 8)));
    arch::test_zero(cc, dc_tmp);
    arch::jcc(cc, arch::CC::kNE, slow);

    // value-stack headroom. locals is an immediate, so this is one lea.
    arch::Gp nf = cc.new_gp64("dc_nf");
    arch::lea(cc, nf, endp, (static_cast<int64_t>(d.locals) - static_cast<int64_t>(argc) - 1) * static_cast<int64_t>(ValSize));
    arch::Gp stack_cap = cc.new_gp64("dc_scap");
    arch::load(cc, stack_cap, arch::ptr(vm_reg, static_cast<int>(VMStackCapacityOff)));
    cc.cmp(nf, stack_cap);
    arch::jcc(cc, arch::CC::kUGT, slow);

    // shift the arguments down over the callee slot
    for (int i = 0; i < static_cast<int>(argc); i++) {
        const int src = (i - static_cast<int>(argc)) * static_cast<int>(ValSize);
        arch::Gp tmp = dc_tmp;
        arch::load(cc, tmp, arch::ptr(endp, src));
        arch::store(cc, arch::ptr(endp, src - static_cast<int>(ValSize)), tmp);
    }

    // none-fill the non-parameter locals (count is a compile time constant)
    arch::Gp none = cc.new_gp64("dc_none");
    cc.mov(none, Imm(static_cast<uint64_t>(Value::none().raw_bits())));
    for (uint32_t i = argc; i < d.locals; i++) {
        arch::store(cc, arch::ptr(endp, (static_cast<int>(i) - static_cast<int>(argc) - 1) * static_cast<int>(ValSize)), none);
    }
    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)), nf);

    // publish the frame
    arch::Gp sbi = cc.new_gp64("dc_sbi");
    arch::lea(cc, sbi, endp, static_cast<int64_t>((-static_cast<int64_t>((argc + 1)) * ValSize)));
    arch::sub_mem(cc, sbi, arch::ptr(vm_reg, static_cast<int>(VMStackStartOff)));
    arch::shr(cc, sbi, 3);
    arch::Gp meta = cc.new_gp64("dc_meta");
    cc.mov(meta, Imm(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(d.meta))));
    arch::Gp ip = cc.new_gp64("dc_ip");
    arch::load(cc, ip, arch::ptr(meta, static_cast<int>(NARI_JIT_OFF(bytecode::FunctionMeta, code.storage_begin))));
    // we already verified the 7 owned-pointer words on `ff` are zero, so skip redundant zero-stores
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameFunctionOff)), meta);
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameIpOff)), ip);
    arch::store(cc, arch::ptr(ff, static_cast<int>(SlotBaseOff)), sbi);
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameClosureRootOff)), closure);
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameReceiverOff)), none);
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>(FrameInlineUpvalueIdxOff)), Imm(UINT16_MAX));
    arch::add_imm(cc, ff, static_cast<int>(FrameSize));
    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)), ff);

    // rebind the VM's borrowed capture pointers only when the callee captures variables.
    const bool has_captures = static_cast<const bytecode::FunctionMeta *>(d.meta)->capture_count > 0;
    arch::Gp sav_c, sav_0, sav_1, sav_2;
    if (has_captures) {
        sav_c = cc.new_gp64("dc_sav_c");
        sav_0 = cc.new_gp64("dc_sav_0");
        sav_1 = cc.new_gp64("dc_sav_1");
        sav_2 = cc.new_gp64("dc_sav_2");
        arch::load(cc, sav_c, arch::ptr(vm_reg, static_cast<int>(VMCapturesRawOff)));
        arch::load(cc, sav_0, arch::ptr(vm_reg, static_cast<int>(VMCapture0RawOff)));
        arch::load(cc, sav_1, arch::ptr(vm_reg, static_cast<int>(VMCapture1RawOff)));
        arch::load(cc, sav_2, arch::ptr(vm_reg, static_cast<int>(VMCapture2RawOff)));
        auto copy_cap = [&](int64_t src_off, int dst_off) {
            arch::load(cc, dc_tmp, arch::ptr(dc_fd, static_cast<int>(src_off)));
            arch::store(cc, arch::ptr(vm_reg, dst_off), dc_tmp);
        };
        copy_cap(FDCapturesRawOff, static_cast<int>(VMCapturesRawOff));
        copy_cap(FDCapture0RawOff, static_cast<int>(VMCapture0RawOff));
        copy_cap(FDCapture1RawOff, static_cast<int>(VMCapture1RawOff));
        copy_cap(FDCapture2RawOff, static_cast<int>(VMCapture2RawOff));
    }

    fc.invalidate();
    InvokeNode *inv;
    (void)vm_arg0(ctx);
    cc.invoke(Out(inv), callee, FuncSignature::build<void, void *>());
    inv->set_arg(0, vm_arg_scratch);

    if (has_captures) {
        arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMCapturesRawOff)), sav_c);
        arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMCapture0RawOff)), sav_0);
        arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMCapture1RawOff)), sav_1);
        arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMCapture2RawOff)), sav_2);
    }
    arch::jmp(cc, done);

    cc.bind(slow);
    call_u32_u32(ctx, reinterpret_cast<const void *>(jit_call_value), argc, callee_label_idx);
    cc.bind(done);
    fc.invalidate();
}

void AsmJITMethodCompiler::emit_ir_call_value(IrEmitContext &ctx, uint32_t argc, uint32_t callee_label_idx, const DirectCallee *dc) {
    auto &cc = ctx.cc;
    auto &fc = ctx.fc;
    auto &vm_arg_scratch = ctx.vm_arg_scratch;
    auto &vm_reg = ctx.vm_reg;
    if (dc != nullptr && dc->ok) {
        emit_direct_call_guarded(ctx, argc, callee_label_idx, *dc);
        return;
    }
    if (argc > 4 || getenv("NARI_ENABLE_DIRECT_CALL_JIT") == nullptr) {
        call_u32_u32(ctx, reinterpret_cast<const void *>(jit_call_value), argc, callee_label_idx);
        return;
    }
    Label slow = cc.new_label();
    Label done = cc.new_label();
    auto jump_if_owned = [&](const arch::Mem &field, const char *name) {
        arch::Gp value = cc.new_gp64(name);
        arch::load(cc, value, field);
        arch::test_zero(cc, value);
        arch::jcc(cc, arch::CC::kNE, slow);
    };

    arch::Gp endp = cc.new_gp64("ir_cv_end");
    arch::Gp cv_tag = cc.new_gp64("ir_cv_tag");
    arch::load(cc, endp, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)));

    arch::load16_zx(cc, cv_tag, arch::ptr16(endp, static_cast<int>((-static_cast<int64_t>((argc + 1)) * ValSize + tag.word_off))));
    arch::cmp_imm(cc, cv_tag.r32(), Imm(static_cast<int>(tag._heap)));
    arch::jcc(cc, arch::CC::kNE, slow);

    arch::Gp fd = cc.new_gp64("ir_cv_fd");
    arch::load(cc, fd, arch::ptr(endp, static_cast<int>((-static_cast<int64_t>((argc + 1)) * ValSize))));
    arch::zero_extend_48(cc, fd);
    arch::cmp_mem8_imm(cc, arch::ptr8(fd, static_cast<int>(NARI_JIT_OFF(HeapHeader, type_tag))), Imm(static_cast<int>(tag._function)));
    arch::jcc(cc, arch::CC::kNE, slow);

    arch::Gp fidx = cc.new_gp64("ir_cv_fidx");
    arch::load32_sx(cc, fidx, arch::ptr32(fd, FDFuncIdxOff));
    arch::js(cc, fidx, slow);
    arch::Gp locals = cc.new_gp64("ir_cv_locals");
    arch::load32_zx(cc, locals, fd, (int)FDLocalsCountOff);

    arch::Gp inline_kind = cc.new_gp64("ir_cv_inline");
    arch::load32_zx(cc, inline_kind, fd, static_cast<int>(FDInlineKindOff));
    arch::cmp_imm(cc, inline_kind, Imm(to_int(JitInlineKind::Capture0)));
    arch::jcc(cc, arch::CC::kEQ, slow);
    jump_if_owned(arch::ptr(fd, static_cast<int>(FDCapturesRawOff)), "ir_cv_captures");

    arch::Gp callee = cc.new_gp64("ir_cv_cal");
    {
        arch::Gp base = cc.new_gp64("ir_cv_base");
        assert_tables_stable();
        cc.mov(base, Imm(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(compiled_fn_vec.get()))));
        arch::shl(cc, fidx, fidx, 3);
        arch::add2(cc, fidx, base);
        arch::load_acquire(cc, callee, arch::ptr(fidx));
    }
    arch::test_zero(cc, callee);
    arch::jcc(cc, arch::CC::kEQ, slow);

    arch::Gp ff = cc.new_gp64("ir_cv_ff");
    arch::Gp fcap = cc.new_gp64("ir_cv_fcap");
    arch::load(cc, ff, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)));
    arch::load(cc, fcap, arch::ptr(vm_reg, static_cast<int>(VMFramesCapacityOff)));
    arch::sub2(cc, fcap, ff);
    arch::cmp_imm(cc, fcap, Imm(static_cast<int>(FrameSize)));
    arch::jcc(cc, arch::CC::kULT, slow);
    arch::Gp frame_begin = cc.new_gp64("ir_cv_frame_begin");
    arch::load(cc, frame_begin, arch::ptr(vm_reg, static_cast<int>(FramesStartOff)));
    arch::add_imm(cc, frame_begin, static_cast<int64_t>(MAX_CALL_DEPTH) * FrameSize);
    cc.cmp(ff, frame_begin);
    arch::jcc(cc, arch::CC::kUGE, slow);

    // Reusing a raw frame slot is safe only while it owns no C++ objects.
    // push_jit_frame() remains the slow path that releases dirty slots.
    jump_if_owned(arch::ptr(ff, static_cast<int>(FrameCapturesOff)), "ir_cv_frame_caps_ptr");
    jump_if_owned(arch::ptr(ff, static_cast<int>((FrameCapturesOff + 8))), "ir_cv_frame_caps_owner");
    jump_if_owned(arch::ptr(ff, static_cast<int>(FrameInlineUpvalueOff)), "ir_cv_frame_inline_ptr");
    jump_if_owned(arch::ptr(ff, static_cast<int>((FrameInlineUpvalueOff + 8))), "ir_cv_frame_inline_owner");
    jump_if_owned(arch::ptr(ff, static_cast<int>(FrameOpenUpvalOff)), "ir_cv_frame_upvals");
    jump_if_owned(arch::ptr(ff, static_cast<int>(FrameSingleCaptureCacheOff)), "ir_cv_frame_cache_ptr");
    jump_if_owned(arch::ptr(ff, static_cast<int>((FrameSingleCaptureCacheOff + 8))), "ir_cv_frame_cache_owner");

    arch::Gp meta = cc.new_gp64("ir_cv_meta");
    arch::load(cc, meta, arch::ptr(fd, (int)FDMetaOff));
    arch::test_zero(cc, meta);
    arch::jcc(cc, arch::CC::kEQ, slow);
    arch::cmp_mem8_imm(cc, arch::ptr8(meta, static_cast<int>(NARI_JIT_OFF(bytecode::FunctionMeta, rest_param_index))), Imm(-1));
    arch::jcc(cc, arch::CC::kNE, slow);

    arch::Gp closure = cc.new_gp64("ir_cv_closure");
    arch::load(cc, closure, arch::ptr(endp, static_cast<int>((-static_cast<int64_t>((argc + 1)) * ValSize))));

    arch::Gp nf = cc.new_gp64("ir_cv_nf");
    cc.mov(nf, locals);
    arch::shl(cc, nf, nf, 3);
    arch::add2(cc, nf, endp);
    arch::sub_imm(cc, nf, static_cast<int64_t>((argc + 1)) * static_cast<int64_t>(ValSize));

    arch::Gp stack_cap = cc.new_gp64("ir_cv_stack_cap");
    arch::load(cc, stack_cap, arch::ptr(vm_reg, static_cast<int>(VMStackCapacityOff)));
    cc.cmp(nf, stack_cap);
    arch::jcc(cc, arch::CC::kUGT, slow);

    for (int i = 0; i < static_cast<int>(argc); i++) {
        int src = (i - static_cast<int>(argc)) * static_cast<int>(ValSize);
        int dst = src - static_cast<int>(ValSize);
        arch::Gp tmp = cc.new_gp64("ir_cv_arg");
        arch::load(cc, tmp, arch::ptr(endp, src));
        arch::store(cc, arch::ptr(endp, dst), tmp);
    }

    arch::Gp initp = cc.new_gp64("ir_cv_initp");
    arch::lea(cc, initp, endp, static_cast<int64_t>((-static_cast<int32_t>(ValSize))));
    arch::Gp none = cc.new_gp64("ir_cv_none");
    cc.mov(none, Imm(static_cast<uint64_t>(Value::none().raw_bits())));
    Label init_loop = cc.new_label();
    Label init_done = cc.new_label();
    cc.bind(init_loop);
    cc.cmp(initp, nf);
    arch::jcc(cc, arch::CC::kUGE, init_done);
    arch::store(cc, arch::ptr(initp), none);
    arch::add_imm(cc, initp, static_cast<int>(ValSize));
    arch::jmp(cc, init_loop);
    cc.bind(init_done);
    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(VMStackFinishOff)), nf);

    arch::Gp sbp = cc.new_gp64("ir_cv_sbp");
    arch::lea(cc, sbp, endp, static_cast<int64_t>((-static_cast<int32_t>((static_cast<int64_t>((argc + 1) * ValSize))))));
    arch::Gp sbi = cc.new_gp64("ir_cv_sbi");
    cc.mov(sbi, sbp);
    arch::sub_mem(cc, sbi, arch::ptr(vm_reg, static_cast<int>(VMStackStartOff)));
    arch::shr(cc, sbi, 3);

    arch::Gp ip = cc.new_gp64("ir_cv_ip");
    arch::load(cc, ip, arch::ptr(meta, static_cast<int>(NARI_JIT_OFF(bytecode::FunctionMeta, code.storage_begin))));
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameFunctionOff)), meta);
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameIpOff)), ip);
    arch::store(cc, arch::ptr(ff, static_cast<int>(SlotBaseOff)), sbi);
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>(FrameCapturesOff)), Imm(0));
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>((FrameCapturesOff + 8))), Imm(0));
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameClosureRootOff)), closure);
    arch::store(cc, arch::ptr(ff, static_cast<int>(FrameReceiverOff)), none);
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>(FrameInlineUpvalueIdxOff)), Imm(UINT16_MAX));
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>(FrameInlineUpvalueOff)), Imm(0));
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>((FrameInlineUpvalueOff + 8))), Imm(0));
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>(FrameOpenUpvalOff)), Imm(0));
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>(FrameSingleCaptureCacheOff)), Imm(0));
    arch::store_imm(cc, arch::ptr(ff, static_cast<int>((FrameSingleCaptureCacheOff + 8))), Imm(0));
    arch::add_imm(cc, ff, static_cast<int>(FrameSize));
    arch::store(cc, arch::ptr(vm_reg, static_cast<int>(FramesFinishOff)), ff);

    // The trampoline invokes another JITted Nari function which reads and writes the VM stack.
    fc.invalidate();
    InvokeNode *inv;
    (void)vm_arg0(ctx);
    cc.invoke(Out(inv), callee, FuncSignature::build<void, void *>());
    inv->set_arg(0, vm_arg_scratch);
    arch::jmp(cc, done);

    cc.bind(slow);
    call_u32_u32(ctx, reinterpret_cast<const void *>(jit_call_value), argc, callee_label_idx);
    cc.bind(done);
}

} // namespace jit
} // namespace nari

#endif // !DISABLE_JIT
