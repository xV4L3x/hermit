// Decompiler: structureCFG(), the control flow of a function as if / loops /
// switch / try.

#include "decompiler/decompiler.h"
#include "decompiler/expression.h"
#include "decompiler/local_facts.h"
#include "analysis/dataflow.h"
#include "format/opcode_categories.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace hbc {

namespace {

constexpr uint32_t NO_BLOCK = std::numeric_limits<uint32_t>::max();

// Nearest preceding source location of an address (same strategy as
// cli/display.py's build_src_lookup/lookup_src_line).
struct SrcLookup {
    std::vector<uint32_t> addrs;
    std::vector<SourceLocation> locs;  // parallel to addrs, sorted by address

    explicit SrcLookup(const std::vector<SourceLocation>& sl) {
        addrs.reserve(sl.size());
        locs.reserve(sl.size());
        for (const auto& s : sl) {
            addrs.push_back(s.address);
            locs.push_back(s);
        }
    }

    const SourceLocation* lookup(uint32_t addr) const {
        if (addrs.empty()) return nullptr;
        auto it = std::upper_bound(addrs.begin(), addrs.end(), addr);
        if (it == addrs.begin()) return nullptr;
        return &locs[static_cast<size_t>((it - addrs.begin()) - 1)];
    }
};

std::string indentStr(int level) {
    return std::string(static_cast<size_t>(level) * 2, ' ');
}

// JS boolean expression for the last instruction of a conditional block.
// Invariant: true exactly when the CondTaken edge is followed, so callers can
// always write `if (cond) { <CondTaken> } else { <CondFallThru> }` whatever
// the jump mnemonic.
std::string conditionText(const Instruction& instr, const DecompileContext& ctx) {
    const auto& op = instr.operands;
    const std::string& mn = instr.mnemonic;
    auto reg = [&](size_t i) { return regName(ctx, op[i].u32); };

    if (op.size() < 2) return "/* " + mn + " */true";

    if (mn.rfind("JmpTrue", 0) == 0)      return reg(1);
    if (mn.rfind("JmpFalse", 0) == 0)     return "!(" + reg(1) + ")";
    if (mn.rfind("JmpUndefined", 0) == 0) return reg(1) + " === undefined";

    if (op.size() < 3) return "/* " + mn + " */true";

    if (mn.rfind("JmpBuiltinIs", 0) == 0)
        return reg(2) + (mn.rfind("JmpBuiltinIsNot", 0) == 0 ? " !== " : " === ") + builtinRef(ctx, op[1].u32);

    if (mn == "JmpTypeOfIs") return typeOfIsText(reg(1), op[2].u32);

    // The "Long" variants (Addr32 target) have the same semantics.
    std::string base = mn;
    if (base.size() > 4 && base.compare(base.size() - 4, 4, "Long") == 0)
        base = base.substr(0, base.size() - 4);

    // {symbol, negated}: "Not<cmp>" mnemonics negate the base comparison.
    static const std::unordered_map<std::string, std::pair<std::string, bool>> J_CMP = {
        {"JLess", {"<", false}},          {"JLessN", {"<", false}},
        {"JNotLess", {"<", true}},        {"JNotLessN", {"<", true}},
        {"JLessEqual", {"<=", false}},    {"JLessEqualN", {"<=", false}},
        {"JNotLessEqual", {"<=", true}},  {"JNotLessEqualN", {"<=", true}},
        {"JGreater", {">", false}},       {"JGreaterN", {">", false}},
        {"JNotGreater", {">", true}},     {"JNotGreaterN", {">", true}},
        {"JGreaterEqual", {">=", false}}, {"JGreaterEqualN", {">=", false}},
        {"JNotGreaterEqual", {">=", true}}, {"JNotGreaterEqualN", {">=", true}},
        {"JEqual", {"==", false}},        {"JNotEqual", {"==", true}},
        {"JStrictEqual", {"===", false}}, {"JStrictNotEqual", {"===", true}},
    };
    auto it = J_CMP.find(base);
    if (it != J_CMP.end()) {
        std::string cmp = reg(1) + " " + it->second.first + " " + reg(2);
        return it->second.second ? ("!(" + cmp + ")") : cmp;
    }
    return "/* " + mn + " */true";
}

// Logical negation of a condition string, unwrapping a single `!(...)` layer so
// repeated negation doesn't pile up parentheses.
std::string negateCond(const std::string& c) {
    if (c.size() > 3 && c.compare(0, 2, "!(") == 0 && c.back() == ')')
        return c.substr(2, c.size() - 3);
    return "!(" + c + ")";
}

uint32_t findBlockAtOffset(const CFGData& cfg, uint32_t offset) {
    for (const auto& bb : cfg.blocks)
        if (bb.startOffset == offset) return bb.id;
    return NO_BLOCK;
}

constexpr uint32_t FUNCTION_END = NO_BLOCK - 1;  // "control falls off the end of the function"

// Rebuilds structured JS from the CFG using its dominator tree (N. Ramsey,
// "Beyond Relooper", ICFP 2022). The rules that keep the output faithful:
//   - A block with one forward predecessor is emitted inline, where it is
//     reached. A block with several (a merge) is emitted right after the
//     construct of its immediate dominator.
//   - Loops and try ranges are regions. A block outside a region whose dominator
//     is inside it is emitted after the region, never nested in it.
//   - Every jump becomes "fall off the end", break / continue (labeled when it
//     crosses an inner construct), or the inline target. A jump that fits none of
//     these fails the whole reconstruction: the function is then dumped raw,
//     never emitted with a silently missing branch.
class Structurer {
public:
    Structurer(const CFGData& cfg, const std::vector<ExceptionHandlerInfo>& handlers,
               const DecompileContext& ctx, const SrcLookup& src, BodyKind kind,
               std::set<uint32_t>& notForOf, bool& resumedWithFlag)
        : cfg_(cfg), ctx_(ctx), src_(src), isGenerator_(kind.generator), notForOf_(notForOf), kind_(kind),
          resumedWithFlag_(resumedWithFlag) {
        build(handlers);
    }

    // nullopt: try again. A loop written as for-of got in the way, and is in
    // `notForOf` now, so that the next attempt spells it out; or .return() needs
    // code of its own, and `resumedWithFlag` is set.
    std::optional<std::string> run() {
        if (flagMissing_) { resumedWithFlag_ = true; return std::nullopt; }
        std::string out = attempts();
        if (!gaveUp_ || forOf_.empty()) return out;
        if (badForOf_ != NO_BLOCK) notForOf_.insert(nodes_[badForOf_].start);
        else for (const auto& kv : forOf_) notForOf_.insert(nodes_[kv.first].start);
        return std::nullopt;
    }

private:
    std::string attempts() {
        if (!ok_) return rawDump();
        for (int attempt = 0;; attempt++) {
            if (attempt == 64) chaining_ = false;  // give up on `case` fall-through
            emitted_.assign(nodes_.size(), 0);
            emitCount_ = 0;
            scopes_.clear();
            labels_ = 0;
            depth_ = 0;
            failed_ = restart_ = false;
            std::string out;
            emitNode(entry_, FUNCTION_END, 1, out);
            if (failed_) return rawDump();
            if (restart_) continue;
            // Unreachable code: still shown, so no instruction is silently lost.
            // A function that just ends must not run into it.
            const size_t end = out.size();
            const bool falls = !endsForGood(out);
            for (uint32_t i = 0; i < nodes_.size(); i++)
                if (!emitted_[i] && !nodes_[i].suppressed && !nodes_[i].ins.empty()) {
                    if (rpo_[i] != NO_BLOCK) return rawDump();  // reachable but lost
                    out += indentStr(1) + "// unreachable code: B" +
                           std::to_string(nodes_[i].blockId) + "\n" + statements(nodes_[i], 1, 0);
                }
            if (falls && out.size() > end) out.insert(end, indentStr(1) + "return;\n");
            return out;
        }
    }

    // Whether the last statement of the body is a `return` or a `throw`.
    static bool endsForGood(const std::string& body) {
        if (body.empty()) return false;
        const size_t line = body.size() < 2 ? 0 : body.rfind('\n', body.size() - 2) + 1;
        return body.compare(line, 9, indentStr(1) + "return ") == 0 || body.compare(line, 8, indentStr(1) + "throw ") == 0;
    }

    enum class Term : uint8_t { Exit, Jump, Cond, Switch, Yield };
    enum class Place : uint8_t { Inline, Merge, After, Catch };

    // A basic block, or a piece of one: blocks are split at try range bounds.
    struct Node {
        uint32_t blockId = 0, start = 0, end = 0;
        std::vector<const Instruction*> ins;
        Term term = Term::Exit;
        std::vector<uint32_t> succ;      // Cond: {taken, fall-through}; Switch: {default, cases...}
        std::vector<uint32_t> catches;   // handlers covering this node
        std::vector<uint32_t> preds;     // reachable predecessors, exception edges included
        std::vector<uint32_t> fwdPreds;  // distinct, without exception and back edges
        bool suppressed = false;         // generator completion scaffolding
    };

    struct Region {
        bool isTry = false;
        uint32_t entry = NO_BLOCK;
        uint32_t catchId = NO_BLOCK;
        uint32_t order = 0;              // position in the handler table (inner first)
        int parent = -1;
        std::vector<bool> in;
        std::vector<uint32_t> after;     // blocks emitted right after the region
        size_t count() const { return static_cast<size_t>(std::count(in.begin(), in.end(), true)); }
    };

    struct Scope {
        enum Kind : uint8_t { Loop, Switch, Block, CaseFall } kind = Block;
        uint32_t brk = NO_BLOCK, cont = NO_BLOCK;
        int bodyIndent = -1;             // Loop: indentation of its body
        bool allowTail = false;          // Loop: a condition at the latch may close a do-while
        bool contUsed = false;
        std::string label, tailCond;
    };

    // ---- CFG preparation ----------------------------------------------------

    void build(const std::vector<ExceptionHandlerInfo>& handlers) {
        std::vector<uint32_t> cuts;
        for (const auto& h : handlers) { cuts.push_back(h.start); cuts.push_back(h.end); }
        std::sort(cuts.begin(), cuts.end());

        std::vector<uint32_t> first(cfg_.blocks.size()), lastOf(cfg_.blocks.size());
        for (const auto& bb : cfg_.blocks) {
            first[bb.id] = static_cast<uint32_t>(nodes_.size());
            Node n;
            n.blockId = bb.id;
            n.start = bb.startOffset;
            auto cut = std::upper_bound(cuts.begin(), cuts.end(), bb.startOffset);
            for (const auto& instr : bb.instructions) {
                while (cut != cuts.end() && *cut <= instr.offset) {
                    if (*cut == instr.offset && !n.ins.empty()) {
                        n.end = instr.offset;
                        n.term = Term::Jump;
                        n.succ = {static_cast<uint32_t>(nodes_.size()) + 1};
                        nodes_.push_back(n);
                        n = Node{};
                        n.blockId = bb.id;
                        n.start = instr.offset;
                    }
                    ++cut;
                }
                n.ins.push_back(&instr);
            }
            n.end = bb.endOffset;
            lastOf[bb.id] = static_cast<uint32_t>(nodes_.size());
            nodes_.push_back(n);
        }
        for (const auto& bb : cfg_.blocks) {
            Node& n = nodes_[lastOf[bb.id]];
            // Edge order is the builder's: {taken, fall-through}, {default, cases...}.
            // Kinds are not used to tell them apart, a loop edge loses its own.
            for (const auto& e : bb.successors)
                if (e.kind != EdgeKind::ExceptionHandler) n.succ.push_back(first[e.targetId]);
            const Instruction* last = n.ins.empty() ? nullptr : n.ins.back();
            if (n.succ.empty()) {
                n.term = Term::Exit;
            } else if (last && isTableSwitch(last->mnemonic) && last->operands.size() >= 5) {
                n.term = Term::Switch;
            } else if (last && last->mnemonic == "Ret") {
                n.term = Term::Yield;
                if (n.succ.size() != 1 || n.ins.size() < 2 ||
                    n.ins[n.ins.size() - 2]->mnemonic.rfind("SaveGenerator", 0) != 0) return;
            } else if (n.succ.size() == 2 && last && isBranchMnemonic(last->mnemonic) &&
                       last->operands.size() >= 2) {
                n.term = Term::Cond;
            } else if (n.succ.size() == 1 &&
                       !(last && isBranchMnemonic(last->mnemonic) && last->operands.size() >= 2)) {
                n.term = Term::Jump;
            } else {
                return;  // dangling or unexpected edge
            }
        }
        entry_ = first[cfg_.entryId];
        if (isGenerator_) dropCompletionGuards();
        if (kind_.async) suppressUnreachable(handlers);
        if (kind_.setupYield) setupYield_ = firstYield();

        // Handlers sharing a target are one try (Hermes splits its range around
        // code that must not be covered, e.g. an inlined `finally`).
        std::vector<uint32_t> catchStart;
        for (const auto& h : handlers) {
            const uint32_t block = findBlockAtOffset(cfg_, h.target);
            if (block == NO_BLOCK) return;
            const uint32_t c = first[block];
            size_t k = static_cast<size_t>(
                std::find(catchStart.begin(), catchStart.end(), c) - catchStart.begin());
            if (k == catchStart.size()) catchStart.push_back(c);
            for (auto& n : nodes_)
                if (n.start < h.end && n.end > h.start &&
                    std::find(n.catches.begin(), n.catches.end(), k) == n.catches.end())
                    n.catches.push_back(static_cast<uint32_t>(k));
        }

        findForIn(catchStart);
        findForOf(catchStart);
        // A for-of closes its iterator on .return(): nothing else does.
        for (const auto& [resume, iterator] : closedOnReturn_)
            if (std::none_of(forOf_.begin(), forOf_.end(), [&, r = resume, it = iterator](const auto& kv) {
                    return kv.second.iterator == it && r < kv.second.body.size() && kv.second.body[r];
                })) flagMissing_ = true;
        if (flagMissing_) return;
        if (!computeDominators(catchStart)) return;
        if (!computeRegions(catchStart)) return;
        ok_ = computePlacement();
    }

    static bool has(const Node& n, const char* mnemonic) {
        return std::any_of(n.ins.begin(), n.ins.end(),
                           [&](const Instruction* i) { return i->mnemonic == mnemonic; });
    }

    // The register tested by the branch that ends `n`, before any copy made in `n`.
    static uint32_t testedRegister(const Node& n) {
        uint32_t r = n.ins.back()->operands.at(1).u32;
        for (size_t k = n.ins.size() - 1; k-- > 0;)
            if (isMov(*n.ins[k]) && n.ins[k]->operands[0].u32 == r) r = n.ins[k]->operands[1].u32;
        return r;
    }

    // Whether the code from `b` on only returns the value in `value`, as a JS
    // yield does by itself on .return(). `closes`: iterators it closes first.
    bool onlyReturns(uint32_t b, uint32_t value, std::vector<uint32_t>& closes) const {
        std::set<uint32_t> holds{value};
        std::map<uint32_t, uint32_t> copies;
        for (size_t steps = 0; steps < nodes_.size(); steps++) {
            const Node& n = nodes_[b];
            for (const Instruction* i : n.ins) {
                const std::string& m = i->mnemonic;
                if (m == "Ret") return holds.count(i->operands.at(0).u32) != 0;
                if (m == "CompleteGenerator" || m == "Jmp" || m == "JmpLong") continue;
                if (m == "IteratorClose" && i->operands.size() >= 2 && !i->operands[1].u32) {
                    const auto it = copies.find(i->operands[0].u32);
                    closes.push_back(it == copies.end() ? i->operands[0].u32 : it->second);
                } else if (isMov(*i)) {
                    const auto from = copies.find(i->operands[1].u32);
                    copies[i->operands[0].u32] = from == copies.end() ? i->operands[1].u32 : from->second;
                    if (holds.count(i->operands[1].u32)) holds.insert(i->operands[0].u32);
                    else holds.erase(i->operands[0].u32);
                } else if (m.rfind("LoadConst", 0) == 0) {
                    holds.erase(i->operands.at(0).u32);
                } else {
                    return false;
                }
            }
            if (n.term != Term::Jump) return false;
            b = n.succ[0];
        }
        return false;
    }

    // After a yield, a branch on the second output of ResumeGenerator leaves when
    // the caller used .return(). If that is all it does, a JS yield does it by
    // itself: drop that edge, and the completion blocks behind it.
    void dropCompletionGuards() {
        std::vector<uint32_t> work;
        for (auto& n : nodes_)
            if (n.term == Term::Cond && (has(n, "ResumeGenerator") || has(n, "YieldStar"))) {
                const bool ifFalse = n.ins.back()->mnemonic.rfind("JmpFalse", 0) == 0;
                if (!ifFalse && n.ins.back()->mnemonic.rfind("JmpTrue", 0) != 0) continue;
                const uint32_t flag = testedRegister(n);
                const auto resume = std::find_if(n.ins.begin(), n.ins.end(), [&](const Instruction* i) {
                    return (i->mnemonic == "ResumeGenerator" || i->mnemonic == "YieldStar") &&
                           i->operands.size() >= 2 && i->operands[1].u32 == flag;
                });
                if (resume == n.ins.end()) continue;
                const size_t done = ifFalse ? 1 : 0;
                // Before the body starts, .return() never gets here.
                if (!has(n, "StartGenerator") || (*resume)->mnemonic == "YieldStar") {
                    if (resumedWithFlag_) continue;
                    // Nobody calls .return() on the generator behind an async function.
                    if (kind_.async) {
                        n.succ = {n.succ[1 - done]};
                        n.term = Term::Jump;
                        continue;
                    }
                    std::vector<uint32_t> closes;
                    if (!onlyReturns(n.succ[done], (*resume)->operands[0].u32, closes)) flagMissing_ = true;
                    for (uint32_t it : closes)
                        closedOnReturn_.push_back({static_cast<uint32_t>(&n - nodes_.data()), it});
                }
                if (has(nodes_[n.succ[done]], "CompleteGenerator")) work.push_back(n.succ[done]);
                n.succ = {n.succ[1 - done]};
                n.term = Term::Jump;
            }
        while (!work.empty()) {
            Node& n = nodes_[work.back()];
            work.pop_back();
            if (n.suppressed) continue;
            n.suppressed = true;
            for (uint32_t s : n.succ)
                if (has(nodes_[s], "CompleteGenerator")) work.push_back(s);
        }
    }

    // What only the dropped edges led to, e.g. a copy of a `finally`.
    void suppressUnreachable(const std::vector<ExceptionHandlerInfo>& handlers) {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{entry_};
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            if (seen[b]) continue;
            seen[b] = true;
            work.insert(work.end(), nodes_[b].succ.begin(), nodes_[b].succ.end());
            for (const auto& h : handlers)
                if (nodes_[b].start < h.end && nodes_[b].end > h.start)
                    for (uint32_t c = 0; c < nodes_.size(); c++)
                        if (nodes_[c].start == h.target) work.push_back(c);
        }
        for (uint32_t b = 0; b < nodes_.size(); b++)
            if (!seen[b]) nodes_[b].suppressed = true;
    }

    uint32_t firstYield() const {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{entry_};
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            if (seen[b]) continue;
            seen[b] = true;
            if (nodes_[b].term == Term::Yield) return b;
            work.insert(work.end(), nodes_[b].succ.begin(), nodes_[b].succ.end());
        }
        return NO_BLOCK;
    }

    // Finds the loops Hermes makes of `for (k in o)`:
    //     list = GetPNameList o; if (list === undefined) goto end;
    //     H: k = GetNextPName list, o; if (k === undefined) goto end; ...; goto H;
    // and drops the first test, which a JS for-in does by itself.
    void findForIn(const std::vector<uint32_t>& catchStart) {
        auto exitsWhenUndefined = [&](const Node& n) {
            return n.term == Term::Cond && n.ins.size() >= 2 && n.succ[0] != n.succ[1] &&
                   n.ins.back()->mnemonic.rfind("JmpUndefined", 0) == 0;
        };
        for (uint32_t p = 0; p < nodes_.size(); p++) {
            Node& pre = nodes_[p];
            if (!exitsWhenUndefined(pre)) continue;
            const Instruction& list = *pre.ins[pre.ins.size() - 2];
            if (list.mnemonic != "GetPNameList" || list.operands.size() < 4) continue;
            const uint32_t end = pre.succ[0], h = pre.succ[1];
            const Node& head = nodes_[h];
            if (h == p || !exitsWhenUndefined(head) || head.succ[0] != end || head.ins.size() != 2) continue;
            const Instruction& next = *head.ins[0];
            if (next.mnemonic != "GetNextPName" || next.operands.size() < 5) continue;
            auto reg = [](const Instruction& i, size_t k) { return i.operands[k].u32; };
            const uint32_t key = reg(next, 0);
            if (reg(*pre.ins.back(), 1) != reg(list, 0) || reg(*head.ins.back(), 1) != key) continue;
            bool same = true;
            for (size_t k = 0; k < 4; k++) same &= reg(next, k + 1) == reg(list, k) && reg(list, k) != key;
            if (!same) continue;

            // The loop must be entered from `pre` only...
            std::vector<bool> outside(nodes_.size(), false);
            std::vector<uint32_t> work{entry_};
            if (entry_ == h) continue;
            outside[entry_] = true;
            while (!work.empty()) {
                const Node& n = nodes_[work.back()];
                work.pop_back();
                auto visit = [&](uint32_t s) {
                    if (s != h && !outside[s]) { outside[s] = true; work.push_back(s); }
                };
                for (uint32_t s : n.succ) visit(s);
                for (uint32_t k : n.catches) visit(catchStart[k]);
            }
            bool loops = false, otherEntry = false;
            std::vector<bool> body(nodes_.size(), false);
            for (uint32_t i = 0; i < nodes_.size(); i++)
                for (uint32_t s : nodes_[i].succ)
                    if (s == h && i != p) {
                        if (outside[i]) otherEntry = true;
                        else if (!body[i]) { loops = true; body[i] = true; work.push_back(i); }
                    }
            if (!loops || otherEntry) continue;
            // ...and its body must leave the iteration state alone.
            body[h] = true;
            for (bool changed = true; changed;) {
                changed = false;
                for (uint32_t i = 0; i < nodes_.size(); i++)
                    if (!body[i] && !outside[i])
                        for (uint32_t s : nodes_[i].succ)
                            if (body[s]) { body[i] = changed = true; break; }
            }
            bool intact = true;
            for (uint32_t i = 0; i < nodes_.size(); i++)
                if (body[i] && i != h)
                    for (const Instruction* in : nodes_[i].ins)
                        for (uint32_t r : writtenRegisters(*in))
                            for (size_t k = 0; k < 4; k++) intact &= r != reg(list, k);
            // GetNextPName leaves `undefined` in the key, a for-in the last key.
            if (!intact || readsFirst(end, key, catchStart)) continue;

            forInLists_.insert(&list);
            forIn_.insert(h);
            pre.ins.pop_back();
            pre.succ = {h};
            pre.term = Term::Jump;
        }
    }

    // A `for (v of source)` found in the graph.
    struct ForOf {
        std::string text;        // "v of source"
        std::vector<bool> body;  // nodes that run before the iterator is closed
        uint32_t iterator = 0;   // register it is in during the loop
    };

    // No effect and no exception: may run before or after the iterator is touched.
    static bool isPure(const Instruction& i) {
        const std::string& m = i.mnemonic;
        return m.rfind("Mov", 0) == 0 || m.rfind("LoadConst", 0) == 0 || m.rfind("LoadParam", 0) == 0 ||
               m == "NewArray" || m == "NewObject" || m == "CreateEnvironment" || m == "GetEnvironment" ||
               m == "GetParentEnvironment" || m == "GetGlobalObject" || m == "Ret" || m == "CompleteGenerator" ||
               m == "Jmp" || m == "JmpLong";
    }

    bool isPure(const Node& n) const {
        return std::all_of(n.ins.begin(), n.ins.end(),
                           [&](const Instruction* i) { return isPure(*i) || dropped_.count(i); });
    }

    // Can't throw, so it does not matter that no handler covers it.
    static bool isSafe(const Instruction& i) {
        static const std::unordered_set<std::string> SAFE = {
            "StrictEq", "StrictNeq", "Not", "TypeOf", "CreateClosure", "Catch", "SaveGenerator",
            "SaveGeneratorLong"};
        const std::string& m = i.mnemonic;
        return isPure(i) || SAFE.count(m) || m.rfind("JStrict", 0) == 0 || m.rfind("JmpTrue", 0) == 0 ||
               m.rfind("JmpFalse", 0) == 0 || m.rfind("JmpUndefined", 0) == 0 ||
               m.rfind("LoadFromEnvironment", 0) == 0 || m.rfind("StoreToEnvironment", 0) == 0 ||
               m.rfind("StoreNPToEnvironment", 0) == 0;
    }

    static bool isMov(const Instruction& i) { return i.mnemonic.rfind("Mov", 0) == 0 && i.operands.size() == 2; }

    // True if `r` is undefined whenever control enters `at`.
    bool isUndefinedAt(uint32_t at, uint32_t r, const std::vector<uint32_t>& catchStart) const {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{at};
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            if (b == entry_) return false;
            for (uint32_t p = 0; p < nodes_.size(); p++) {
                const Node& n = nodes_[p];
                if (seen[p]) continue;
                const bool throws = std::any_of(n.catches.begin(), n.catches.end(),
                                                [&](uint32_t k) { return catchStart[k] == b; });
                if (!throws && std::find(n.succ.begin(), n.succ.end(), b) == n.succ.end()) continue;
                bool any = false, last = true, all = true;  // the writes of `r` in n
                for (const Instruction* i : n.ins) {
                    const auto w = writtenRegisters(*i);
                    if (std::find(w.begin(), w.end(), r) == w.end()) continue;
                    any = true;
                    last = i->mnemonic == "LoadConstUndefined";
                    all &= last;
                }
                if (throws ? !all : !last) return false;
                seen[p] = true;
                if (!any || throws) work.push_back(p);
            }
        }
        return true;
    }

    // Finds the loops Hermes makes of `for (v of source)`:
    //     it = IteratorBegin source; ...
    //     H: v = IteratorNext it, source; if (it === undefined) goto end; body; goto H;
    // where every way out of the body closes the iterator first, and a handler
    // over the body does it for exceptions: `catch (e) { IteratorClose it; throw e; }`.
    // A JS for-of does all of that by itself, so those parts are dropped.
    void findForOf(const std::vector<uint32_t>& catchStart) {
        for (uint32_t h = 0; h < nodes_.size(); h++)
            if (has(nodes_[h], "IteratorNext") && !notForOf_.count(nodes_[h].start))
                tryForOf(h, catchStart);
    }

    void tryForOf(uint32_t h, const std::vector<uint32_t>& catchStart) {
        auto reg = [](const Instruction& i, size_t k) { return i.operands[k].u32; };
        const Node head = nodes_[h];  // a copy: nodes_ grows below
        if (h == entry_ || head.term != Term::Cond || head.succ[0] == head.succ[1]) return;

        // ---- The header: next, then the test ----
        std::map<uint32_t, uint32_t> copyOf;
        std::set<uint32_t> undef, tests, written;
        auto root = [&](uint32_t r) { auto it = copyOf.find(r); return it == copyOf.end() ? r : it->second; };
        const Instruction* next = nullptr;
        uint32_t source = 0;
        auto isDoneTest = [&](uint32_t a, uint32_t b) {
            return next && root(a) == reg(*next, 1) && (undef.count(b) || isUndefinedAt(h, b, catchStart));
        };
        for (size_t k = 0; k + 1 < head.ins.size(); k++) {
            const Instruction& i = *head.ins[k];
            if (isMov(i)) {
                copyOf[reg(i, 0)] = root(reg(i, 1));
                undef.erase(reg(i, 0));
            } else if (i.mnemonic == "LoadConstUndefined") {
                undef.insert(reg(i, 0));
                copyOf.erase(reg(i, 0));
            } else if (i.mnemonic == "IteratorNext" && !next && i.operands.size() >= 3) {
                next = &i;
                source = root(reg(i, 2));
                copyOf.erase(reg(i, 0));
                written.erase(reg(i, 0));  // v98+ passes the source in it
                continue;                  // the value and the iterator are handled apart
            } else if (i.mnemonic == "StrictEq" && isDoneTest(reg(i, 1), reg(i, 2))) {
                tests.insert(reg(i, 0));
            } else {
                return;
            }
            written.insert(reg(i, 0));
        }
        if (!next) return;
        const Instruction& test = *head.ins.back();
        const bool tested =
            (test.mnemonic.rfind("JmpTrue", 0) == 0 && tests.count(reg(test, 1))) ||
            (test.mnemonic.rfind("JmpUndefined", 0) == 0 && root(reg(test, 1)) == reg(*next, 1)) ||
            ((test.mnemonic == "JStrictEqual" || test.mnemonic == "JStrictEqualLong") &&
             isDoneTest(reg(test, 1), reg(test, 2)));
        if (!tested) return;
        const uint32_t value = reg(*next, 0), iter = reg(*next, 1), end = head.succ[0], start = head.succ[1];
        if (value == iter || written.count(iter) || written.count(value) || start == h || end == h) return;

        // ---- The handler that closes the iterator ----
        auto closes = [&](const Instruction& i, const std::map<uint32_t, uint32_t>& copies, uint32_t ignore) {
            if (i.mnemonic != "IteratorClose" || reg(i, 1) != ignore) return false;
            auto it = copies.find(reg(i, 0));
            return (it == copies.end() ? reg(i, 0) : it->second) == iter;
        };
        uint32_t closer = NO_BLOCK;
        std::vector<uint32_t> closerNodes;
        for (uint32_t k = 0; k < catchStart.size() && closer == NO_BLOCK; k++) {
            std::vector<uint32_t> chain;
            std::map<uint32_t, uint32_t> copies;
            int stage = 0;
            std::set<uint32_t> error;  // the registers that hold it
            for (uint32_t b = catchStart[k]; chain.size() < 4; b = nodes_[b].succ[0]) {
                chain.push_back(b);
                for (const Instruction* i : nodes_[b].ins) {
                    if (stage == 0 && i->mnemonic == "Catch") { error = {reg(*i, 0)}; stage = 1; }
                    else if (stage == 1 && isMov(*i)) {
                        auto it = copies.find(reg(*i, 1));
                        copies[reg(*i, 0)] = it == copies.end() ? reg(*i, 1) : it->second;
                        if (error.count(reg(*i, 1))) error.insert(reg(*i, 0));
                        else error.erase(reg(*i, 0));
                    }
                    else if (stage == 1 && closes(*i, copies, 1)) stage = 2;
                    else if (stage == 2 && i->mnemonic == "Throw" && error.count(reg(*i, 0))) stage = 3;
                    else stage = 9;
                }
                if (nodes_[b].term != Term::Jump) break;
            }
            if (stage == 3) { closer = k; closerNodes = chain; }
        }
        auto covered = [&](const Node& n) {
            return std::find(n.catches.begin(), n.catches.end(), closer) != n.catches.end();
        };
        if (covered(head)) return;

        // ---- The body: up to where the iterator is closed ----
        std::vector<bool> body(nodes_.size(), false);
        std::map<uint32_t, size_t> closeAt;  // node that closes -> position of the instruction
        std::vector<uint32_t> work{start};
        body[start] = true;
        bool loops = false;
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            const Node& n = nodes_[b];
            if (b == end || b == entry_) return;
            std::map<uint32_t, uint32_t> copies;
            bool closed = false;
            for (size_t k = 0; k < n.ins.size() && !closed; k++) {
                const Instruction& i = *n.ins[k];
                if (closes(i, copies, 0)) { closeAt[b] = k; closed = true; break; }
                if (isMov(i)) copies[reg(i, 0)] = reg(i, 1);
                for (uint32_t w : writtenRegisters(i)) if (w == iter) return;
                if (!covered(n) && !isSafe(i)) return;
            }
            if (closed) {
                if (covered(n)) return;
                for (size_t k = 0; k < closeAt[b]; k++) if (!isSafe(*n.ins[k])) return;
                continue;
            }
            if (n.term == Term::Exit && (n.ins.empty() || n.ins.back()->mnemonic != "Throw")) return;
            auto visit = [&](uint32_t s) {
                if (s == h) loops = true;
                else if (!body[s]) { body[s] = true; work.push_back(s); }
            };
            for (uint32_t s : n.succ) visit(s);
            for (uint32_t k : n.catches)  // a handler around the whole loop is not part of it
                if (k != closer && std::find(head.catches.begin(), head.catches.end(), k) == head.catches.end())
                    visit(catchStart[k]);
        }
        if (!loops) return;

        // ---- Nothing else gets in, and nothing else uses the handler ----
        std::vector<bool> live(nodes_.size(), false);
        live[entry_] = true;
        work = {entry_};
        while (!work.empty()) {
            const Node& n = nodes_[work.back()];
            work.pop_back();
            auto visit = [&](uint32_t s) { if (!live[s]) { live[s] = true; work.push_back(s); } };
            for (uint32_t s : n.succ) visit(s);
            for (uint32_t k : n.catches) visit(catchStart[k]);
        }
        uint32_t pre = NO_BLOCK;
        for (uint32_t b = 0; b < nodes_.size(); b++) {
            if (!live[b]) continue;
            const Node& n = nodes_[b];
            if (closer != NO_BLOCK && covered(n) && !body[b]) return;
            for (uint32_t s : n.succ) {
                if (s == h && !body[b]) {
                    if (pre != NO_BLOCK) return;
                    pre = b;
                }
                if (s != h && body[s] && !body[b] && b != h) return;
            }
            for (uint32_t k : n.catches) if (body[catchStart[k]] && !body[b]) return;
        }
        if (pre == NO_BLOCK) return;

        // ---- IteratorBegin, right before the loop ----
        std::vector<const Instruction*> drop{next};
        const Instruction* begin = nullptr;
        uint32_t it = iter, from = source;  // before the copies
        std::set<uint32_t> held{iter}, overwritten;  // by the iterator when the loop starts
        for (uint32_t b = pre; !begin;) {
            const Node& n = nodes_[b];
            if (n.term != Term::Jump || n.catches != head.catches) return;
            for (size_t k = n.ins.size(); k-- > 0;) {
                const Instruction& i = *n.ins[k];
                if (i.mnemonic == "IteratorBegin" && reg(i, 0) == it) { begin = &i; break; }
                if (!isPure(i)) return;
                const auto w = writtenRegisters(i);
                overwritten.insert(w.begin(), w.end());
                if (isMov(i) && reg(i, 0) == it) {
                    it = reg(i, 1);
                    drop.push_back(&i);
                    if (!overwritten.count(it)) held.insert(it);
                }
                else if (std::find(w.begin(), w.end(), it) != w.end()) return;
                if (isMov(i) && reg(i, 0) == from) from = reg(i, 1);
                else if (std::find(w.begin(), w.end(), from) != w.end()) return;
            }
            if (begin) break;
            uint32_t only = NO_BLOCK;
            for (uint32_t p = 0; p < nodes_.size(); p++)
                for (uint32_t s : nodes_[p].succ)
                    if (live[p] && s == b) { if (only != NO_BLOCK) return; only = p; }
            if (only == NO_BLOCK || only == pre) return;
            b = only;
        }
        if (begin->operands.size() < 2 || reg(*begin, 1) != from) return;
        drop.push_back(begin);

        // ---- What the dropped instructions wrote is not used ----
        written.insert(held.begin(), held.end());
        // The header may also hold a copy unrelated to the iteration: it moves to
        // the start of the body, to the end of the loop, or both.
        std::vector<const Instruction*> atStart, atEnd;
        for (uint32_t r : written) {
            const bool s = r != iter && r != value && readsFirst(start, r, catchStart);
            const bool e = readsFirst(end, r, catchStart);
            if (!s && !e) continue;
            const Instruction* only = nullptr;
            for (const Instruction* i : head.ins) {
                const auto w = writtenRegisters(*i);
                if (std::find(w.begin(), w.end(), r) == w.end()) continue;
                if (only) return;
                only = i;
            }
            if (!only) return;
            if (only->mnemonic != "LoadConstUndefined") {
                if (!isMov(*only)) return;
                const uint32_t from = reg(*only, 1);
                if (written.count(from) || (e && from == value)) return;
            }
            if (s) atStart.push_back(only);
            if (e) atEnd.push_back(only);
        }
        if (readsFirst(end, value, catchStart)) return;  // undefined there, a for-of leaves the last value
        for (uint32_t b = 0; b < body.size(); b++) {
            if (!body[b]) continue;
            const Node& n = nodes_[b];
            const size_t stop = closeAt.count(b) ? closeAt[b] : n.ins.size();
            for (size_t k = 0; k < stop; k++) {
                const Instruction& i = *n.ins[k];
                const auto w = writtenRegisters(i);
                for (size_t o = 0; o < i.operands.size(); o++)
                    if (isRegisterOperand(i.operands[o]) && reg(i, o) == iter && (o > 0 || w.empty())) {
                        if (!closeAt.count(b) || !isMov(i)) return;
                        drop.push_back(&i);
                    }
            }
        }

        // ---- Commit ----
        auto insert = [&](size_t side, std::vector<const Instruction*> ins) {
            if (ins.empty()) return;
            Node n;
            n.blockId = head.blockId;
            n.start = n.end = head.end;
            n.catches = head.catches;
            n.ins = std::move(ins);
            n.term = Term::Jump;
            n.succ = {head.succ[side]};
            nodes_[h].succ[side] = static_cast<uint32_t>(nodes_.size());
            nodes_.push_back(std::move(n));
            body.push_back(side == 1);
        };
        insert(0, std::move(atEnd));
        insert(1, std::move(atStart));
        // A closing node ends where it closes.
        for (const auto& [b, k] : closeAt) {
            Node rest = nodes_[b];
            rest.ins.erase(rest.ins.begin(), rest.ins.begin() + static_cast<std::ptrdiff_t>(k) + 1);
            rest.start = nodes_[b].ins[k]->offset + 1;
            drop.push_back(nodes_[b].ins[k]);
            uint32_t to = static_cast<uint32_t>(nodes_.size());
            if (rest.ins.empty() || (rest.term == Term::Jump && rest.ins.size() == 1 && endsInJmp(rest)))
                to = rest.succ[0];  // nothing left: go straight to the target
            Node& n = nodes_[b];
            n.ins.resize(k + 1);
            n.end = rest.start;
            n.term = Term::Jump;
            n.succ = {to};
            if (to == nodes_.size()) { nodes_.push_back(std::move(rest)); body.push_back(false); }
        }
        if (closer != NO_BLOCK) {
            for (Node& n : nodes_)
                n.catches.erase(std::remove(n.catches.begin(), n.catches.end(), closer), n.catches.end());
            for (uint32_t b : closerNodes) nodes_[b].suppressed = true;
        }
        dropped_.insert(drop.begin(), drop.end());
        body[h] = true;
        forOf_[h] = {regName(ctx_, value) + " of " + regName(ctx_, source), std::move(body), iter};
    }

    static bool endsInJmp(const Node& n) {
        return n.ins.back()->mnemonic == "Jmp" || n.ins.back()->mnemonic == "JmpLong";
    }

    // True if some path from the start of `from` reads `r` before writing it.
    bool readsFirst(uint32_t from, uint32_t r, const std::vector<uint32_t>& catchStart) const {
        std::vector<bool> seen(nodes_.size(), false);
        std::vector<uint32_t> work{from};
        seen[from] = true;
        while (!work.empty()) {
            const Node& n = nodes_[work.back()];
            work.pop_back();
            bool written = false;
            for (const Instruction* in : n.ins) {
                const auto w = writtenRegisters(*in);
                // An environment is never written as a register.
                const std::string& mn = in->mnemonic;
                const size_t env = isEnvStore(mn) ? 0 : isEnvLoad(mn) ? 1
                                 : createsFunction(mn) ? capturedEnvOperand(mn) : SIZE_MAX;
                const bool onlyEnv = createsEnvironment(mn) || mn == "GetEnvironment" || mn == "GetParentEnvironment";
                for (size_t k = 0; k < in->operands.size() && !onlyEnv; k++)
                    if (k != env && isRegisterOperand(in->operands[k]) && in->operands[k].u32 == r &&
                        !(k == 1 && in->mnemonic == "ResumeGenerator") &&  // an output too
                        (k > 0 || w.empty() || w.front() != r)) return true;
                const FrameArgs args = frameArgs(*in);
                if (args.used && r <= ctx_.thisReg && ctx_.thisReg - r < args.count) return true;
                if (std::find(w.begin(), w.end(), r) != w.end()) { written = true; break; }
            }
            auto visit = [&](uint32_t s) { if (!seen[s]) { seen[s] = true; work.push_back(s); } };
            for (uint32_t k : n.catches) visit(catchStart[k]);
            if (!written) for (uint32_t s : n.succ) visit(s);
        }
        return false;
    }

    // Reverse postorder, immediate dominators (Cooper-Harvey-Kennedy), forward
    // predecessors. False if the CFG is irreducible.
    bool computeDominators(const std::vector<uint32_t>& catchStart) {
        const size_t n = nodes_.size();
        std::vector<std::vector<uint32_t>> all(n);  // exception edges first: catches come last in RPO
        for (size_t i = 0; i < n; i++) {
            for (uint32_t k : nodes_[i].catches) all[i].push_back(catchStart[k]);
            all[i].insert(all[i].end(), nodes_[i].succ.begin(), nodes_[i].succ.end());
        }
        std::vector<bool> seen(n, false);
        std::vector<std::pair<uint32_t, size_t>> stack{{entry_, 0}};
        seen[entry_] = true;
        while (!stack.empty()) {
            const uint32_t b = stack.back().first;
            if (stack.back().second < all[b].size()) {
                const uint32_t s = all[b][stack.back().second++];
                if (!seen[s]) { seen[s] = true; stack.push_back({s, 0}); }
            } else {
                order_.push_back(b);
                stack.pop_back();
            }
        }
        std::reverse(order_.begin(), order_.end());
        rpo_.assign(n, NO_BLOCK);
        for (uint32_t i = 0; i < order_.size(); i++) rpo_[order_[i]] = i;
        for (uint32_t b : order_)
            for (uint32_t s : all[b]) nodes_[s].preds.push_back(b);

        idom_.assign(n, NO_BLOCK);
        idom_[entry_] = entry_;
        for (bool changed = true; changed;) {
            changed = false;
            for (uint32_t b : order_) {
                if (b == entry_) continue;
                uint32_t d = NO_BLOCK;
                for (uint32_t p : nodes_[b].preds)
                    if (idom_[p] != NO_BLOCK) d = (d == NO_BLOCK) ? p : commonDominator(d, p);
                if (idom_[b] != d) { idom_[b] = d; changed = true; }
            }
        }

        // Pre/post numbering of the dominator tree, for O(1) dominance tests.
        std::vector<std::vector<uint32_t>> kids(n);
        for (uint32_t b : order_) if (b != entry_) kids[idom_[b]].push_back(b);
        domIn_.assign(n, 0);
        domOut_.assign(n, 0);
        uint32_t clock = 0;
        stack.assign(1, {entry_, 0});
        domIn_[entry_] = clock++;
        while (!stack.empty()) {
            const uint32_t b = stack.back().first;
            if (stack.back().second < kids[b].size()) {
                const uint32_t c = kids[b][stack.back().second++];
                domIn_[c] = clock++;
                stack.push_back({c, 0});
            } else {
                domOut_[b] = clock++;
                stack.pop_back();
            }
        }

        for (uint32_t b : order_) {
            for (uint32_t k : nodes_[b].catches)
                if (rpo_[catchStart[k]] <= rpo_[b]) return false;
            for (uint32_t s : nodes_[b].succ) {
                if (rpo_[s] <= rpo_[b]) {
                    if (!dominates(s, b)) return false;
                    continue;
                }
                auto& fp = nodes_[s].fwdPreds;
                if (std::find(fp.begin(), fp.end(), b) == fp.end()) fp.push_back(b);
            }
        }
        return true;
    }

    uint32_t commonDominator(uint32_t a, uint32_t b) const {
        while (a != b) {
            while (rpo_[a] > rpo_[b]) a = idom_[a];
            while (rpo_[b] > rpo_[a]) b = idom_[b];
        }
        return a;
    }

    bool dominates(uint32_t a, uint32_t b) const {
        return domIn_[a] <= domIn_[b] && domOut_[b] <= domOut_[a];
    }

    // Adds every block on a path from the entry of the region to a member.
    void close(Region& r) const {
        std::vector<uint32_t> work;
        for (uint32_t b : order_) if (r.in[b] && b != r.entry) work.push_back(b);
        r.in[r.entry] = true;
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            for (uint32_t p : nodes_[b].preds)
                if (!r.in[p]) { r.in[p] = true; work.push_back(p); }
        }
    }

    bool computeRegions(const std::vector<uint32_t>& catchStart) {
        const size_t n = nodes_.size();
        std::map<uint32_t, Region> loops;
        for (uint32_t b : order_)
            for (uint32_t s : nodes_[b].succ)
                if (rpo_[s] <= rpo_[b]) {
                    Region& r = loops[s];
                    r.entry = s;
                    r.in.resize(n, false);
                    r.in[b] = true;
                }
        // The body of a for-of includes what runs on the way out, up to where the
        // iterator is closed: outside the loop, it would run after that.
        for (const auto& [h, loop] : forOf_) {
            auto it = loops.find(h);
            if (it == loops.end()) continue;
            for (uint32_t b : order_) if (b < loop.body.size() && loop.body[b]) it->second.in[b] = true;
        }
        for (auto& kv : loops) { close(kv.second); regions_.push_back(std::move(kv.second)); }

        for (uint32_t k = 0; k < catchStart.size(); k++) {
            Region r;
            r.isTry = true;
            r.order = k;
            r.catchId = catchStart[k];
            r.in.assign(n, false);
            for (uint32_t b : order_) {
                const auto& c = nodes_[b].catches;
                if (std::find(c.begin(), c.end(), k) == c.end()) continue;
                r.in[b] = true;
                r.entry = (r.entry == NO_BLOCK) ? b : commonDominator(r.entry, b);
            }
            if (r.entry == NO_BLOCK) continue;  // the whole try is unreachable
            close(r);
            regions_.push_back(std::move(r));
        }

        // Make the regions nest. Two that overlap (a `return` inside a try leaves
        // the enclosing loop's natural set) are fixed by growing the outer one.
        std::vector<int> top;
        std::vector<size_t> bySize(regions_.size());
        for (size_t round = 0;; round++) {
            if (round > 100 + 4 * regions_.size()) return false;
            std::vector<size_t> size(regions_.size());
            for (size_t i = 0; i < regions_.size(); i++) { bySize[i] = i; size[i] = regions_[i].count(); }
            std::sort(bySize.begin(), bySize.end(), [&](size_t a, size_t b) {
                if (size[a] != size[b]) return size[a] > size[b];
                if (regions_[a].isTry != regions_[b].isTry) return regions_[a].isTry;
                return regions_[a].order > regions_[b].order;
            });
            top.assign(n, -1);
            bool grown = false;
            for (size_t i : bySize) {
                Region& r = regions_[i];
                r.parent = top[r.entry];
                for (uint32_t b : order_) {
                    if (!r.in[b] || top[b] == r.parent) continue;
                    int o = top[b];
                    if (o < 0 || regions_[static_cast<size_t>(o)].in[r.entry]) o = r.parent;
                    Region& s = regions_[static_cast<size_t>(o)];
                    Region& outer = s.in[r.entry] ? s : r;
                    Region& inner = s.in[r.entry] ? r : s;
                    if (!outer.in[inner.entry]) return false;
                    for (size_t j = 0; j < n; j++) if (inner.in[j]) outer.in[j] = true;
                    close(outer);
                    grown = true;
                    break;
                }
                if (grown) break;
                for (uint32_t b : order_) if (r.in[b]) top[b] = static_cast<int>(i);
            }
            if (!grown) break;
        }
        // A `try` with several entries is written from above them all. Nothing it takes
        // in that way may throw: its `catch` would run. Unless one further in does.
        for (size_t t = 0; t < regions_.size(); t++) {
            const Region& r = regions_[t];
            if (!r.isTry) continue;
            auto caughtWithin = [&](uint32_t b) {
                const auto& c = nodes_[b].catches;
                for (int o = top[b]; o >= 0; o = regions_[static_cast<size_t>(o)].parent) {
                    const Region& s = regions_[static_cast<size_t>(o)];
                    if (s.isTry && std::find(c.begin(), c.end(), s.order) != c.end()) return true;
                    if (static_cast<size_t>(o) == t) return false;
                }
                return false;
            };
            for (uint32_t b : order_)
                if (r.in[b] && !caughtWithin(b) &&
                    !std::all_of(nodes_[b].ins.begin(), nodes_[b].ins.end(), [](const Instruction* i) {
                        return isSafe(*i) || i->mnemonic == "Ret" || i->mnemonic == "StartGenerator" ||
                               i->mnemonic == "ResumeGenerator" || i->mnemonic == "CompleteGenerator"; }))
                    return false;
        }
        innermost_ = top;
        entries_.assign(n, {});
        catchOf_.assign(n, -1);
        for (size_t i : bySize) {  // outermost first
            Region& r = regions_[i];
            entries_[r.entry].push_back(i);
            if (!r.isTry) continue;
            if (!nodes_[r.catchId].fwdPreds.empty() || r.in[r.catchId]) return false;
            catchOf_[r.catchId] = static_cast<int>(i);
        }
        return true;
    }

    // Instructions that cannot throw: a `return` made only of these can stay
    // inside a try it is not covered by.
    static bool cannotThrow(const Node& n) {
        return std::all_of(n.ins.begin(), n.ins.end(), [](const Instruction* i) {
            const std::string& m = i->mnemonic;
            return m == "Ret" || m.rfind("Mov", 0) == 0 || m.rfind("LoadConst", 0) == 0 ||
                   m.rfind("LoadFromEnvironment", 0) == 0 || m.rfind("LoadParam", 0) == 0 ||
                   m == "CompleteGenerator";
        });
    }

    bool computePlacement() {
        // Making the regions nest may have pulled code into a for-of that runs
        // after the iterator is closed.
        for (const Region& r : regions_) {
            auto it = r.isTry ? forOf_.end() : forOf_.find(r.entry);
            if (it == forOf_.end()) continue;
            for (uint32_t b : order_)
                if (r.in[b] && !(b < it->second.body.size() && it->second.body[b]) && !isPure(nodes_[b])) {
                    badForOf_ = r.entry;
                    return false;
                }
        }
        place_.assign(nodes_.size(), Place::Inline);
        merges_.assign(nodes_.size(), {});
        for (uint32_t b : order_) {
            if (b == entry_) continue;
            if (catchOf_[b] >= 0) { place_[b] = Place::Catch; continue; }
            const Node& n = nodes_[b];
            int left = -1;            // outermost region that b is not part of
            bool leavesTry = false, leavesForOf = false;
            for (int r = innermost_[idom_[b]]; r >= 0; r = regions_[static_cast<size_t>(r)].parent)
                if (!regions_[static_cast<size_t>(r)].in[b]) {
                    left = r;
                    leavesTry |= regions_[static_cast<size_t>(r)].isTry;
                    leavesForOf |= !regions_[static_cast<size_t>(r)].isTry &&
                                   forOf_.count(regions_[static_cast<size_t>(r)].entry);
                }
            const bool single = n.fwdPreds.size() == 1;
            // A `return` that ends the loop's own test stays after the loop, so
            // that the test can close a do-while.
            const Node& p = nodes_[idom_[b]];
            const bool endsLoop = forIn_.count(idom_[b]) ||
                (forOf_.count(idom_[b]) && p.succ[0] == b) || (p.term == Term::Cond &&
                rpo_[p.succ[p.succ[0] == b ? 1 : 0]] <= rpo_[idom_[b]]);
            const bool leaf = single && n.term == Term::Exit && entries_[b].empty() && !endsLoop &&
                              (!leavesTry || cannotThrow(n)) && !leavesForOf;
            // Written inside a for-of, it runs before the iterator is closed: fine
            // for what only moves registers on the way out. Not where the loop's own
            // end arrives too.
            const bool wayOut = leavesForOf && !forOf_.count(idom_[b]) && !leavesTry &&
                                !endsLoop && entries_[b].empty() &&
                                (n.term == Term::Exit || n.term == Term::Jump) && isPure(n);
            if (left >= 0 && !leaf && !wayOut) {
                place_[b] = Place::After;
                regions_[static_cast<size_t>(left)].after.push_back(b);
            } else if (!single) {
                place_[b] = Place::Merge;
                merges_[idom_[b]].push_back(b);
            }
        }
        return true;
    }

    // ---- Emission -----------------------------------------------------------
    // `follow` is the block control reaches by falling off the end of the text
    // being emitted, NO_BLOCK where it must not. Functions returning a block id
    // hand back the block to continue with at the same indentation and follow, so
    // straight-line code does not recurse.

    void emitNode(uint32_t b, uint32_t follow, int indent, std::string& out) {
        struct Pop { int& d; ~Pop() { --d; } } pop{depth_};
        if (++depth_ > 400) { failed_ = true; return; }
        while (b != NO_BLOCK && !failed_ && !restart_) {
            if (emitted_[b]) { failed_ = true; return; }
            emitted_[b] = ++emitCount_;
            b = step(b, 0, follow, indent, out);
        }
    }

    uint32_t step(uint32_t b, size_t k, uint32_t follow, int indent, std::string& out) {
        if (k < entries_[b].size()) {
            const Region& r = regions_[entries_[b][k]];
            return emitThen(r.after, follow, indent, out, [&](uint32_t f, std::string& o) {
                if (r.isTry) emitTry(r, b, k, f, indent, o);
                else emitLoop(b, k, f, indent, o);
                return NO_BLOCK;
            });
        }
        const Node& n = nodes_[b];
        switch (n.term) {
            case Term::Exit:
                if (!(isGenerator_ && follow == FUNCTION_END && isImplicitGenEnd(n)))
                    out += statements(n, indent, 0);
                return NO_BLOCK;
            case Term::Yield: {
                out += statements(n, indent, 1);
                if (b == setupYield_) break;
                std::string sent;  // the value passed to .next(), if the resume point reads it
                const Node& resume = nodes_[n.succ[0]];
                if (!resume.ins.empty() && resume.ins[0]->mnemonic == "ResumeGenerator" &&
                    resume.ins[0]->operands.size() >= 2) {
                    sent = regName(ctx_, resume.ins[0]->operands[0].u32);
                    if (resumedWithFlag_)
                        sent = "[" + sent + ", " + regName(ctx_, resume.ins[0]->operands[1].u32) + "]";
                    sent += " = ";
                }
                out += indentStr(indent) + sent + (kind_.async ? "await " : "yield ") +
                       regName(ctx_, n.ins.back()->operands.at(0).u32) + ";\n";
                break;
            }
            case Term::Switch:
                out += statements(n, indent, 1);
                return emitSwitch(b, follow, indent, out);
            default:
                out += statements(n, indent, endsInBranch(n) ? 1 : 0);
        }
        return emitThen(merges_[b], follow, indent, out, [&](uint32_t f, std::string& o) {
            return n.term == Term::Cond ? emitCond(b, f, indent, o)
                                        : jump(n.succ[0], f, indent, o);
        });
    }

    // Emits `inner`, then the blocks of `list` in order. A jump to one of them
    // that is not a plain fall-through breaks out of a labeled block.
    template <typename Inner>
    uint32_t emitThen(const std::vector<uint32_t>& list, uint32_t follow, int indent,
                      std::string& out, Inner inner) {
        if (list.empty()) return inner(follow, out);
        for (size_t i = list.size(); i-- > 0;) {
            Scope s;
            s.brk = list[i];
            scopes_.push_back(s);
        }
        std::string text;
        const uint32_t rest = inner(list[0], text);
        emitNode(rest, list[0], indent, text);
        for (size_t i = 0; i < list.size(); i++) {
            const std::string label = scopes_.back().label;
            scopes_.pop_back();
            if (!label.empty())
                text = indentStr(indent) + label + ": {\n" + reindent(text) + indentStr(indent) + "}\n";
            if (i + 1 < list.size()) emitNode(list[i], list[i + 1], indent, text);
        }
        out += text;
        return list.back();
    }

    // Continues at `t`: nothing to write if control falls there anyway, a
    // break/continue if it is an enclosing target, else `t` itself, inline.
    uint32_t jump(uint32_t t, uint32_t follow, int indent, std::string& out) {
        if (t == follow || breakOrContinue(t, indent, out)) return NO_BLOCK;
        if (place_[t] != Place::Inline) { failed_ = true; return NO_BLOCK; }
        return t;
    }

    std::string branch(uint32_t t, uint32_t follow, int indent) {
        std::string out;
        emitNode(jump(t, follow, indent, out), follow, indent, out);
        return out;
    }

    // The innermost loop/switch that an unlabeled break or continue to `t`
    // would act on, or nullptr.
    Scope* unlabeled(uint32_t t, bool& isContinue) {
        bool inBreakable = false, inLoop = false;
        for (size_t i = scopes_.size(); i-- > 0;) {
            Scope& s = scopes_[i];
            if (s.kind != Scope::Loop && s.kind != Scope::Switch) continue;
            if (s.brk == t && !inBreakable) { isContinue = false; return &s; }
            if (s.cont == t && !inLoop) { isContinue = true; return &s; }
            inBreakable = true;
            inLoop |= s.kind == Scope::Loop;
        }
        return nullptr;
    }

    bool breakOrContinue(uint32_t t, int indent, std::string& out) {
        bool isContinue = false;
        Scope* target = unlabeled(t, isContinue);
        std::string label;
        for (size_t i = scopes_.size(); !target && i-- > 0;) {
            Scope& s = scopes_[i];
            if (s.brk != t && s.cont != t) continue;
            if (s.kind == Scope::CaseFall) {  // JS has no jump to the next case: undo the chaining
                noChain_.insert(t);
                restart_ = true;
                return true;
            }
            target = &s;
            isContinue = s.cont == t;
            if (s.label.empty()) s.label = "L" + std::to_string(++labels_);
            label = " " + s.label;
        }
        if (!target) return false;
        target->contUsed |= isContinue;
        out += indentStr(indent) + (isContinue ? "continue" : "break") + label + ";\n";
        return true;
    }

    // A branch side that is just a return/throw/break/continue.
    bool leavesAtOnce(uint32_t t) {
        bool isContinue = false;
        if (unlabeled(t, isContinue)) return true;
        return place_[t] == Place::Inline && nodes_[t].term == Term::Exit && entries_[t].empty();
    }

    uint32_t emitCond(uint32_t b, uint32_t follow, int indent, std::string& out) {
        const Node& n = nodes_[b];
        uint32_t t = n.succ[0], e = n.succ[1];
        if (t == e) return jump(t, follow, indent, out);
        std::string cond = conditionText(*n.ins.back(), ctx_);

        // Last thing in a loop body, one side repeats and the other leaves: do-while.
        if (!scopes_.empty()) {
            Scope& s = scopes_.back();
            if (s.kind == Scope::Loop && s.allowTail && !s.contUsed && indent == s.bodyIndent &&
                follow == s.cont && ((t == s.cont && e == s.brk) || (e == s.cont && t == s.brk))) {
                s.tailCond = (t == s.cont) ? cond : negateCond(cond);
                return NO_BLOCK;
            }
        }

        const bool eLeaves = e != follow && leavesAtOnce(e);
        bool tLeaves = t != follow && leavesAtOnce(t);
        const bool both = eLeaves && tLeaves;
        if (t == follow || (eLeaves && !tLeaves)) {
            std::swap(t, e);
            cond = negateCond(cond);
        }
        const std::string ind = indentStr(indent);
        const size_t before = out.size();
        out += ind + "if (" + cond + ") {\n";
        const std::string body = branch(t, follow, indent + 1);
        out += body;
        if (e == follow) { out += ind + "}\n"; return NO_BLOCK; }
        if (!both && endsWithExit(body, indent + 1)) {  // no `else` needed
            out += ind + "}\n";
            return jump(e, follow, indent, out);
        }
        const std::string other = branch(e, follow, indent + 1);
        if (body.empty()) {  // the `then` side had nothing to say
            out.resize(before);
            out += ind + "if (" + negateCond(cond) + ") {\n" + other + ind + "}\n";
            return NO_BLOCK;
        }
        out += ind + "} else {\n" + other + ind + "}\n";
        return NO_BLOCK;
    }

    void emitLoop(uint32_t b, size_t k, uint32_t follow, int indent, std::string& out) {
        const Node& n = nodes_[b];
        Scope s;
        s.kind = Scope::Loop;
        s.brk = follow;
        s.cont = b;
        s.bodyIndent = indent + 1;

        std::string body, cond, keys;
        const bool isForOf = forOf_.count(b) != 0;
        const bool isForIn = !plainForIn_ && forIn_.count(b);
        // `while (cond)` only when the header is nothing but the test: any other
        // statement in it runs on every iteration and belongs to the body.
        if (k + 1 == entries_[b].size() && n.term == Term::Cond && n.succ[0] != n.succ[1] &&
            (n.succ[0] == follow) != (n.succ[1] == follow) &&
            n.succ[0] != b && n.succ[1] != b && (isForIn || isForOf || statements(n, 0, 1).empty())) {
            if (isForOf)
                keys = forOf_.at(b).text;
            else if (isForIn)
                keys = regName(ctx_, n.ins[0]->operands[0].u32) + " in " +
                       regName(ctx_, n.ins[0]->operands[2].u32);
            cond = conditionText(*n.ins.back(), ctx_);
            if (n.succ[0] == follow) cond = negateCond(cond);
            const uint32_t in = n.succ[0] == follow ? n.succ[1] : n.succ[0];
            scopes_.push_back(s);
            const uint32_t rest = emitThen(merges_[b], b, indent + 1, body,
                [&](uint32_t f, std::string& o) { return jump(in, f, indent + 1, o); });
            emitNode(rest, b, indent + 1, body);
        } else if (isForOf) {
            badForOf_ = b;
            failed_ = true;
            return;
        } else if (isForIn) {
            plainForIn_ = restart_ = true;
            return;
        } else {
            s.allowTail = true;
            scopes_.push_back(s);
            const uint32_t rest = step(b, k + 1, b, indent + 1, body);
            emitNode(rest, b, indent + 1, body);
        }
        s = scopes_.back();
        scopes_.pop_back();

        const std::string ind = indentStr(indent);
        out += ind + (s.label.empty() ? "" : s.label + ": ");
        if (!keys.empty())
            out += "for (" + keys + ") {\n" + body + ind + "}\n";
        else if (!s.tailCond.empty())
            out += "do {\n" + body + ind + "} while (" + s.tailCond + ");\n";
        else
            out += "while (" + (cond.empty() ? "true" : cond) + ") {\n" + body + ind + "}\n";
    }

    void emitTry(const Region& r, uint32_t b, size_t k, uint32_t follow, int indent, std::string& out) {
        const std::string ind = indentStr(indent);
        out += ind + "try {\n";
        const uint32_t rest = step(b, k + 1, follow, indent + 1, out);
        emitNode(rest, follow, indent + 1, out);

        const uint32_t before = emitCount_;
        std::string body;
        emitNode(r.catchId, follow, indent + 1, body);

        // A catch parameter is local to its block. When the register is also used
        // elsewhere, bind another name and assign the register explicitly.
        std::string param = "e";
        const Node& c = nodes_[r.catchId];
        if (!c.ins.empty() && c.ins[0]->mnemonic == "Catch" && !c.ins[0]->operands.empty()) {
            const uint32_t reg = c.ins[0]->operands[0].u32;
            param = regName(ctx_, reg);
            if (usedOutside(reg, before)) {
                body = indentStr(indent + 1) + param + " = caught;\n" + body;
                param = "caught";
            }
        }
        out += ind + "} catch (" + param + ") {\n" + body + ind + "}\n";
    }

    // True if a block that is not among those emitted after the first `before`
    // ones (the catch body just written) mentions the register.
    bool usedOutside(uint32_t reg, uint32_t before) const {
        for (uint32_t b : order_) {
            if (emitted_[b] > before) continue;
            for (const Instruction* i : nodes_[b].ins)
                for (const auto& op : i->operands)
                    if (isRegisterOperand(op) && op.u32 == reg) return true;
        }
        return false;
    }

    // `switch` from a jump table (see isTableSwitch). The discriminant is shown as its
    // register name; there is no value/expression reconstruction for it yet (B40).
    uint32_t emitSwitch(uint32_t b, uint32_t follow, int indent, std::string& out) {
        const Node& n = nodes_[b];
        const Instruction& sw = *n.ins.back();
        const uint32_t dflt = n.succ[0];
        // An unread table (corrupt file) has no labels to write.
        if (sw.switchTargets.empty()) { failed_ = true; return NO_BLOCK; }
        auto caseText = [&](uint32_t i) {
            return i < sw.switchStrings.size() ? jsStringLiteral(sw.switchStrings[i])
                                               : std::to_string(sw.operands[3].u32 + i);
        };

        // Distinct targets in bytecode order, with their values. Table entries that
        // point at the default are range holes: the value has no case of its own.
        std::map<uint32_t, std::vector<uint32_t>> values;
        values[dflt];
        if (n.succ.size() != sw.switchTargets.size() + 1) { failed_ = true; return NO_BLOCK; }
        for (uint32_t i = 1; i < n.succ.size(); i++)
            if (n.succ[i] != dflt) values[n.succ[i]].push_back(i - 1);

        // JS fall-through: a target also reached from the body of exactly one
        // earlier case goes right after that case instead of after the switch.
        std::map<uint32_t, uint32_t> next;
        std::set<uint32_t> chained;
        for (const auto& kv : values) {
            const uint32_t t = kv.first;
            if (!chaining_ || place_[t] != Place::Merge || idom_[t] != b || noChain_.count(t)) continue;
            uint32_t from = NO_BLOCK;
            for (const auto& other : values)
                if (other.first < t && idom_[other.first] == b && !next.count(other.first) &&
                    (place_[other.first] == Place::Inline || chained.count(other.first)) &&
                    std::all_of(nodes_[t].fwdPreds.begin(), nodes_[t].fwdPreds.end(),
                                [&](uint32_t p) { return p == b || dominates(other.first, p); }))
                    from = other.first;
            if (from == NO_BLOCK) continue;
            next[from] = t;
            chained.insert(t);
        }
        std::vector<uint32_t> merges;
        for (uint32_t m : merges_[b]) if (!chained.count(m)) merges.push_back(m);

        return emitThen(merges, follow, indent, out, [&](uint32_t f, std::string& o) {
            const std::string ind = indentStr(indent), lind = indentStr(indent + 1);
            auto labels = [&](uint32_t t) {
                std::string l;
                for (uint32_t v : values[t]) l += lind + "case " + caseText(v) + ":\n";
                if (t == dflt) l += lind + "default:\n";
                return l;
            };
            Scope s;
            s.kind = Scope::Switch;
            s.brk = f;
            scopes_.push_back(s);
            std::string text;
            // Targets that only leave the switch come first, so that no body
            // falls into them.
            std::set<uint32_t> leaving;
            for (const auto& kv : values) {
                std::string exit;
                if (chained.count(kv.first) || !breakOrContinue(kv.first, indent + 2, exit)) continue;
                leaving.insert(kv.first);
                if (kv.first == dflt && exit == indentStr(indent + 2) + "break;\n") continue;
                text += labels(kv.first) + exit;
            }
            for (const auto& kv : values) {
                if (chained.count(kv.first) || leaving.count(kv.first)) continue;
                if (place_[kv.first] != Place::Inline) { failed_ = true; break; }
                for (uint32_t t = kv.first; t != NO_BLOCK;) {
                    const uint32_t to = next.count(t) ? next[t] : NO_BLOCK;
                    Scope fall;
                    fall.kind = Scope::CaseFall;
                    fall.brk = to;
                    scopes_.push_back(fall);
                    text += labels(t);
                    emitNode(t, to, indent + 2, text);
                    scopes_.pop_back();
                    t = to;
                }
            }
            const std::string label = scopes_.back().label;
            scopes_.pop_back();
            o += ind + (label.empty() ? "" : label + ": ") + "switch (" +
                 regName(ctx_, sw.operands[0].u32) + ") {\n" + text + ind + "}\n";
            return NO_BLOCK;
        });
    }

    // ---- Text helpers -------------------------------------------------------

    static bool endsInBranch(const Node& n) {
        return !n.ins.empty() && isBranchMnemonic(n.ins.back()->mnemonic);
    }

    std::string yieldStar(const Instruction& i) const {
        const std::string value = regName(ctx_, i.operands.at(0).u32), source = regName(ctx_, i.operands.at(2).u32);
        if (!resumedWithFlag_) return value + " = yield* " + source + ";";
        return "[" + value + ", " + regName(ctx_, i.operands[1].u32) + "] = yield* " + DELEGATE_WITH_FLAG + "(" + source + ");";
    }

    // The statements of a node minus its last `skip` instructions, with a
    // "// line N" marker when the source line changes.
    std::string statements(const Node& n, int indent, size_t skip) const {
        std::string out;
        const std::string ind = indentStr(indent);
        const SourceLocation* prev = nullptr;
        for (size_t i = 0; i + skip < n.ins.size(); i++) {
            if (dropped_.count(n.ins[i]) || (!plainForIn_ && forInLists_.count(n.ins[i]))) continue;
            std::string line = n.ins[i]->mnemonic == "YieldStar" ? yieldStar(*n.ins[i])
                                                                 : emitExpression(*n.ins[i], ctx_);
            if (line.empty()) continue;
            const SourceLocation* loc = src_.lookup(n.ins[i]->offset);
            if (loc && loc->line && (!prev || loc->line != prev->line)) {
                out += ind + "// line " + std::to_string(loc->line) + "\n";
                prev = loc;
            }
            size_t from = 0;  // more than one line: a nested function
            for (size_t nl; (nl = line.find('\n', from)) != std::string::npos; from = nl + 1)
                out.append(ind).append(line, from, nl + 1 - from);
            out.append(ind).append(line, from).append("\n");
        }
        return out;
    }

    static std::string reindent(const std::string& text) {
        std::string out;
        for (size_t i = 0; i < text.size();) {
            const size_t nl = text.find('\n', i);
            const size_t end = nl == std::string::npos ? text.size() : nl + 1;
            out += "  " + text.substr(i, end - i);
            i = end;
        }
        return out;
    }

    // True when the last statement of `text`, at its top level, never completes.
    static bool endsWithExit(const std::string& text, int indent) {
        if (text.empty()) return false;
        const size_t nl = text.rfind('\n', text.size() - 2);
        const std::string last = text.substr(nl == std::string::npos ? 0 : nl + 1);
        const std::string ind = indentStr(indent);
        for (const char* kw : {"return", "throw ", "break", "continue"})
            if (last.rfind(ind + kw, 0) == 0) return true;
        return false;
    }

    // A generator's implicit end: `LoadConstUndefined u; CompleteGenerator; Ret u`
    // and nothing else. A genuine `return x` is not matched.
    static bool isImplicitGenEnd(const Node& n) {
        if (n.ins.empty() || n.ins.back()->mnemonic != "Ret" || n.ins.back()->operands.empty())
            return false;
        const uint32_t r = n.ins.back()->operands[0].u32;
        bool loadsUndef = false;
        for (size_t i = 0; i + 1 < n.ins.size(); i++) {
            const Instruction& in = *n.ins[i];
            if (in.mnemonic == "CompleteGenerator") continue;
            if (in.mnemonic != "LoadConstUndefined" || in.operands.empty() || in.operands[0].u32 != r)
                return false;
            loadsUndef = true;
        }
        return loadsUndef;
    }

    // Last resort (irreducible CFG, malformed ranges, extreme nesting): every
    // block in bytecode order with its jumps as comments. Unreadable, not wrong.
    std::string rawDump() {
        gaveUp_ = true;
        std::string out;
        for (const auto& n : nodes_) {
            if (n.ins.empty()) continue;
            out += indentStr(1) + "// unstructured region: B" + std::to_string(n.blockId) + "\n" +
                   statements(n, 1, 0);
        }
        return out;
    }

    const CFGData& cfg_;
    const DecompileContext& ctx_;
    const SrcLookup& src_;
    const bool isGenerator_;  // the body starts with StartGenerator (function*)

    std::vector<Node> nodes_;
    uint32_t entry_ = 0;
    std::vector<uint32_t> order_;             // reachable nodes in reverse postorder
    std::vector<uint32_t> rpo_, idom_;        // NO_BLOCK when unreachable
    std::vector<uint32_t> domIn_, domOut_;
    std::vector<Region> regions_;
    std::vector<int> innermost_;              // innermost region holding each node, or -1
    std::vector<int> catchOf_;                // region whose catch starts here, or -1
    std::vector<std::vector<size_t>> entries_;    // regions starting at each node, outermost first
    std::vector<Place> place_;
    std::vector<std::vector<uint32_t>> merges_;   // merge blocks emitted after each node
    bool ok_ = false;

    std::vector<uint32_t> emitted_;  // 1-based emission order, 0 = not emitted yet
    uint32_t emitCount_ = 0;
    std::vector<Scope> scopes_;
    std::set<uint32_t> noChain_;
    std::set<const Instruction*> forInLists_;    // GetPNameList of the loops in forIn_
    std::set<uint32_t> forIn_;                   // headers of loops written as for-in
    std::map<uint32_t, ForOf> forOf_;            // by header
    std::set<const Instruction*> dropped_;       // what the for-of loops do by themselves
    std::set<uint32_t>& notForOf_;               // offsets of headers not to write as for-of
    const BodyKind kind_;
    uint32_t setupYield_ = NO_BLOCK;             // node, see BodyKind
    bool& resumedWithFlag_;                      // each yield gives [value, returning]
    bool flagMissing_ = false;                   // ... and has to, but didn't in this attempt
    std::vector<std::pair<uint32_t, uint32_t>> closedOnReturn_;  // (resume node, iterator register)
    uint32_t badForOf_ = NO_BLOCK;               // the for-of that made the attempt fail
    bool gaveUp_ = false;
    bool plainForIn_ = false;                    // give up on for-in, keep the explicit key list
    bool chaining_ = true, failed_ = false, restart_ = false;
    int labels_ = 0, depth_ = 0;
};

} // namespace

std::string structureCFG(
    const CFGData& cfg,
    const std::vector<ExceptionHandlerInfo>& exceptionHandlers,
    const std::vector<SourceLocation>& srcLocs,
    const DecompileContext& ctx,
    BodyKind kind,
    bool* resumedWithFlag)
{
    if (cfg.blocks.empty()) return "";

    const SrcLookup srcLookup(srcLocs);
    std::set<uint32_t> notForOf;  // every failed attempt adds to it, or sets `flag`
    bool flag = false;
    while (true)
        if (auto out = Structurer(cfg, exceptionHandlers, ctx, srcLookup, kind, notForOf, flag).run()) {
            if (resumedWithFlag) *resumedWithFlag = flag;
            return *out;
        }
}

} // namespace hbc
