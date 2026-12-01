// IR analysis + optimization passes
#ifndef DISABLE_JIT
#include "ir_opt.h"
#include "ir_opt_internal.h"

#include "bytecode.h"
#include "int_overflow.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace nari {
namespace jit {
namespace ir {

// report-only GVN / global-CSE opportunity detector.
//
// Purely analysis!!
// Builds a dominator tree, natural-loop detection, available-expressions dataflow,
// then counts value-producing instructions that are fully redundant across block boundaries.
// Dominators classify loop membership only.
// Memory loads carry a dependency set so a store or call kills exactly the loads it may invalidate.
namespace {

enum GvnClass {
    GC_DIVMOD_INT = 0, // idiv-class: Div, IMod, DynDiv, DynMod  (EXPENSIVE)
    GC_FDIV,           // FDiv                                   (medium)
    GC_LGLOBAL,        // LoadGlobal   (hash + IC)               (EXPENSIVE)
    GC_LPROP,          // LoadProperty (shape/IC)                (EXPENSIVE)
    GC_LINDEX,         // LoadIndex    (bounds + box)            (EXPENSIVE)
    GC_LSLOT,          // LoadSlot     (cheap reload)
    GC_LCAP,           // LoadCapture
    GC_STRCAT,         // StrConcat / FormatValue (alloc)        (EXPENSIVE)
    GC_FARITH,         // FAdd/FSub/FMul
    GC_IARITH,         // integer arith / bitops
    GC_CMP,            // comparisons
    GC_DYN,            // DynAdd/DynSub/DynMul (verify purity)   (EXPENSIVE-ish)
    GC_BOX,            // Not/JsTruthy/IsNone
    GC_OTHER,          // not a redundancy candidate
    GC_N
};
static const char *gc_name(int c) {
    static const char *name[GC_N] = { 
        "divmod",
        "fdiv",
        "lglobal",
        "lprop",
        "lindex",
        "lslot",
        "lcap",
        "strcat",
        "farith",
        "iarith",
        "cmp",
        "dyn",
        "box",
        "other"
    };
    return (c >= 0 && c < GC_N) ? name[c] : "?";
}
static bool gc_expensive(int c) {
    return c == GC_DIVMOD_INT || c == GC_LGLOBAL || c == GC_LPROP || c == GC_LINDEX || c == GC_STRCAT || c == GC_DYN;
}
static int classify(Op op) {
    switch (op) {
        case Op::IMod:
        case Op::DynDiv:
        case Op::DynMod:
            return GC_DIVMOD_INT;
        case Op::FDiv:
            return GC_FDIV;
        case Op::LoadGlobal:
            return GC_LGLOBAL;
        case Op::LoadProperty:
            return GC_LPROP;
        case Op::LoadIndex:
            return GC_LINDEX;
        case Op::LoadSlot:
            return GC_LSLOT;
        case Op::LoadCapture:
            return GC_LCAP;
        case Op::StrConcat:
        case Op::StrAppendSlot:
        case Op::FormatValue:
            return GC_STRCAT;
        case Op::FAdd:
        case Op::FSub:
        case Op::FMul:
            return GC_FARITH;
        case Op::IAdd:
        case Op::ISub:
        case Op::IMul:
        case Op::INeg:
        case Op::IAnd:
        case Op::IOr:
        case Op::IXor:
        case Op::INot:
        case Op::IShl:
        case Op::IShr:
        case Op::JsBitBinary:
        case Op::JsBitNot:
            return GC_IARITH;
        case Op::ICmpLt:
        case Op::ICmpLe:
        case Op::ICmpGt:
        case Op::ICmpGe:
        case Op::ICmpEq:
        case Op::ICmpNe:
        case Op::FCmpLt:
        case Op::FCmpLe:
        case Op::FCmpGt:
        case Op::FCmpGe:
        case Op::FCmpEq:
        case Op::FCmpNe:
        case Op::DynCmpLt:
        case Op::DynCmpLe:
        case Op::DynCmpGt:
        case Op::DynCmpGe:
        case Op::DynCmpEq:
        case Op::DynCmpNe:
        case Op::DynStrictCmpEq:
        case Op::DynStrictCmpNe:
            return GC_CMP;
        case Op::DynAdd:
        case Op::DynSub:
        case Op::DynMul:
            return GC_DYN;
        case Op::Not:
        case Op::JsTruthy:
        case Op::IsNone:
            return GC_BOX;
        default:
            return GC_OTHER;
    }
}
// Commutative ops whose operand order should be normalized when value-numbering.
static bool commutative(Op op) {
    switch (op) {
        case Op::IAdd:
        case Op::IMul:
        case Op::IAnd:
        case Op::IOr:
        case Op::IXor:
        case Op::FAdd:
        case Op::FMul:
        case Op::ICmpEq:
        case Op::ICmpNe:
        case Op::FCmpEq:
        case Op::FCmpNe:
        case Op::DynAdd:
        case Op::DynMul:
        case Op::DynCmpEq:
        case Op::DynCmpNe:
        case Op::DynStrictCmpEq:
        case Op::DynStrictCmpNe:
            return true;
        default:
            return false;
    }
}

// Base memory locations an expression's value depends on, slots are tracked per-id.
struct Deps {
    std::vector<uint32_t> slots; // sorted, unique
    bool global = false, heap = false, capture = false;
    void add_slot(uint32_t s) {
        auto it = std::lower_bound(slots.begin(), slots.end(), s);
        if (it == slots.end() || *it != s) {
            slots.insert(it, s);
        }
    }
    void merge(const Deps &o) {
        for (uint32_t s : o.slots) {
            add_slot(s);
        }
        global |= o.global;
        heap |= o.heap;
        capture |= o.capture;
    }
    bool has_slot(uint32_t s) const {
        return std::binary_search(slots.begin(), slots.end(), s);
    }
};

// Program-wide accumulator; its destructor prints the aggregate at process exit
struct GvnTotals {
    long xred = 0, xred_loop = 0, part = 0;
    long cls[GC_N] = { 0 };
    long cls_loop[GC_N] = { 0 };
    int funcs = 0, funcs_hit = 0;
    ~GvnTotals() {
        if (funcs == 0) {
            return;
        }
        fprintf(stderr, "[GVN] ===== TOTAL over %d funcs (%d with cross-block redundancy) =====\n", funcs, funcs_hit);
        fprintf(stderr, "[GVN] xred=%ld (in-loop=%ld)  partial=%ld\n", xred, xred_loop, part);
        long exp = 0, exp_loop = 0;
        for (int c = 0; c < GC_N; c++) {
            if (cls[c] == 0) {
                continue;
            }

            fprintf(stderr, "[GVN]   %-8s %5ld (loop %ld)%s\n", gc_name(c), cls[c], cls_loop[c], gc_expensive(c) ? "  <== EXPENSIVE" : "");

            if (gc_expensive(c)) {
                exp += cls[c];
                exp_loop += cls_loop[c];
            }
        }
        fprintf(stderr, "[GVN]   EXPENSIVE eliminable = %ld (in-loop = %ld)\n", exp, exp_loop);
    }
};

} // namespace

void gvn_report(const Func &f, const char *fn_name, uint32_t fn_idx) {
    static GvnTotals totals; // prints aggregate at exit
    const size_t NB = f.blocks.size();
    if (NB == 0 || f.entry < 0 || static_cast<size_t>(f.entry) >= NB) {
        return;
    }
    totals.funcs++;

    // reverse-postorder over reachable blocks
    std::vector<int> rpo_num(NB, -1);
    std::vector<BlockId> order; // postorder
    {
        std::vector<char> seen(NB, 0);
        std::vector<std::pair<BlockId, size_t>> stk;
        stk.push_back({ f.entry, 0 });
        seen[f.entry] = 1;
        while (!stk.empty()) {
            BlockId b = stk.back().first;
            size_t &i = stk.back().second;
            const Block &B = f.blocks[b];
            if (i < B.succs.size()) {
                BlockId s = B.succs[i++];
                if (s >= 0 && static_cast<size_t>(s) < NB && !seen[s]) {
                    seen[s] = 1;
                    stk.push_back({ s, 0 });
                }
            } else {
                order.push_back(b);
                stk.pop_back();
            }
        }
    }
    std::vector<BlockId> rpo(order.rbegin(), order.rend());
    for (size_t i = 0; i < rpo.size(); i++) {
        rpo_num[rpo[i]] = static_cast<int>(i);
    }

    // dominator tree (Cooper-Harvey-Kennedy)
    std::vector<BlockId> idom(NB, InvalidBlock);
    idom[f.entry] = f.entry;
    auto intersect = [&](BlockId a, BlockId b) -> BlockId {
        while (a != b) {
            while (rpo_num[a] > rpo_num[b]) {
                a = idom[a];
            }
            while (rpo_num[b] > rpo_num[a]) {
                b = idom[b];
            }
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (BlockId b : rpo) {
            if (b == f.entry) {
                continue;
            }
            BlockId newidom = InvalidBlock;
            for (BlockId p : f.blocks[b].preds) {
                if (p < 0 || static_cast<size_t>(p) >= NB || rpo_num[p] < 0) {
                    continue;
                }
                if (idom[p] == InvalidBlock) {
                    continue;
                }
                newidom = (newidom == InvalidBlock) ? p : intersect(p, newidom);
            }
            if (newidom != InvalidBlock && idom[b] != newidom) {
                idom[b] = newidom;
                changed = true;
            }
        }
    }
    auto dominates = [&](BlockId a, BlockId b) -> bool {
        if (a == b) {
            return true;
        }
        for (BlockId x = b; x != InvalidBlock && x != f.entry; x = idom[x]) {
            if (idom[x] == x) {
                break;
            }
            if (idom[x] == a) {
                return true;
            }
        }
        return a == f.entry;
    };

    // natural-loop membership (back edge n->h where h dom n)
    std::vector<char> in_loop(NB, 0);
    for (BlockId n : rpo) {
        for (BlockId h : f.blocks[n].succs) {
            if (h < 0 || static_cast<size_t>(h) >= NB || rpo_num[h] < 0) {
                continue;
            }
            if (!dominates(h, n)) {
                continue; // not a back edge
            }
            in_loop[h] = 1;
            // collect loop body: nodes reaching n without passing through h
            std::vector<BlockId> work;
            in_loop[n] = 1;
            work.push_back(n);
            while (!work.empty()) {
                BlockId x = work.back();
                work.pop_back();
                for (BlockId p : f.blocks[x].preds) {
                    if (p < 0 || static_cast<size_t>(p) >= NB) {
                        continue;
                    }
                    if (!in_loop[p]) {
                        in_loop[p] = 1;
                        work.push_back(p);
                    }
                }
            }
        }
    }

    // value numbering
    std::unordered_map<std::string, int> vnint;
    std::vector<Deps> vndeps;
    auto mkvn = [&](const std::string &key, const Deps &d) -> int {
        auto it = vnint.find(key);
        if (it != vnint.end()) {
            return it->second;
        }
        int id = static_cast<int>(vndeps.size());
        vnint[key] = id;
        vndeps.push_back(d);
        return id;
    };
    const size_t NI = f.insts.size();
    std::vector<int> vn(NI, -1);
    auto opvn = [&](ValueId v) -> int {
        if (v >= 0 && static_cast<size_t>(v) < NI && vn[v] >= 0) {
            return vn[v];
        }
        return mkvn("dangling:" + std::to_string(static_cast<int>(v)), Deps{}); // conservative
    };
    for (ValueId id = 0; id < static_cast<ValueId>(NI); id++) {
        const Inst &in = f.insts[id];
        Op op = in.op;
        Deps d;
        std::string key;
        auto uniq = [&]() { key = "uniq:" + std::to_string(static_cast<int>(id)); };
        switch (op) {
            case Op::IConst:
                key = "i:" + std::to_string(in.imm_int);
                break;
            case Op::BConst:
                key = "b:" + std::to_string(in.imm_int);
                break;
            case Op::NConst:
                key = "none";
                break;
            case Op::FConst: {
                int64_t bits;
                memcpy(&bits, &in.imm_float, sizeof(bits));
                key = "f:" + std::to_string(bits);
                break;
            }
            case Op::LoadConst:
                key = "k:" + std::to_string(in.imm_u32);
                break;
            case Op::LoadSlot:
                key = "slot:" + std::to_string(in.imm_u32);
                d.add_slot(in.imm_u32);
                break;
            case Op::LoadGlobal:
                key = "glob:" + std::to_string(in.imm_u32);
                d.global = true;
                break;
            case Op::LoadCapture:
                key = "cap:" + std::to_string(in.imm_u32);
                d.capture = true;
                break;
            case Op::LoadProperty: {
                int o = in.operands.empty() ? -1 : opvn(in.operands[0]);
                key = "prop:" + std::to_string(in.imm_u32) + ":" + std::to_string(o);
                d.heap = true;
                if (!in.operands.empty()) {
                    d.merge(vndeps[opvn(in.operands[0])]);
                }
                break;
            }
            case Op::LoadIndex: {
                int a = in.operands.size() > 0 ? opvn(in.operands[0]) : -1;
                int b = in.operands.size() > 1 ? opvn(in.operands[1]) : -1;
                key = "idx:" + std::to_string(a) + ":" + std::to_string(b);
                d.heap = true;
                if (in.operands.size() > 0) {
                    d.merge(vndeps[opvn(in.operands[0])]);
                }
                if (in.operands.size() > 1) {
                    d.merge(vndeps[opvn(in.operands[1])]);
                }
                break;
            }
            case Op::Dup:
                if (!in.operands.empty()) {
                    int o = opvn(in.operands[0]);
                    vn[id] = o; // copy: same value number
                    continue;
                }
                uniq();
                break;
            default:
                if (classify(op) != GC_OTHER && in.result != InvalidValue) {
                    // pure value-producing op: key by op + normalized operands
                    std::vector<int> ov;
                    for (ValueId o : in.operands) {
                        int x = opvn(o);
                        ov.push_back(x);
                        d.merge(vndeps[x]);
                    }
                    if (commutative(op) && ov.size() == 2 && ov[0] > ov[1]) {
                        std::swap(ov[0], ov[1]);
                    }
                    key = "e" + std::to_string(static_cast<int>(op));
                    for (int x : ov) {
                        key += ":" + std::to_string(x);
                    }
                } else {
                    uniq(); // phi / call / store / make / terminator: opaque
                }
                break;
        }
        vn[id] = mkvn(key, d);
    }

    // candidate (value-producing, non-OTHER)
    std::unordered_map<int, int> vn2cid; // vn -> compact id
    std::vector<int> cid_class;          // compact id -> op class
    std::vector<int> cid_vn;             // compact id -> vn
    for (ValueId id = 0; id < static_cast<ValueId>(NI); id++) {
        const Inst &in = f.insts[id];
        int c = classify(in.op);
        if (c == GC_OTHER || in.result == InvalidValue) {
            continue;
        }
        int v = vn[id];
        if (vn2cid.count(v)) {
            continue;
        }
        int cid = static_cast<int>(cid_class.size());
        vn2cid[v] = cid;
        cid_class.push_back(c);
        cid_vn.push_back(v);
    }
    const size_t M = cid_class.size();
    if (M == 0) {
        return;
    }

    auto deps_of = [&](int cid) -> const Deps & { return vndeps[cid_vn[cid]]; };

    // kill effect of an instruction (which memory spaces / slot it invalidates).
    struct Kill {
        int slot = -1;
        bool g = false, h = false, c = false;
        bool any() const {
            return slot >= 0 || g || h || c;
        }
    };
    auto kill_of = [&](const Inst &in) -> Kill {
        Kill k;
        switch (in.op) {
            case Op::StoreSlot:
            case Op::StrAppendSlot:
            case Op::StoreImmSlot:
            case Op::StoreBImmSlot:
            case Op::StoreNSlot:
            case Op::StoreCSlot:
            case Op::CopySlot:
                k.slot = static_cast<int>(in.imm_u32);
                if (in.op == Op::StrAppendSlot) {
                    k.h = true;
                }
                break;
            case Op::StoreGlobal:
                k.g = true;
                break;
            case Op::StoreCapture:
                k.c = true;
                break;
            case Op::StoreIndex:
            case Op::StoreProperty:
            case Op::ArrayPush:
            case Op::ArraySpread:
                k.h = true;
                break;
            case Op::Call:
            case Op::CallSpread:
            case Op::CallMethod:
                k.g = k.h = k.c = true;
                break;
            default:
                break;
        }
        return k;
    };
    auto killed = [&](int cid, const Kill &k) -> bool {
        const Deps &d = deps_of(cid);
        if (k.slot >= 0 && d.has_slot(static_cast<uint32_t>(k.slot))) {
            return true;
        }
        if (k.g && d.global) {
            return true;
        }
        if (k.h && d.heap) {
            return true;
        }
        if (k.c && d.capture) {
            return true;
        }
        return false;
    };

    // gen[c] = c computed in b with no later kill (available at exit).
    // kill[c] = c killed in b with no later recompute (must be dropped from IN).
    // Both derived from each expression's LAST event in the block, so the
    // transfer OUT = gen | (IN & !kill) is correct even for values only
    // available on entry that a store in b invalidates.
    std::vector<std::vector<char>> GEN(NB), KILLB(NB);
    for (size_t b = 0; b < NB; b++) {
        GEN[b].assign(M, 0);
        KILLB[b].assign(M, 0);
        if (rpo_num[b] < 0) {
            continue;
        }
        std::vector<signed char> state(M, 0); // last event: +1 computed, -1 killed
        auto body_and_term = [&](ValueId v) {
            if (v < 0) {
                return;
            }
            const Inst &in = f.insts[v];
            Kill k = kill_of(in);
            if (k.any()) {
                for (size_t c = 0; c < M; c++) {
                    if (killed(static_cast<int>(c), k)) {
                        state[c] = -1;
                    }
                }
            }
            int cls = classify(in.op);
            if (cls != GC_OTHER && in.result != InvalidValue) {
                auto it = vn2cid.find(vn[v]);
                if (it != vn2cid.end()) {
                    state[it->second] = +1;
                }
            }
        };
        for (ValueId v : f.blocks[b].insts) {
            body_and_term(v);
        }
        if (f.blocks[b].terminator != InvalidValue) {
            body_and_term(f.blocks[b].terminator);
        }
        for (size_t c = 0; c < M; c++) {
            GEN[b][c] = (state[c] == 1);
            KILLB[b][c] = (state[c] == -1);
        }
    }

    // availability fixpoint: intersection (must) & union (may)
    std::vector<std::vector<char>> IN_ALL(NB), OUT_ALL(NB), IN_ANY(NB), OUT_ANY(NB);
    for (size_t b = 0; b < NB; b++) {
        OUT_ALL[b].assign(M, (rpo_num[b] < 0) ? 0 : 1); // top = full set
        OUT_ANY[b].assign(M, 0);
        IN_ALL[b].assign(M, 0);
        IN_ANY[b].assign(M, 0);
    }
    for (int meet = 0; meet < 2; meet++) {
        bool intersect_meet = (meet == 0);
        auto &INx = intersect_meet ? IN_ALL : IN_ANY;
        auto &OUTx = intersect_meet ? OUT_ALL : OUT_ANY;
        for (bool changed = true; changed;) {
            changed = false;
            for (BlockId b : rpo) {
                std::vector<char> in(M, intersect_meet ? 1 : 0);
                bool first = true;
                if (b == f.entry) {
                    std::fill(in.begin(), in.end(), 0);
                } else {
                    for (BlockId p : f.blocks[b].preds) {
                        if (p < 0 || static_cast<size_t>(p) >= NB || rpo_num[p] < 0) {
                            continue;
                        };
                        for (size_t c = 0; c < M; c++) {
                            in[c] = intersect_meet ? (in[c] & OUTx[p][c]) : (in[c] | OUTx[p][c]);
                        }
                        first = false;
                    }
                    if (first) {
                        std::fill(in.begin(), in.end(), 0);
                    }
                }
                INx[b] = in;
                std::vector<char> out(M);
                for (size_t c = 0; c < M; c++) {
                    out[c] = GEN[b][c] | (in[c] & !KILLB[b][c]);
                }
                if (out != OUTx[b]) {
                    OUTx[b] = out;
                    changed = true;
                }
            }
        }
    }

    // count fully/partially redundant cross-block uses
    long fx = 0, fx_loop = 0, part = 0;
    long lc[GC_N] = { 0 }, lc_loop[GC_N] = { 0 };
    for (BlockId b : rpo) {
        std::vector<char> avail = IN_ALL[b]; // available on ALL paths into b
        std::vector<char> anyav = IN_ANY[b]; // available on SOME path
        std::vector<char> local(M, 0);       // computed earlier in THIS block
        auto walk = [&](ValueId v) {
            if (v < 0) {
                return;
            }
            const Inst &in = f.insts[v];
            Kill k = kill_of(in);
            if (k.any()) {
                for (size_t c = 0; c < M; c++) {
                    if (killed(static_cast<int>(c), k)) {
                        avail[c] = anyav[c] = local[c] = 0;
                    }
                }
            }
            int cls = classify(in.op);
            if (cls == GC_OTHER || in.result == InvalidValue) {
                return;
            }
            auto it = vn2cid.find(vn[v]);
            if (it == vn2cid.end()) {
                return;
            }
            int c = it->second;
            // fully redundant across blocks
            if (avail[c]) {
                fx++;
                lc[cls]++;
                if (in_loop[b]) {
                    fx_loop++;
                    lc_loop[cls]++;
                }
            } else if (anyav[c] && !local[c]) {
                part++; // partially redundant (needs PRE/hoist)
            }
            local[c] = 1;
            anyav[c] = 1;
        };
        for (ValueId v : f.blocks[b].insts) {
            walk(v);
        }
        if (f.blocks[b].terminator != InvalidValue) {
            walk(f.blocks[b].terminator);
        }
    }

    if (fx == 0 && part == 0) {
        return;
    }
    totals.funcs_hit++;
    totals.xred += fx;
    totals.xred_loop += fx_loop;
    totals.part += part;
    for (int c = 0; c < GC_N; c++) {
        totals.cls[c] += lc[c];
        totals.cls_loop[c] += lc_loop[c];
    }
    fprintf(
        stderr, "[GVN] %-24s#%-3u B=%zu | xred=%ld(loop=%ld) part=%ld |", (fn_name && *fn_name) ? fn_name : "<anon>", fn_idx, rpo.size(),
        fx, fx_loop, part
    );
    for (int c = 0; c < GC_N; c++) {
        if (lc[c]) {
            fprintf(stderr, " %s=%ld(l%ld)", gc_name(c), lc[c], lc_loop[c]);
        }
    }
    fprintf(stderr, "\n");
}

// Reuses the RPO + Cooper-Harvey-Kennedy dominator + natural-loop
// machinery of gvn_report, but instead of counting redundancy, it decides, per
// alias-free proven int-array slot, the OUTERMOST natural loop across which the
// slot's backing pointer is invariant and that has a dedicated preheader.
ArrayHeaderHoist plan_array_header_hoist(const Func &f, const IntArraySlots &int_arr_slots, const IntArraySlots &guarded_slots) {
    ArrayHeaderHoist plan;
    if (int_arr_slots.empty() && guarded_slots.empty()) {
        return plan;
    }
    const size_t NB = f.blocks.size();
    if (NB == 0 || f.entry < 0 || static_cast<size_t>(f.entry) >= NB) {
        return plan;
    }

    auto unwrap_dup = [&](ValueId v) -> ValueId {
        for (int depth = 0; depth < 8 && v >= 0 && static_cast<size_t>(v) < f.insts.size(); depth++) {
            const Inst &in = f.inst(v);
            if (in.op != Op::Dup || in.operands.size() != 1) {
                break;
            }
            v = in.operands[0];
        }
        return v;
    };

    // drop any proven slot that is copied to another slot.
    // analyze_int_array_slots treats `t = s` (StoreSlot @t = LoadSlot @s) and CopySlot(src=s) as benign for s
    std::unordered_set<uint32_t> aliased;
    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StoreSlot && !in.operands.empty()) {
                const Inst &rhs = f.inst(unwrap_dup(in.operands[0]));
                if (rhs.op == Op::LoadSlot && rhs.imm_u32 != in.imm_u32) {
                    aliased.insert(rhs.imm_u32);
                }
            } else if (in.op == Op::CopySlot) {
                uint32_t src = static_cast<uint32_t>(in.imm_int);
                if (src != in.imm_u32) {
                    aliased.insert(src);
                }
            }
        }
    }
    std::unordered_set<uint32_t> safe_slots;
    for (uint32_t s : int_arr_slots) {
        if (!aliased.count(s)) {
            safe_slots.insert(s);
        }
    }
    for (uint32_t s : guarded_slots) {
        if (!aliased.count(s)) {
            safe_slots.insert(s);
        }
    }
    if (safe_slots.empty()) {
        return plan;
    }

    // reverse-postorder over reachable blocks
    std::vector<int> rpo_num(NB, -1);
    std::vector<BlockId> order;
    {
        std::vector<char> seen(NB, 0);
        std::vector<std::pair<BlockId, size_t>> stk;
        stk.push_back({ f.entry, 0 });
        seen[f.entry] = 1;
        while (!stk.empty()) {
            BlockId b = stk.back().first;
            size_t &i = stk.back().second;
            const Block &B = f.blocks[b];
            if (i < B.succs.size()) {
                BlockId s = B.succs[i++];
                if (s >= 0 && static_cast<size_t>(s) < NB && !seen[s]) {
                    seen[s] = 1;
                    stk.push_back({ s, 0 });
                }
            } else {
                order.push_back(b);
                stk.pop_back();
            }
        }
    }
    std::vector<BlockId> rpo(order.rbegin(), order.rend());
    for (size_t i = 0; i < rpo.size(); i++) {
        rpo_num[rpo[i]] = static_cast<int>(i);
    }

    // dominator tree (Cooper-Harvey-Kennedy)
    std::vector<BlockId> idom(NB, InvalidBlock);
    idom[f.entry] = f.entry;
    auto intersect = [&](BlockId a, BlockId b) -> BlockId {
        while (a != b) {
            while (rpo_num[a] > rpo_num[b]) {
                a = idom[a];
            }
            while (rpo_num[b] > rpo_num[a]) {
                b = idom[b];
            }
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (BlockId b : rpo) {
            if (b == f.entry) {
                continue;
            }
            BlockId newidom = InvalidBlock;
            for (BlockId p : f.blocks[b].preds) {
                if (p < 0 || static_cast<size_t>(p) >= NB || rpo_num[p] < 0) {
                    continue;
                }
                if (idom[p] == InvalidBlock) {
                    continue;
                }
                newidom = (newidom == InvalidBlock) ? p : intersect(p, newidom);
            }
            if (newidom != InvalidBlock && idom[b] != newidom) {
                idom[b] = newidom;
                changed = true;
            }
        }
    }
    auto dominates = [&](BlockId a, BlockId b) -> bool {
        if (a == b) {
            return true;
        }
        for (BlockId x = b; x != InvalidBlock && x != f.entry; x = idom[x]) {
            if (idom[x] == x) {
                break;
            }
            if (idom[x] == a) {
                return true;
            }
        }
        return a == f.entry;
    };

    // natural loops: header h + body set (back edge n->h where h dom n)
    // Multiple back edges to the same header union into one loop.
    std::unordered_map<BlockId, std::vector<char>> loop_body; // header -> body mask
    for (BlockId n : rpo) {
        for (BlockId h : f.blocks[n].succs) {
            if (h < 0 || static_cast<size_t>(h) >= NB || rpo_num[h] < 0) {
                continue;
            }
            if (!dominates(h, n)) {
                continue; // not a back edge
            }
            auto &body = loop_body[h];
            if (body.empty()) {
                body.assign(NB, 0);
            }
            body[h] = 1;
            if (!body[n]) {
                body[n] = 1;
                std::vector<BlockId> work{ n };
                while (!work.empty()) {
                    BlockId x = work.back();
                    work.pop_back();
                    for (BlockId p : f.blocks[x].preds) {
                        if (p < 0 || static_cast<size_t>(p) >= NB) {
                            continue;
                        }
                        if (!body[p]) {
                            body[p] = 1;
                            work.push_back(p);
                        }
                    }
                }
            }
        }
    }
    if (loop_body.empty()) {
        return plan;
    }

    // within a block, does an instruction resize/rebind slot s?
    //   StoreSlot @s                (rebind: the slot may point elsewhere)
    //   StoreIndex(obj=LoadSlot@s)  (OOB miss escapes to jit_set_index -> resize)
    //   CallMethod(recv=LoadSlot@s) (push -> resize, any method)
    auto block_resizes = [&](const Block &b, uint32_t s) -> bool {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StoreSlot && in.imm_u32 == s) {
                return true;
            };

            if (in.op == Op::CopySlot && in.imm_u32 == s) {
                return true;
            };

            if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot) &&
                in.imm_u32 == s) {
                return true;
            }
            if (in.op == Op::CallMethod && !in.operands.empty()) {
                const Inst &recv = f.inst(unwrap_dup(in.operands[0]));
                if (recv.op == Op::LoadSlot && recv.imm_u32 == s) {
                    return true;
                }
            }
        }
        return false;
    };

    // Does block b read slot s via LoadIndex(obj=LoadSlot@s)?
    auto block_reads_index = [&](const Block &b, uint32_t s) -> bool {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadIndex && !in.operands.empty()) {
                const Inst &obj = f.inst(unwrap_dup(in.operands[0]));
                if (obj.op == Op::LoadSlot && obj.imm_u32 == s) {
                    return true;
                }
            }
        }
        return false;
    };

    auto block_has_call = [&](const Block &b) -> bool {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::Call || in.op == Op::CallMethod || in.op == Op::CallSpread || in.op == Op::NewInstance) {
                return true;
            }
        }
        return false;
    };

    // For each safe slot, pick the OUTERMOST loop (largest body) that both contains
    // at least one qualifying LoadIndex of slot, is resize/rebind-free for slot in
    // every body block, and has a unique loop-external predecessor of its
    // header (the preheader) which is itself resize/rebind-free for slot.
    for (uint32_t slot : safe_slots) {
        const bool is_guarded = int_arr_slots.count(slot) == 0;
        BlockId best_hdr = InvalidBlock;
        BlockId best_pre = InvalidBlock;
        long best_size = -1;
        for (auto &kv : loop_body) {
            BlockId h = kv.first;
            const std::vector<char> &body = kv.second;
            bool reads = false;
            long bsize = 0;
            bool resizes = false;
            for (BlockId bb = 0; bb < static_cast<BlockId>(NB); bb++) {
                if (!body[bb]) {
                    continue;
                }
                bsize++;
                if (block_resizes(f.blocks[bb], slot) || (is_guarded && block_has_call(f.blocks[bb]))) {
                    resizes = true;
                    break;
                }
                if (!reads && block_reads_index(f.blocks[bb], slot)) {
                    reads = true;
                }
            }
            if (resizes || !reads) {
                continue;
            }
            BlockId pre = InvalidBlock;
            bool unique_pre = true;

            for (BlockId p : f.blocks[h].preds) {
                if (p < 0 || static_cast<size_t>(p) >= NB) {
                    continue;
                }
                if (body[p]) {
                    continue; // back edge, inside loop
                }
                if (pre == InvalidBlock) {
                    pre = p;
                } else {
                    unique_pre = false;
                    break;
                }
            }

            if (!unique_pre || pre == InvalidBlock) {
                continue;
            }
            if (is_guarded) {
                if (f.blocks[pre].terminator == InvalidValue || f.inst(f.blocks[pre].terminator).op != Op::Jump ||
                    f.inst(f.blocks[pre].terminator).target0 != h) {
                    continue;
                }
            } else if (block_resizes(f.blocks[pre], slot)) {
                continue;
            }

            if (bsize > best_size) {
                best_size = bsize;
                best_hdr = h;
                best_pre = pre;
            }
        }
        if (best_hdr == InvalidBlock) {
            continue;
        }
        plan.materialize[best_pre].push_back(slot);
        const std::vector<char> &body = loop_body[best_hdr];
        for (BlockId bb = 0; bb < static_cast<BlockId>(NB); bb++) {
            if (body[bb]) {
                plan.valid[bb].insert(slot);
            }
        }
        plan.slots.insert(slot);
    }
    return plan;
}

bool cleanup_branches(Func &f) {
    bool any = false;
    for (int iter = 0; iter < 8; iter++) {
        bool changed = false;
        for (Block &b : f.blocks) {
            changed |= simplify_block(f, b);
        }
        changed |= eliminate_dead_stores(f);
        bool preds_changed = false;
        for (Block &b : f.blocks) {
            preds_changed |= fold_branch(f, b);
        }
        if (preds_changed) {
            rebuild_preds(f);
            changed = true;
        }
        if (thread_jumps(f)) {
            rebuild_preds(f);
            changed = true;
        }
        if (merge_blocks(f)) {
            changed = true;
        }
        if (remove_unreachable_blocks(f)) {
            changed = true;
        }
        any |= changed;
        if (!changed) {
            break;
        }
    }
    return any;
}

bool optimize(Func &f) {
    bool any = thread_phi_branches(f);

    // Iterate to a fixpoint: each pass can expose work for the others
    //      (const-prop -> const-fold -> branch-fold -> jump-thread -> more dead/foldable code)
    for (int iter = 0; iter < 16; iter++) {
        bool changed = false;
        for (Block &b : f.blocks) {
            changed |= propagate_slot_consts(f, b);
            changed |= local_value_numbering(f, b);
            changed |= simplify_block(f, b);
            changed |= eliminate_slot_round_trips(f, b);
            changed |= fuse_slot_stores(f, b);
        }
        changed |= eliminate_dead_stores(f);
        bool preds_changed = false;
        for (Block &b : f.blocks) {
            preds_changed |= fold_branch(f, b);
        }
        if (preds_changed) {
            rebuild_preds(f);
            changed = true;
        }
        if (thread_jumps(f)) {
            rebuild_preds(f);
            changed = true;
        }
        if (merge_blocks(f)) {
            changed = true;
        }
        if (remove_unreachable_blocks(f)) {
            changed = true;
        }
        any |= changed;
        if (!changed) {
            break;
        }
    }
    return any;
}

// Map a Constant pool entry to an IR type
// STRING/FUNCTION -> Ty::Heap (boxed references, LoadGlobal lowering already produces a Value)
// NONE -> Ty::None
// INT -> Int48 (range-checked by the bytecode emitter for OP_LOAD_CONST)
// FLOAT -> Ty::Float
static Ty const_pool_type(const nari::bytecode::Constant &c) {
    using nari::bytecode::Constant;
    switch (c.type) {
        case Constant::Type::INT:
            return Ty::Int48;
        case Constant::Type::FLOAT:
            return Ty::Float;
        case Constant::Type::NONE:
            return Ty::None;
        case Constant::Type::STRING:
        case Constant::Type::FUNCTION:
            return Ty::Heap;
    }
    return Ty::Unknown;
}

// tracks a running "top-of-stack type" over a function's bytecode and records it at each OP_STORE_GLOBAL / OP_STORE_VAR
// handles `let X = <literal>`
struct GlobalStoreInfo {
    Ty value_ty = Ty::Bottom;
    bool poisoned = false; // multiple stores or unrecognized initializer
    uint32_t count = 0;
};

GlobalTypeMap analyze_const_globals(const nari::bytecode::Chunk &chunk) {
    using namespace nari::bytecode;
    GlobalTypeMap out;
    std::unordered_map<uint32_t, GlobalStoreInfo> infos;

    // Bytecode shorts are big-endian
    auto u16_at = [&](const ByteArray &code, size_t pc) -> uint16_t {
        return uint16_t((uint16_t(code[pc]) << 8) | uint16_t(code[pc + 1]));
    };

    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        // tos: type of value currently on top of abstract stack (Bottom = unknown / nothing tracked).
        Ty tos = Ty::Bottom;
        // local_ty[slot] = type if known, Bottom otherwise. Limited to function's locals.
        std::vector<Ty> local_ty(fn.var_names.size(), Ty::Bottom);

        auto clear_all = [&]() {
            tos = Ty::Bottom;
            std::fill(local_ty.begin(), local_ty.end(), Ty::Bottom);
        };

        size_t pc = 0;
        while (pc < code.size()) {
            OpCode op = OpCode(code[pc]);
            size_t op_pc = pc;
            size_t instruction_size = decoded_instruction_size(code, pc);
            if (instruction_size == 0) {
                clear_all();
                break;
            }
            if (op == OpCode::OP_MAKE_CLOSURE) {
                // MAKE_CLOSURE pushes a function value; treat as unknown tos.
                tos = Ty::Unknown;
            }
            switch (op) {
                case OpCode::OP_LOAD_CONST: {
                    uint16_t idx = u16_at(code, pc + 1);
                    if (idx < fn.constants.size()) {
                        tos = const_pool_type(fn.constants[idx]);
                    } else {
                        tos = Ty::Unknown;
                    }
                    break;
                }
                case OpCode::OP_LOAD_NONE:
                    tos = Ty::None;
                    break;
                case OpCode::OP_LOAD_TRUE:
                case OpCode::OP_LOAD_FALSE:
                    tos = Ty::Bool;
                    break;
                case OpCode::OP_LOAD_ZERO:
                case OpCode::OP_LOAD_ONE:
                    tos = Ty::Int48;
                    break;
                case OpCode::OP_LOAD_VAR: {
                    uint16_t slot = u16_at(code, pc + 1);
                    tos = (slot < local_ty.size()) ? local_ty[slot] : Ty::Bottom;
                    if (tos == Ty::Bottom) {
                        tos = Ty::Unknown;
                    }
                    break;
                }
                case OpCode::OP_STORE_VAR: {
                    uint16_t slot = u16_at(code, pc + 1);
                    // Record (peek without consuming)
                    if (slot < local_ty.size()) {
                        // subsequent store to same slot with a different type invalidates record
                        Ty new_ty = (tos == Ty::Bottom) ? Ty::Unknown : tos;
                        if (local_ty[slot] == Ty::Bottom) {
                            local_ty[slot] = new_ty;
                        } else if (local_ty[slot] != new_ty) {
                            local_ty[slot] = Ty::Unknown;
                        }
                    }
                    break;
                }
                case OpCode::OP_STORE_GLOBAL: {
                    uint16_t name = u16_at(code, pc + 1);
                    GlobalStoreInfo &gi = infos[name];
                    gi.count++;
                    if (gi.count > 1) {
                        gi.poisoned = true;
                    } else {
                        Ty t = (tos == Ty::Bottom) ? Ty::Unknown : tos;
                        if (t == Ty::Unknown) {
                            gi.poisoned = true;
                        } else {
                            gi.value_ty = t;
                        }
                    }
                    break;
                }
                case OpCode::OP_POP:
                    tos = Ty::Bottom;
                    break;
                case OpCode::OP_DUP:
                    // tos unchanged on top.
                    break;
                // Anything that branches, calls, returns, or otherwise hides dataflow, clear all tracked state.
                case OpCode::OP_JUMP:
                case OpCode::OP_JUMP_IF_FALSE:
                case OpCode::OP_JUMP_IF_TRUE:
                case OpCode::OP_JUMP_IF_NONE:
                case OpCode::OP_CALL:
                case OpCode::OP_SELF_TAIL_CALL:
                case OpCode::OP_RETURN:
                case OpCode::OP_THROW:
                case OpCode::OP_SETUP_TRY:
                case OpCode::OP_POP_TRY:
                case OpCode::OP_BEGIN_CATCH:
                case OpCode::OP_BEGIN_FINALLY:
                    clear_all();
                    break;
                default:
                    // Unmodeled op: clear tos but keep local map (most ops
                    // don't store to locals). For safety on STORE_CAPTURE,
                    // SET_INDEX, etc., we just lose tos.
                    tos = Ty::Bottom;
                    break;
            }
            pc = op_pc + instruction_size;
        }
    }

    for (const auto &kv : infos) {
        const GlobalStoreInfo &gi = kv.second;
        if (!gi.poisoned && gi.count == 1 && gi.value_ty != Ty::Bottom && gi.value_ty != Ty::Unknown) {
            out[kv.first] = gi.value_ty;
        }
    }

    if (getenv("NARI_DBG_GCT") != nullptr) {
        fprintf(stderr, "[GCT] %zu write-once globals typed\n", out.size());
        for (const auto &kv : out) {
            const char *name = "<oob>";
            if (kv.first < chunk.strings.size()) {
                name = chunk.strings[kv.first].c_str();
            }
            const char *tn = "?";
            switch (kv.second) {
                case Ty::Int48:
                    tn = "Int48";
                    break;
                case Ty::Float:
                    tn = "Float";
                    break;
                case Ty::Bool:
                    tn = "Bool";
                    break;
                case Ty::None:
                    tn = "None";
                    break;
                case Ty::Heap:
                    tn = "Heap";
                    break;
                default:
                    break;
            }
            fprintf(stderr, "[GCT]   #%u (%s) -> %s\n", kv.first, name, tn);
        }
    }

    return out;
}

GlobalIntMap analyze_const_int_globals(const nari::bytecode::Chunk &chunk, const GlobalTypeMap &types) {
    using namespace nari::bytecode;
    GlobalIntMap out;
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        std::vector<std::optional<int64_t>> locals(fn.var_names.size());
        std::optional<int64_t> top;
        for (size_t pc = 0; pc < code.size();) {
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                break;
            }
            const OpCode op = OpCode(code[pc]);
            const uint32_t operand = pc + 2 < code.size() ? (uint32_t(code[pc + 1]) << 8) | code[pc + 2] : UINT32_MAX;
            if (op == OpCode::OP_LOAD_CONST) {
                top = operand < fn.constants.size() && fn.constants[operand].type == Constant::Type::INT
                          ? std::optional<int64_t>(fn.constants[operand].as_int)
                          : std::nullopt;
            } else if (op == OpCode::OP_LOAD_ZERO || op == OpCode::OP_LOAD_ONE) {
                top = op == OpCode::OP_LOAD_ONE ? 1 : 0;
            } else if (op == OpCode::OP_LOAD_VAR) {
                top = operand < locals.size() ? locals[operand] : std::nullopt;
            } else if (op == OpCode::OP_STORE_VAR) {
                if (operand < locals.size()) {
                    locals[operand] = top;
                }
            } else if (op == OpCode::OP_STORE_GLOBAL) {
                auto type = types.find(operand);
                if (top && type != types.end() && type->second == Ty::Int48) {
                    out[operand] = *top;
                }
            } else if (op == OpCode::OP_DUP) {
                // The top value is unchanged.
            } else if (op == OpCode::OP_JUMP || op == OpCode::OP_JUMP_IF_FALSE || op == OpCode::OP_JUMP_IF_TRUE ||
                       op == OpCode::OP_JUMP_IF_NONE || op == OpCode::OP_CALL || op == OpCode::OP_RETURN ||
                       op == OpCode::OP_SELF_TAIL_CALL || op == OpCode::OP_THROW) {
                top.reset();
                std::fill(locals.begin(), locals.end(), std::nullopt);
            } else {
                top.reset();
            }
            pc += size;
        }
    }
    return out;
}

// Identify slots whose runtime value is always an int-only array.
// roughly, every definition must be a MakeArray of int initializers (or empty) or a self
// round-trip, and every mutation (push / SetIndex) must store an int.
//
// Any other use escapes the contents and disqualifies the slot.
IntArraySlots int_array_candidates(const Func &f) {
    IntArraySlots out;
    if (f.num_slots == 0) {
        return out;
    }

    // Candidate set = slots written by at least one int-initialized MakeArray
    // and never written by anything else or a self round-trip (params excluded).
    // Every disqualification is unconditional
    std::vector<bool> candidate(f.num_slots, false);
    std::vector<bool> disqualified(f.num_slots, false);
    for (uint32_t s = 0; s < f.num_params && s < f.num_slots; s++) {
        disqualified[s] = true;
    }
    for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; s++) {
        if (f.captured_local_slots[s]) {
            disqualified[s] = true;
        }
    }

    auto is_int_ty = [](Ty t) { return t == Ty::Int48; };

    // Collect StoreSlot definitions for each slot
    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                in.op == Op::CopySlot || in.op == Op::StrAppendSlot) {
                if (in.imm_u32 < f.num_slots) {
                    disqualified[in.imm_u32] = true;
                }
                continue;
            }
            if (in.op != Op::StoreSlot) {
                continue;
            }
            uint32_t s = in.imm_u32;
            if (s >= f.num_slots || disqualified[s]) {
                continue;
            }
            const Inst &val = f.inst(in.operands[0]);
            if (val.op == Op::MakeArray) {
                // Every initializer must be Int48-typed (or the array is empty).
                bool ok = true;
                for (ValueId iv : val.operands) {
                    if (!is_int_ty(f.inst(iv).type)) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    candidate[s] = true;
                    continue;
                }
                disqualified[s] = true;
            } else if (val.op == Op::LoadSlot && val.imm_u32 == s) {
                // self round-trip (`grid = grid` no-op); ignore
                continue;
            } else if (val.op == Op::LoadSlot && val.imm_u32 < f.num_slots) {
                // cross-slot rebind: only allow if the source is also a
                // candidate int-array slot. We can't decide that here in a
                // single pass, disqualify just in case
                // but i'll revisit this later when multipass happens.
                disqualified[s] = true;
            } else {
                // Any other RHS (Call result, LoadGlobal, LoadIndex, etc.) could be a non-int array.
                disqualified[s] = true;
            }
        }
    }

    for (uint32_t s = 0; s < f.num_slots; s++) {
        if (candidate[s] && !disqualified[s]) {
            out.insert(s);
        }
    }
    return out;
}

IntArraySlots analyze_int_array_slots(const Func &f, uint32_t push_method_name_idx, uint32_t length_method_name_idx) {
    IntArraySlots out;
    if (f.num_slots == 0) {
        return out;
    }

    // whitelist `arr.length()` as a non-escaping pure read on an int-array candidate.
    const bool length_ok = length_method_name_idx != UINT32_MAX;

    // candidate set = slots that COULD hold an int-array based on their definitions alone
    IntArraySlots cand_set = int_array_candidates(f);
    std::vector<bool> candidate(f.num_slots, false);
    std::vector<bool> disqualified(f.num_slots, false);
    for (uint32_t s : cand_set) {
        candidate[s] = true;
    }
    for (uint32_t s = 0; s < f.num_slots; s++) {
        if (!candidate[s]) {
            disqualified[s] = true;
        }
    }

    auto is_int_ty = [](Ty t) { return t == Ty::Int48; };

    // walk every Inst's operands.
    // For each operand that is a LoadSlot of a candidate slot, decide whether the parent instruction is allowed.
    auto is_loadslot_of_candidate = [&](ValueId op, uint32_t *out_slot) -> bool {
        if (op == InvalidValue) {
            return false;
        }
        for (int depth = 0; depth < 8; depth++) {
            const Inst &dup = f.inst(op);
            if (dup.op != Op::Dup || dup.operands.size() != 1) {
                break;
            }
            op = dup.operands[0];
            if (op == InvalidValue) {
                return false;
            }
        }
        const Inst &src = f.inst(op);
        if (src.op != Op::LoadSlot) {
            return false;
        }
        if (src.imm_u32 >= f.num_slots) {
            return false;
        }
        if (!candidate[src.imm_u32] || disqualified[src.imm_u32]) {
            return false;
        }
        *out_slot = src.imm_u32;
        return true;
    };

    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            // Examine each operand position by the parent's op.
            switch (in.op) {
                case Op::Pop:
                case Op::Dup:
                    // pure stack ops on the value don't escape the array
                    break;
                case Op::StoreSlot: {
                    // Already classified above. Re-validate: the RHS is the
                    // only operand; if it was a LoadSlot of a candidate, that
                    // candidate is being read - the read alone doesn't escape.
                    // We treat StoreSlot reading a candidate as benign.
                    break;
                }
                case Op::LoadIndex: {
                    // operand[0] = obj, operand[1] = idx. Reading is benign.
                    break;
                }
                case Op::StoreIndex: {
                    // operand[0]=obj, operand[1]=idx, operand[2]=val. If obj
                    // is candidate, the value stored must be Int48.
                    uint32_t s = 0;
                    if (is_loadslot_of_candidate(in.operands[0], &s)) {
                        const Inst &val = f.inst(in.operands[2]);
                        if (!is_int_ty(val.type)) {
                            disqualified[s] = true;
                        }
                    }
                    // operand[2] could itself be a LoadSlot of a candidate; if
                    // so it's just a read - benign.
                    break;
                }
                case Op::CallMethod: {
                    // operand[0] = receiver; rest = args. If receiver is a
                    // candidate, only two method calls keep it int-array-pure:
                    //   push(<Int48>)  (argc==1) - in-place int append,
                    //   length()       (argc==0) - pure read of the element count
                    //
                    // any other method conservatively escapes the receiver.
                    if (in.operands.empty()) {
                        break;
                    }
                    uint32_t s = 0;
                    bool recv_is_cand = is_loadslot_of_candidate(in.operands[0], &s);
                    if (recv_is_cand) {
                        bool is_push = in.imm_u32 == push_method_name_idx && in.imm_int == 1 && in.operands.size() == 2;
                        bool is_length = length_ok && in.imm_u32 == length_method_name_idx && in.imm_int == 0 && in.operands.size() == 1;
                        if (is_push) {
                            const Inst &arg = f.inst(in.operands[1]);
                            if (!is_int_ty(arg.type)) {
                                disqualified[s] = true;
                            }
                        } else if (is_length) {
                            // pure read: benign, keep the slot a candidate.
                        } else {
                            disqualified[s] = true;
                        }
                    }
                    // Any non-receiver argument that's a candidate -> escape.
                    for (size_t i = 1; i < in.operands.size(); i++) {
                        uint32_t s2 = 0;
                        if (is_loadslot_of_candidate(in.operands[i], &s2)) {
                            disqualified[s2] = true;
                        }
                    }
                    break;
                }
                case Op::Call:
                case Op::CallSpread:
                case Op::StoreGlobal:
                case Op::StoreCapture:
                case Op::StoreProperty:
                case Op::LoadProperty:
                case Op::JsGetPropStatic:
                case Op::MakeArray:
                case Op::ArrayPush:
                case Op::ArraySpread:
                case Op::MakeObject:
                case Op::StrConcat:
                case Op::StrAppendSlot:
                case Op::FormatValue:
                case Op::IterArray:
                case Op::Return: {
                    // Any candidate flowing into these ops escapes (StoreCapture
                    // writes the value into a shared closure cell).
                    for (ValueId op : in.operands) {
                        uint32_t s = 0;
                        if (is_loadslot_of_candidate(op, &s)) {
                            disqualified[s] = true;
                        }
                    }
                    break;
                }
                default: {
                    // Conservative for any op we didn't enumerate: if it has a
                    // candidate operand, mark escape.
                    for (ValueId op : in.operands) {
                        uint32_t s = 0;
                        if (is_loadslot_of_candidate(op, &s)) {
                            disqualified[s] = true;
                        }
                    }
                    break;
                }
            }
        }
        for (ValueId pv : b.phis) {
            for (ValueId op : f.inst(pv).operands) {
                uint32_t s = 0;
                if (is_loadslot_of_candidate(op, &s)) {
                    disqualified[s] = true;
                }
            }
        }
        if (b.terminator != InvalidValue) {
            for (ValueId op : f.inst(b.terminator).operands) {
                uint32_t s = 0;
                if (is_loadslot_of_candidate(op, &s)) {
                    disqualified[s] = true;
                }
            }
        }
    }

    for (uint32_t s = 0; s < f.num_slots; s++) {
        if (candidate[s] && !disqualified[s]) {
            out.insert(s);
        }
    }

    if (getenv("NARI_DBG_IAS") != nullptr) {
        const char *fname = f.meta ? f.meta->name.c_str() : "<anon>";
        fprintf(stderr, "[IAS] %s: %zu int-array slots:", fname, out.size());
        for (uint32_t s : out) {
            fprintf(stderr, " @%u", s);
        }
        fprintf(stderr, "\n");
    }

    return out;
}

void infer_types(
    Func &func, std::vector<Ty> &slot_ty, const GlobalTypeMap *global_types, const IntArraySlots *int_array_slots, bool int48_params,
    const IntArraySlots *readonly_int_array_slots
) {
    // Optimistic init: non-param slots start Bottom (refined upward by their
    // stores); params are dynamically typed at entry, so Unknown. Non-const value
    // types start Bottom; constants are fixed.
    // params seeded Int48 (entry guards enforce it).
    const Ty param_seed_ty = int48_params ? Ty::Int48 : Ty::Unknown;

    slot_ty.assign(func.num_slots, Ty::Bottom);
    for (uint32_t s = 0; s < func.num_params && s < func.num_slots; s++) {
        slot_ty[s] = param_seed_ty;
    }
    for (uint32_t s = 0; s < func.captured_local_slots.size() && s < func.num_slots; s++) {
        if (func.captured_local_slots[s]) {
            slot_ty[s] = Ty::Unknown;
        }
    }
    for (Inst &in : func.insts) {
        switch (in.op) {
            case Op::IConst:
                in.type = Ty::Int48;
                break;
            case Op::FConst:
                in.type = Ty::Float;
                break;
            case Op::BConst:
                in.type = Ty::Bool;
                break;
            case Op::NConst:
                in.type = Ty::None;
                break;
            default:
                in.type = Ty::Bottom;
                break;
        }
    }

    bool changed = true;
    int guard = 0;
    while (changed && guard++ < 128) {
        changed = false;

        // value types from operands / slot types
        for (Inst &in : func.insts) {
            Ty nt = in.type;
            switch (in.op) {
                case Op::LoadSlot:
                    nt = (in.imm_u32 < slot_ty.size()) ? slot_ty[in.imm_u32] : Ty::Unknown;
                    break;
                case Op::LoadGlobal: {
                    Ty t = Ty::Unknown;
                    if (global_types) {
                        auto it = global_types->find(in.imm_u32);
                        if (it != global_types->end()) {
                            t = it->second;
                        }
                    }
                    nt = t;
                    break;
                }
                case Op::Call:
                case Op::CallSpread:
                case Op::LoadProperty:
                case Op::JsGetPropStatic:
                case Op::LoadCapture:
                case Op::MakeArray:
                case Op::ArrayPush:
                case Op::ArraySpread:
                case Op::MakeObject:
                case Op::StrConcat:
                case Op::StrAppendSlot:
                case Op::FormatValue:
                case Op::IterArray:
                    nt = Ty::Unknown;
                    break;
                case Op::CallMethod:
                    nt = in.proven_int48 ? Ty::Int48 : Ty::Unknown;
                    break;
                case Op::LoadIndex: {
                    // Integer-only elements imply an integer result only when
                    // control flow also proves the read stays in bounds.
                    nt = Ty::Unknown;
                    if (in.proven_inbounds && (int_array_slots || readonly_int_array_slots) && in.operands.size() >= 2 &&
                        func.inst(in.operands[1]).type == Ty::Int48) {
                        const Inst &obj = func.inst(in.operands[0]);
                        if (obj.op == Op::LoadSlot && ((int_array_slots && int_array_slots->count(obj.imm_u32)) ||
                                                       (readonly_int_array_slots && readonly_int_array_slots->count(obj.imm_u32)))) {
                            nt = Ty::Int48;
                        }
                    }
                    break;
                }
                case Op::StoreIndex:
                    nt = func.inst(in.operands[2]).type;
                    break;
                case Op::StoreProperty:
                    nt = func.inst(in.operands[1]).type;
                    break;
                case Op::Dup:
                    nt = func.inst(in.operands[0]).type;
                    break;
                case Op::Not:
                case Op::JsTruthy:
                case Op::IsNone:
                    nt = Ty::Bool;
                    break;
                case Op::INeg: {
                    const Inst &src = func.inst(in.operands[0]);
                    if (src.op == Op::IConst && src.imm_int != Value::INT48_MIN) {
                        nt = Ty::Int48;
                    } else if (src.type == Ty::Float || src.type == Ty::Bool || src.type == Ty::None || src.type == Ty::Heap) {
                        nt = Ty::Float;
                    } else {
                        nt = Ty::Number;
                    }
                    break;
                }
                case Op::INot:
                case Op::IAnd:
                case Op::IOr:
                case Op::IXor:
                case Op::IShl:
                case Op::IShr:
                case Op::JsBitBinary:
                case Op::JsBitNot:
                    nt = Ty::Int48;
                    break;
                case Op::DynAdd:
                case Op::DynSub:
                case Op::DynMul:
                case Op::DynMod:
                case Op::DynDiv:
                    nt = in.proven_int48 ? Ty::Int48 : arith_type(in.op, func.inst(in.operands[0]).type, func.inst(in.operands[1]).type);
                    break;
                case Op::DynCmpLt:
                case Op::DynCmpLe:
                case Op::DynCmpGt:
                case Op::DynCmpGe:
                case Op::DynCmpEq:
                case Op::DynCmpNe:
                case Op::DynStrictCmpEq:
                case Op::DynStrictCmpNe:
                    nt = Ty::Bool;
                    break;
                case Op::Phi: {
                    // Type of a phi is the join of its operand types.
                    // (Operands may be a subset of predecessors when some are
                    // back-edges; that's fine - join over what's known is sound
                    // because back-edges into phi-bearing blocks were rejected
                    // by the builder.)
                    Ty acc = Ty::Bottom;
                    for (ValueId op : in.operands) {
                        if (op != InvalidValue) {
                            acc = join(acc, func.inst(op).type);
                        }
                    }
                    nt = acc;
                    break;
                }
                default:
                    break;
            }
            if (nt != in.type) {
                in.type = nt;
                changed = true;
            }
        }

        // 2) slot types = join of all values stored to them
        std::vector<Ty> ns(func.num_slots, Ty::Bottom);
        for (uint32_t s = 0; s < func.num_params && s < func.num_slots; s++) {
            ns[s] = param_seed_ty;
        }
        for (uint32_t s = 0; s < func.captured_local_slots.size() && s < func.num_slots; s++) {
            if (func.captured_local_slots[s]) {
                ns[s] = Ty::Unknown;
            }
        }
        for (const Block &b : func.blocks) {
            for (ValueId v : b.insts) {
                const Inst &in = func.inst(v);
                // fused slot-store ops (StoreImmSlot/StoreBImmSlot/ StoreNSlot/StoreCSlot/CopySlot)
                // contribute the same slot-type information as the split IConst/BConst/.../StoreSlot form they replaced
                if (in.imm_u32 >= ns.size()) {
                    continue;
                }
                switch (in.op) {
                    case Op::StoreSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], func.inst(in.operands[0]).type);
                        break;
                    case Op::StoreImmSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Int48);
                        break;
                    case Op::StoreBImmSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Bool);
                        break;
                    case Op::StoreNSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::None);
                        break;
                    case Op::StoreCSlot:
                        // LoadConst had type Unknown in the original inference
                        // (constants can be any of int/float/string/none/func), preserve that type for parity.
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Unknown);
                        break;
                    case Op::StrAppendSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Unknown);
                        break;
                    case Op::CopySlot: {
                        // CopySlot @src -> @dst propagates the src slot type.
                        // The source slot is stored in in.imm_int (see fuse_slot_stores).
                        uint32_t src = static_cast<uint32_t>(in.imm_int);
                        if (src < slot_ty.size()) {
                            ns[in.imm_u32] = join(ns[in.imm_u32], slot_ty[src]);
                        } else {
                            ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Unknown);
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
        }
        for (uint32_t s = 0; s < func.num_slots; s++) {
            if (ns[s] != slot_ty[s]) {
                slot_ty[s] = ns[s];
                changed = true;
            }
        }
    }

    // Any value/slot still Bottom is unreachable/uncomputed -> treat as Unknown so the lowering uses the safe dynamic
    // path.
    for (Inst &in : func.insts) {
        if (in.type == Ty::Bottom) {
            in.type = Ty::Unknown;
        }
    }
    for (Ty &ty : slot_ty) {
        if (ty == Ty::Bottom) {
            ty = Ty::Unknown;
        }
    }
}

bool specialize_types(Func &f) {
    bool changed = false;
    auto ty = [&](ValueId v) -> Ty { return v == InvalidValue ? Ty::Unknown : f.inst(v).type; };
    for (Inst &in : f.insts) {
        if (in.operands.size() < 2) {
            continue;
        }
        Ty a = ty(in.operands[0]);
        Ty b = ty(in.operands[1]);
        Op old = in.op;
        switch (in.op) {
            case Op::DynAdd:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::IAdd;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FAdd;
                }
                break;
            case Op::DynSub:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ISub;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FSub;
                }
                break;
            case Op::DynMul:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::IMul;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FMul;
                }
                break;
            case Op::DynMod:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::IMod;
                }
                break;
            case Op::DynDiv:
                if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FDiv;
                }
                break;
            case Op::DynCmpLt:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpLt;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpLt;
                }
                break;
            case Op::DynCmpLe:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpLe;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpLe;
                }
                break;
            case Op::DynCmpGt:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpGt;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpGt;
                }
                break;
            case Op::DynCmpGe:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpGe;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpGe;
                }
                break;
            case Op::DynCmpEq:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpEq;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpEq;
                }
                break;
            case Op::DynCmpNe:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpNe;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpNe;
                }
                break;
            default:
                break;
        }
        changed |= in.op != old;
    }
    return changed;
}

// After redundant-pair folding, the only Not left feeding a Branch is `if (!x) ...`.
// Fold it into the terminator by swapping true/false targets.
bool fold_branch_not(Func &f) {
    // count uses of every ValueId across operands of all live insts.
    // We only fold when the Not in question has exactly one use,
    // otherwise it may also feed a Phi / StoreSlot / math op that needs the negated value.
    std::unordered_map<ValueId, int> uses;
    auto bump = [&](ValueId v) {
        if (v != InvalidValue) {
            uses[v]++;
        }
    };
    for (const Block &b : f.blocks) {
        for (ValueId p : b.phis) {
            for (ValueId op : f.inst(p).operands) {
                bump(op);
            }
        }
        for (ValueId i : b.insts) {
            for (ValueId op : f.inst(i).operands) {
                bump(op);
            }
        }
        if (b.terminator != InvalidValue) {
            for (ValueId op : f.inst(b.terminator).operands) {
                bump(op);
            }
        }
    }
    bool changed = false;
    for (Block &b : f.blocks) {
        if (b.terminator == InvalidValue || b.insts.empty()) {
            continue;
        }
        Inst &term = f.inst(b.terminator);
        if (term.op != Op::Branch || term.operands.empty()) {
            continue;
        }
        ValueId last_id = b.insts.back();
        if (term.operands[0] != last_id) {
            continue;
        }
        Inst &last = f.inst(last_id);
        if (last.op != Op::Not || last.operands.empty()) {
            continue;
        }
        // check that the Not feeds exactly one operand slot (the Branch condition we matched above).
        auto it = uses.find(last_id);
        if (it == uses.end() || it->second != 1) {
            continue;
        }
        ValueId x = last.operands[0];
        // drop the Not from the block body and rewrite the Branch.
        b.insts.pop_back();
        term.operands[0] = x;
        std::swap(term.target0, term.target1);
        // block successor list mirrors target0/target1 ordering.
        if (b.succs.size() >= 2) {
            std::swap(b.succs[0], b.succs[1]);
        }
        changed = true;
    }
    return changed;
}

bool fold_redundant_not(Func &f) {
    // build remap: pairs of ValueIds we drop -> their replacement (X)
    std::unordered_map<ValueId, ValueId> remap;
    for (Block &b : f.blocks) {
        std::vector<ValueId> out_body;
        out_body.reserve(b.insts.size());
        for (size_t i = 0; i < b.insts.size(); i++) {
            ValueId v = b.insts[i];
            // try to recognize [X, Not_a, Not_b] starting from `out_body.back()`
            if (i + 1 < b.insts.size() && !out_body.empty()) {
                const Inst &a = f.inst(v);
                const Inst &c = f.inst(b.insts[i + 1]);
                ValueId x = out_body.back();
                if (a.op == Op::Not && c.op == Op::Not && !a.operands.empty() && a.operands[0] == x && !c.operands.empty() &&
                    c.operands[0] == v && f.inst(x).type == Ty::Bool) {
                    // drop nots, redirect any user of either to X.
                    remap[v] = x;
                    remap[b.insts[i + 1]] = x;
                    i++; // skip Not_b too
                    continue;
                }
            }
            out_body.push_back(v);
        }
        b.insts = std::move(out_body);
    }
    if (remap.empty()) {
        return false;
    }
    auto rewrite = [&](ValueId &op) {
        // walk chains (in case a later pair's X was remapped).
        while (true) {
            auto it = remap.find(op);
            if (it == remap.end()) {
                break;
            }
            op = it->second;
        }
    };
    for (Inst &in : f.insts) {
        for (ValueId &op : in.operands) {
            if (op != InvalidValue) {
                rewrite(op);
            }
        }
    }
    return true;
}

// Rewrite DynAdd to StrConcat whenever either operand is statically guaranteed to be a string.
bool specialize_string_add(Func &f) {
    auto is_known_string = [&](ValueId v) -> bool {
        for (int depth = 0; depth < 8 && v != InvalidValue && static_cast<size_t>(v) < f.insts.size(); ++depth) {
            const Inst &in = f.inst(v);
            if (in.op == Op::Dup && in.operands.size() == 1) {
                v = in.operands[0];
                continue;
            }
            if (in.op == Op::StrConcat || in.op == Op::FormatValue) {
                return true;
            }
            if (in.op == Op::LoadConst && f.meta && in.imm_u32 < f.meta->constants.size()) {
                return f.meta->constants[in.imm_u32].type == nari::bytecode::Constant::Type::STRING;
            }
            return false;
        }
        return false;
    };

    bool changed = false;
    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            Inst &in = f.inst(v);
            if (in.op == Op::DynAdd && in.operands.size() == 2 && (is_known_string(in.operands[0]) || is_known_string(in.operands[1]))) {
                in.op = Op::StrConcat;
                in.imm_u32 = 0;
                in.type = Ty::Unknown;
                changed = true;
            }
        }
    }
    return changed;
}

static std::unordered_map<ValueId, int> count_value_uses(const Func &f) {
    std::unordered_map<ValueId, int> uses;
    auto bump = [&](ValueId v) {
        if (v != InvalidValue) {
            uses[v]++;
        }
    };
    for (const Block &b : f.blocks) {
        for (ValueId p : b.phis) {
            for (ValueId op : f.inst(p).operands) {
                bump(op);
            }
        }
        for (ValueId i : b.insts) {
            for (ValueId op : f.inst(i).operands) {
                bump(op);
            }
        }
        if (b.terminator != InvalidValue) {
            for (ValueId op : f.inst(b.terminator).operands) {
                bump(op);
            }
        }
    }
    return uses;
}

// Mark StrConcat instructions whose left operand is a freshly-allocated, single-use temporary
// so codegen can append into the left's existing StringObj buffer, instead of copying the prefix and allocating
bool mark_inplace_concat(Func &f) {
    // global use-count over every operand slot of every live inst (same as fold_branch_not).
    // A producer used exactly once is uniquely referenced.
    std::unordered_map<ValueId, int> uses = count_value_uses(f);
    bool changed = false;
    for (Inst &in : f.insts) {
        if (in.op != Op::StrConcat || in.operands.empty()) {
            continue;
        }
        ValueId lhs = in.operands[0];
        if (lhs == InvalidValue) {
            continue;
        }
        // lhs must be a StrConcat result (=> fresh mutable StringObj) used only here.
        if (f.inst(lhs).op != Op::StrConcat) {
            continue;
        }
        auto it = uses.find(lhs);
        if (it == uses.end() || it->second != 1) {
            continue;
        }
        in.imm_u32 = 1;
        if (f.inst(lhs).imm_u32 == 0) {
            f.inst(lhs).imm_u32 = 2; // chain head: pre-reserve buffer for downstream appends
        }
        changed = true;
    }
    return changed;
}

bool fuse_concat_chains(Func &f) {
    constexpr size_t kMaxParts = 16;
    std::unordered_map<ValueId, int> uses = count_value_uses(f);

    auto is_pure_between = [](Op op) -> bool {
        switch (op) {
            case Op::IConst:
            case Op::FConst:
            case Op::BConst:
            case Op::NConst:
            case Op::LoadConst:
            case Op::LoadSlot:
            case Op::LoadGlobal:
            case Op::LoadProperty:
            case Op::LoadIndex:
            case Op::IAdd:
            case Op::ISub:
            case Op::IMul:
            case Op::IMod:
            case Op::INeg:
            case Op::IAnd:
            case Op::IOr:
            case Op::IXor:
            case Op::INot:
            case Op::IShl:
            case Op::IShr:
            case Op::FAdd:
            case Op::FSub:
            case Op::FMul:
            case Op::FDiv:
            case Op::DynAdd:
            case Op::DynSub:
            case Op::DynMul:
            case Op::DynMod:
            case Op::DynDiv:
            case Op::Dup:
            case Op::FormatValue:
            case Op::StrConcat:
                return true;
            default:
                return false;
        }
    };

    bool any_changed = false;
    for (Block &b : f.blocks) {
        if (b.insts.size() < 2) {
            continue;
        }
        std::unordered_map<ValueId, size_t> pos_in_block;
        pos_in_block.reserve(b.insts.size());
        for (size_t i = 0; i < b.insts.size(); ++i) {
            pos_in_block[b.insts[i]] = i;
        }

        // Identify maximal chains ending at a StrConcat that is not itself consumed
        // as the single-use LHS of another in-block StrConcat.
        std::unordered_set<ValueId> is_chained_lhs;
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StrConcat && in.operands.size() == 2) {
                ValueId lhs = in.operands[0];
                auto pit = pos_in_block.find(lhs);
                auto uit = uses.find(lhs);
                if (pit != pos_in_block.end() && f.inst(lhs).op == Op::StrConcat && uit != uses.end() && uit->second == 1) {
                    is_chained_lhs.insert(lhs);
                }
            }
        }
        if (is_chained_lhs.empty()) {
            continue;
        }

        std::unordered_set<ValueId> dropped;
        bool block_changed = false;
        for (ValueId tail : b.insts) {
            const Inst &tail_in = f.inst(tail);
            if (tail_in.op != Op::StrConcat || tail_in.operands.size() != 2 || is_chained_lhs.count(tail)) {
                continue;
            }
            // Walk backwards through single-use in-block StrConcat LHS links.
            std::vector<ValueId> chain; // ordered tail -> head
            chain.push_back(tail);
            while (chain.size() + 1 < kMaxParts) {
                ValueId cur = chain.back();
                ValueId lhs = f.inst(cur).operands[0];
                auto pit = pos_in_block.find(lhs);
                auto uit = uses.find(lhs);
                if (pit == pos_in_block.end() || f.inst(lhs).op != Op::StrConcat || f.inst(lhs).operands.size() != 2 || uit == uses.end() ||
                    uit->second != 1) {
                    break;
                }
                const size_t lhs_pos = pit->second;
                const size_t cur_pos = pos_in_block[cur];
                bool ok = true;
                for (size_t k = lhs_pos + 1; k < cur_pos; ++k) {
                    if (!is_pure_between(f.inst(b.insts[k]).op)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
                chain.push_back(lhs);
            }
            if (chain.size() < 2) {
                continue;
            }
            // Build flat operand list: head.lhs, head.rhs, ..., tail.rhs
            std::vector<ValueId> flat_ops;
            flat_ops.reserve(chain.size() + 1);
            ValueId head = chain.back();
            flat_ops.push_back(f.inst(head).operands[0]);
            for (size_t i = chain.size(); i-- > 0;) {
                flat_ops.push_back(f.inst(chain[i]).operands[1]);
                if (i > 0) {
                    dropped.insert(chain[i]);
                }
            }
            Inst &t = f.inst(tail);
            t.op = Op::StrConcatN;
            t.imm_u32 = static_cast<uint32_t>(flat_ops.size());
            t.operands = std::move(flat_ops);
            block_changed = true;
        }
        if (block_changed) {
            std::vector<ValueId> body;
            body.reserve(b.insts.size() - dropped.size());
            for (ValueId v : b.insts) {
                if (!dropped.count(v)) {
                    body.push_back(v);
                }
            }
            b.insts = std::move(body);
            any_changed = true;
        }
    }
    return any_changed;
}

bool fuse_substr_to_number(Func &f, uint32_t substr_name_idx, uint32_t to_number_name_idx) {
    if (substr_name_idx == UINT32_MAX || to_number_name_idx == UINT32_MAX) {
        return false;
    }
    std::unordered_map<ValueId, int> uses = count_value_uses(f);
    bool changed = false;
    for (Block &b : f.blocks) {
        if (b.insts.size() < 3) {
            continue;
        }
        std::unordered_set<ValueId> drop;
        bool block_changed = false;
        for (size_t i = 0; i < b.insts.size(); ++i) {
            ValueId call_id = b.insts[i];
            const Inst &call = f.inst(call_id);
            if (call.op != Op::Call || call.imm_u32 != 1 || call.operands.size() != 2) {
                continue;
            }
            ValueId callee_id = call.operands[0];
            ValueId arg_id = call.operands[1];
            if (callee_id == InvalidValue || arg_id == InvalidValue) {
                continue;
            }
            const Inst &callee = f.inst(callee_id);
            const Inst &arg = f.inst(arg_id);
            if (callee.op != Op::LoadGlobal || callee.imm_u32 != to_number_name_idx) {
                continue;
            }
            if (arg.op != Op::CallMethod || arg.imm_u32 != substr_name_idx || arg.imm_int != 1 || arg.operands.size() != 2) {
                continue;
            }
            if (uses[callee_id] != 1 || uses[arg_id] != 1) {
                continue;
            }
            // Verify callee_id and arg_id are in this block and arg_id is immediately
            // before call_id (so stack layout stays identical when we drop callee_id & arg_id).
            if (i < 1 || b.insts[i - 1] != arg_id) {
                continue;
            }
            bool callee_in_block = false;
            for (size_t j = 0; j < i - 1; ++j) {
                if (b.insts[j] == callee_id) {
                    callee_in_block = true;
                    break;
                }
            }
            if (!callee_in_block) {
                continue;
            }
            drop.insert(callee_id);
            drop.insert(arg_id);
            Inst &fused = f.inst(call_id);
            fused.op = Op::SubstrToNumber;
            fused.imm_u32 = 0;
            fused.imm_int = 0;
            fused.operands = arg.operands;
            block_changed = true;
        }
        if (block_changed) {
            std::vector<ValueId> body;
            body.reserve(b.insts.size() - drop.size());
            for (ValueId v : b.insts) {
                if (!drop.count(v)) {
                    body.push_back(v);
                }
            }
            b.insts = std::move(body);
            changed = true;
        }
    }
    return changed;
}

// prove a builtin global (e.g. "to_string") is unshadowable in this chunk
uint32_t analyze_frozen_builtin(const nari::bytecode::Chunk &chunk, const char *name) {
    using namespace nari::bytecode;
    uint32_t name_idx = UINT32_MAX;
    for (uint32_t i = 0; i < chunk.strings.size(); i++) {
        if (chunk.strings[i] == name) {
            name_idx = i;
            break;
        }
    }
    if (name_idx == UINT32_MAX) {
        return UINT32_MAX;
    }
    for (const FunctionMeta &fn : chunk.functions) {
        if (fn.name == name) {
            return UINT32_MAX;
        }
    }
    auto u16_at = [&](const ByteArray &code, size_t pc) -> uint16_t {
        return uint16_t((uint16_t(code[pc]) << 8) | uint16_t(code[pc + 1]));
    };
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        size_t pc = 0;
        while (pc < code.size()) {
            OpCode op = OpCode(code[pc]);
            size_t instruction_size = decoded_instruction_size(code, pc);
            if (instruction_size == 0) {
                return UINT32_MAX;
            }
            if (op == OpCode::OP_STORE_GLOBAL) {
                if (pc + 3 > code.size()) {
                    return UINT32_MAX;
                }
                if (u16_at(code, pc + 1) == name_idx) {
                    return UINT32_MAX;
                }
            }
            pc += instruction_size;
        }
    }
    return name_idx;
}

// Elide a temporary StringObj from to_string(x) consumed only by string interpolation.
bool fuse_tostring_concat(Func &f, uint32_t tostring_name_idx) {
    if (tostring_name_idx == UINT32_MAX) {
        return false;
    }
    // Global single-use count over every operand slot.
    // A call result used exactly once is uniquely referenced, so eliding it is invisible to the rest of the function.
    std::unordered_map<ValueId, int> uses = count_value_uses(f);

    // A Call qualifies if: argc==1, callee (operand[0]) is a LoadGlobal of the
    // frozen "to_string" name used only by this call, and the call's result is used exactly once.
    auto is_fusable_call = [&](const Inst &call) -> bool {
        if (call.op != Op::Call || call.imm_u32 != 1 || call.operands.size() != 2) {
            return false;
        }
        ValueId callee = call.operands[0];
        if (callee == InvalidValue) {
            return false;
        }
        const Inst &cf = f.inst(callee);
        if (cf.op != Op::LoadGlobal || cf.imm_u32 != tostring_name_idx) {
            return false;
        }
        auto cu = uses.find(callee);
        if (cu == uses.end() || cu->second != 1) {
            return false; // shared callee: cannot drop its push safely
        }
        auto it = uses.find(call.result);
        return it != uses.end() && it->second == 1;
    };

    bool changed = false;
    for (Block &b : f.blocks) {
        // find fusable triples in this block.
        std::unordered_set<ValueId> fuse_call;         // committed call result ids to drop
        std::unordered_map<ValueId, ValueId> pend_arg; // pending callResult -> arg
        std::unordered_set<ValueId> drop_callee;       // callee LoadGlobal ids to drop
        std::unordered_map<ValueId, ValueId> retarget; // strConcat id -> new rhs (=arg)

        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            // A StrConcat consuming a pending fusable call's result commits it.
            if (in.op == Op::StrConcat && in.operands.size() == 2) {
                ValueId rhs = in.operands[1];
                auto pit = pend_arg.find(rhs);
                if (pit != pend_arg.end()) {
                    fuse_call.insert(rhs);                       // commit: drop the call
                    drop_callee.insert(f.inst(rhs).operands[0]); // drop its callee
                    retarget[v] = pit->second;                   // StrConcat RHS -> arg
                    pend_arg.erase(pit);
                    continue;
                }
            }
            if (is_fusable_call(in)) {
                pend_arg[in.result] = in.operands[1];
            }
        }
        // Any call left in pend_arg had no in-block StrConcat consumer,
        // leave it untouched, since fusing would unbalance the stack.
        if (fuse_call.empty()) {
            continue; // nothing committed in this block
        }

        // rebuild the instruction stream.
        // Skip committed calls and their sole-use callee LoadGlobals, retarget consumer StrConcats
        std::vector<ValueId> body;
        body.reserve(b.insts.size());
        for (ValueId v : b.insts) {
            if (fuse_call.count(v)) {
                continue; // drop the to_string Call
            }
            if (drop_callee.count(v)) {
                continue; // drop its callee LoadGlobal push
            }
            auto rit = retarget.find(v);
            if (rit != retarget.end()) {
                f.inst(v).operands[1] = rit->second;
            }
            body.push_back(v);
        }
        b.insts = std::move(body);
        changed = true;
    }
    return changed;
}

} // namespace ir
} // namespace jit
} // namespace nari
#endif // !DISABLE_JIT
