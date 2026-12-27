#include "decompiler/step_generator.h"

#include "analysis/dataflow.h"
#include "cfg/cfg.h"
#include "decompiler/local_facts.h"
#include "format/opcode_categories.h"
#include "hbc/format_version.h"
#include "util/slp.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>

namespace hbc {

namespace {

// Values of the hidden variables, from LowerGeneratorFunction.cpp.
constexpr int64_t SUSPENDED = 1, EXECUTING = 2, COMPLETED = 3;  // state of the generator
constexpr int64_t ACTION_THROW = 1, ACTION_RETURN = 2;          // the first argument of step()

struct GiveUp {};

bool isLong(std::string_view mn) { return mn.size() > 4 && mn.compare(mn.size() - 4, 4, "Long") == 0; }
std::string shortName(std::string_view mn) { return std::string(isLong(mn) ? mn.substr(0, mn.size() - 4) : mn); }

std::optional<int64_t> loadedInteger(const Instruction& i) {
    if (i.mnemonic == "LoadConstZero") return 0;
    if (i.mnemonic == "LoadConstUInt8" || i.mnemonic == "LoadConstInt") {
        const Operand& op = i.operands.at(1);
        return op.type == Operand::Type::Imm32 ? op.i32 : static_cast<int64_t>(op.u32);
    }
    return std::nullopt;
}

Operand regOp(uint32_t r) {
    Operand op{};
    op.type = Operand::Type::Reg32;
    op.u32 = r;
    return op;
}

// What is known about a register or a variable.
struct Known {
    enum Kind : uint8_t {
        Unset,        // never written: whatever another path gives it
        Constant,     // the integer `n`
        Hidden,       // the integer `n`, read from the hidden variable `slot`
        Bool,         // `n`, the result of a comparison with the action or a hidden variable
        Action,       // the action, after a yield
        FirstAction,  // the action of the first call: next
        Value,        // the value passed to next/return
        IsReturn,     // whether the action is `return`
        Environment,
    } kind = Unset;
    int64_t n = 0;
    uint32_t slot = 0;
    bool operator==(const Known& o) const { return kind == o.kind && n == o.n && slot == o.slot; }
};

struct State {
    std::map<uint32_t, Known> regs, slots;  // absent: anything
};

bool meet(std::map<uint32_t, Known>& into, const std::map<uint32_t, Known>& from) {
    bool changed = false;
    for (auto it = into.begin(); it != into.end();) {
        auto f = from.find(it->first);
        if (f == from.end()) { it = into.erase(it); changed = true; continue; }
        if (it->second.kind == Known::Unset && f->second.kind != Known::Unset) {
            it->second = f->second;
            changed = true;
        } else if (f->second.kind != Known::Unset && !(f->second == it->second)) {
            it = into.erase(it);
            changed = true;
            continue;
        }
        ++it;
    }
    return changed;
}

// How the generator object is made.
struct Creation {
    EnvKey env;
    std::vector<std::pair<uint32_t, std::vector<Instruction>>> inits;  // slot, code that computes it
    std::vector<uint32_t> hidden;  // the variables set to 0: next case, state, handler
};

std::optional<Creation> creationOf(const HBCFile& self, uint32_t step) {
    // Before anything slower: it starts by reading the state from its environment.
    const auto& body = self.disasm(step);
    if (std::none_of(body.begin(), body.begin() + static_cast<long>(std::min<size_t>(body.size(), 4)),
                     [](const Instruction& i) { return i.mnemonic == "GetParentEnvironment"; }))
        return std::nullopt;
    const auto env = self.captured_environment(step);
    const auto& funcs = self.functions();
    if (!env || env->function >= funcs.size() || env->function == step) return std::nullopt;
    const auto& code = self.disasm(env->function);
    if (std::none_of(code.begin(), code.end(), [&](const Instruction& i) {
            return isClosureOrGenerator(i.mnemonic) && !isClosureCreation(i.mnemonic) &&
                   i.operands.size() >= 3 && i.operands[2].u32 == step;
        })) return std::nullopt;

    std::map<uint32_t, uint32_t> stores;  // offset -> slot
    for (const auto& a : self.env_accesses(env->function)) {
        if (!a.resolved || !(a.env == *env)) continue;
        if (!a.isStore) return std::nullopt;
        stores[a.offset] = a.slot;
    }
    const FormatVersion* format = formatForVersion(self.version());
    const int64_t thisReg = static_cast<int64_t>(funcs[env->function].frameSize) - format->callerExtraRegisters() - 1;
    const int64_t innerThis = static_cast<int64_t>(funcs[step].frameSize) - format->callerExtraRegisters() - 1;
    Creation c{*env, {}, {}};
    std::map<uint32_t, std::vector<Instruction>> holds;  // register -> code that computes it
    for (const auto& i : code) {
        std::string_view mn = i.mnemonic;
        if (isClosureOrGenerator(mn) && !isClosureCreation(mn)) return c;
        if (!mn.empty() && mn[0] == 'J') return std::nullopt;
        if (auto s = stores.find(i.offset); s != stores.end()) {
            const auto value = holds.find(i.operands.at(2).u32);
            if (value == holds.end()) return std::nullopt;
            if (value->second.size() == 1 && loadedInteger(value->second[0]) == 0) c.hidden.push_back(s->second);
            else c.inits.push_back({s->second, value->second});
            continue;
        }
        std::optional<std::vector<Instruction>> made;
        if (loadedParam(i) || loadedInteger(i) || mn.rfind("ReifyArguments", 0) == 0 ||
            mn.rfind("CreateArguments", 0) == 0) {
            made = std::vector<Instruction>{i};
        } else if (isMove(mn)) {
            auto from = holds.find(i.operands.at(1).u32);
            if (from != holds.end()) made = from->second;
        } else if (isRestArgsCopy(i, format) && thisReg > 0 && innerThis > 0) {
            // Its argument goes where the body passes one.
            auto from = holds.find(static_cast<uint32_t>(thisReg - 1));
            if (from != holds.end() && from->second.size() == 1 && loadedInteger(from->second[0])) {
                Instruction arg = from->second[0];
                arg.operands[0] = regOp(static_cast<uint32_t>(innerThis - 1));
                made = std::vector<Instruction>{arg, i};
            }
        }
        for (uint32_t r : writtenRegisters(i)) holds.erase(r);
        if (made) holds[i.operands.at(0).u32] = *made;
    }
    return std::nullopt;
}

// A function body as a graph that can be rewritten, and what is done to it whatever
// it comes from.
class Body {
protected:
    Body(const HBCFile& self, uint32_t function)
        : self_(self), fi_(self.functions()[function]), format_(formatForVersion(self.version())),
          thisReg_(static_cast<int64_t>(fi_.frameSize) - format_->callerExtraRegisters() - 1),
          sent_(fi_.frameSize), returning_(fi_.frameSize + 1), nextOffset_(fi_.bytecodeSizeInBytes + 1) {}

    Instruction make(const std::string& mnemonic, std::vector<Operand> operands) {
        Instruction i{};
        i.offset = nextOffset_++;
        i.mnemonic = mnemonic;
        i.operands = std::move(operands);
        return i;
    }
    Instruction move(uint32_t to, uint32_t from) { return make("Mov", {regOp(to), regOp(from)}); }

    static bool endsInJump(const BasicBlock& bb) {
        return !bb.instructions.empty() && (bb.instructions.back().mnemonic[0] == 'J' ||
                                            isTableSwitch(bb.instructions.back().mnemonic));
    }

    // Can run before the body, or more than once, without anyone noticing, and
    // never throws.
    static bool harmless(const Instruction& i) {
        std::string_view m = i.mnemonic;
        return isMove(m) || m.rfind("LoadConst", 0) == 0 || m.rfind("LoadParam", 0) == 0 || isEnvLoad(m) ||
               isEnvStore(m) || m == "StrictEq" || m == "StrictNeq" || m == "GetGlobalObject" ||
               m == "GetBuiltinClosure" ||
               m == "GetParentEnvironment" || m == "GetEnvironment" || m == "GetClosureEnvironment" ||
               m == "Catch" || m == "SelectObject" || m == "ProfilePoint" || m == "Unreachable" || m == "NewObjectWithBuffer" ||
               m == "NewObjectWithBufferLong" || m.rfind("PutOwnBySlotIdx", 0) == 0;
    }

    static bool harmlessJump(const Instruction& i) {
        return i.mnemonic.rfind("Jmp", 0) == 0 || i.mnemonic.rfind("JStrict", 0) == 0 || isTableSwitch(i.mnemonic);
    }

    struct Out {
        std::vector<Instruction> code;
        std::vector<uint32_t> succ;   // indices in out_
        uint32_t handler = 0;         // the innermost `try` it is in, 0 for none
        bool pure = true;             // nothing in it throws: it fits in any `try`
        bool dead = false;
        std::vector<uint32_t> tries;  // the catches around it, inner first: indices in out_
    };

    std::vector<std::vector<uint32_t>> predecessors() const {
        std::vector<std::vector<uint32_t>> preds(out_.size());
        for (uint32_t b = 0; b < out_.size(); b++)
            if (!out_[b].dead)
                for (uint32_t s : out_[b].succ) preds[s].push_back(b);
        return preds;
    }

    static bool yields(const Out& o) { return !o.succ.empty() && !o.code.empty() && o.code.back().mnemonic == "Ret"; }

    std::vector<uint32_t> reads(const Instruction& i) const {
        std::vector<uint32_t> out;
        if (i.mnemonic == "ResumeGenerator") return out;
        if (i.mnemonic == "YieldStar") return {i.operands.at(2).u32};
        std::string_view mn = i.mnemonic;
        if (createsEnvironment(mn) || mn == "GetEnvironment" || mn == "GetParentEnvironment") return out;
        // Environments aren't kept in registers here: see run().
        const size_t env = isEnvStore(mn) ? 0 : isEnvLoad(mn) ? 1
                         : createsFunction(mn) ? capturedEnvOperand(mn) : SIZE_MAX;
        const bool writes = !writtenRegisters(i).empty();
        for (size_t k = writes ? 1 : 0; k < i.operands.size(); k++)
            if (k != env && isRegisterOperand(i.operands[k])) out.push_back(i.operands[k].u32);
        const FrameArgs args = frameArgs(i);
        for (uint32_t k = args.hasThis ? 0 : 1; args.used && k < args.count && k <= thisReg_; k++)
            out.push_back(static_cast<uint32_t>(thisReg_ - k));
        return out;
    }

    bool isRemovable(const Instruction& i) const {
        return constantAt_.count(i.offset) || isMove(i.mnemonic) || i.mnemonic.rfind("LoadConst", 0) == 0 || i.mnemonic == "GetGlobalObject" ||
               i.mnemonic == "GetBuiltinClosure" || i.mnemonic.rfind("LoadParam", 0) == 0 || i.mnemonic == "SelectObject" || i.mnemonic == "StrictEq" || i.mnemonic == "StrictNeq";
    }

    // A for-of whose iterator is a variable of the generator object copies it to a
    // register and back around IteratorNext:
    //     b = I; s = S; v = IteratorNext b, s; I = b    becomes    v = IteratorNext I, S; b = I
    // which is what a for-of outside a generator looks like.
    static void iterateInPlace(std::vector<Instruction>& code) {
        std::map<uint32_t, uint32_t> copyOf;
        for (size_t k = 0; k < code.size(); k++) {
            auto root = [&](uint32_t r) { auto it = copyOf.find(r); return it == copyOf.end() ? r : it->second; };
            if (code[k].mnemonic == "IteratorNext" && code[k].operands.size() >= 3) {
                const uint32_t iter = code[k].operands[1].u32, variable = root(iter);
                const auto back = variable == iter ? std::nullopt : copiedBack(code, k, iter, variable);
                if (back) {
                    Instruction copy = code[*back];
                    copy.operands[0] = regOp(iter);
                    copy.operands[1] = regOp(variable);
                    code[k].operands[2] = regOp(root(code[k].operands[2].u32));
                    code[k].operands[1] = regOp(variable);
                    code.erase(code.begin() + static_cast<long>(*back));
                    code.insert(code.begin() + static_cast<long>(k) + 1, copy);
                    readInstead(code, k + 2, iter, variable);
                }
            }
            followCopy(copyOf, code[k]);
        }
    }

    // Updates which register each one is a copy of.
    static void followCopy(std::map<uint32_t, uint32_t>& copyOf, const Instruction& i) {
        std::optional<uint32_t> from;
        if (isMove(i.mnemonic)) {
            from = i.operands.at(1).u32;
            if (auto it = copyOf.find(*from); it != copyOf.end()) from = it->second;
        }
        for (uint32_t w : writtenRegisters(i)) {
            copyOf.erase(w);
            for (auto it = copyOf.begin(); it != copyOf.end();) it = it->second == w ? copyOf.erase(it) : std::next(it);
        }
        if (from && *from != i.operands[0].u32) copyOf[i.operands[0].u32] = *from;
    }

    // Closes the iterator itself instead of a copy, which may come from another block.
    void closeInPlace() {
        auto closes = [](const Out& o) {
            return std::any_of(o.code.begin(), o.code.end(), [](const Instruction& i) { return i.mnemonic == "IteratorClose"; });
        };
        if (out_.empty() || std::none_of(out_.begin(), out_.end(), closes)) return;
        using Copies = std::map<uint32_t, uint32_t>;
        std::vector<std::optional<Copies>> in(out_.size());
        std::vector<uint32_t> work;
        auto enter = [&](uint32_t b, const Copies& copies) {
            if (!in[b]) in[b] = copies;
            else if (!intersectEqual(*in[b], copies)) return;
            work.push_back(b);
        };
        enter(0, {});
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            Copies copies = *in[b];
            for (const auto& i : out_[b].code) followCopy(copies, i);
            for (uint32_t s : out_[b].succ) enter(s, copies);
            for (uint32_t c : out_[b].tries) enter(c, {});  // from any point of the block
        }
        for (uint32_t b = 0; b < out_.size(); b++) {
            if (!in[b] || out_[b].dead) continue;
            for (Instruction& i : out_[b].code) {
                if (i.mnemonic == "IteratorClose")
                    if (auto it = in[b]->find(i.operands.at(0).u32); it != in[b]->end()) i.operands[0] = regOp(it->second);
                followCopy(*in[b], i);
            }
        }
    }

    // From `k` on, `r` is a copy of `variable`: the copies and the test that follow read
    // the latter.
    static void readInstead(std::vector<Instruction>& code, size_t k, uint32_t r, uint32_t variable) {
        std::set<uint32_t> holds{r};
        for (; k < code.size(); k++) {
            Instruction& i = code[k];
            const bool move = isMove(i.mnemonic);
            if (move || i.mnemonic == "StrictEq" || i.mnemonic.rfind("JStrict", 0) == 0)
                for (size_t n = 1; n < i.operands.size(); n++)
                    if (isRegisterOperand(i.operands[n]) && holds.count(i.operands[n].u32)) i.operands[n] = regOp(variable);
            const auto w = writtenRegisters(i);
            for (uint32_t x : w) {
                if (x == variable) return;
                holds.erase(x);
            }
            if (move && i.operands[1].u32 == variable) holds.insert(i.operands[0].u32);
        }
    }

    // Where `variable` gets back what the instruction at `k` left in `r`, if nothing
    // uses it or can throw before.
    static std::optional<size_t> copiedBack(const std::vector<Instruction>& code, size_t k, uint32_t r, uint32_t variable) {
        std::set<uint32_t> holds{r};
        for (size_t n = k + 1; n < code.size(); n++) {
            const Instruction& i = code[n];
            if (isMove(i.mnemonic)) {
                const uint32_t to = i.operands.at(0).u32, from = i.operands.at(1).u32;
                if (from == variable) return std::nullopt;
                if (to == variable) return holds.count(from) ? std::optional<size_t>(n) : std::nullopt;
                if (holds.count(from)) holds.insert(to);
                else holds.erase(to);
            } else if (i.mnemonic.rfind("LoadConst", 0) == 0) {
                if (i.operands.at(0).u32 == variable) return std::nullopt;
                holds.erase(i.operands[0].u32);
            } else {
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    // Drops the constants reloaded after a yield, then what nobody reads.
    void cleanUp() {
        for (Out& o : out_) iterateInPlace(o.code);
        closeInPlace();
        dropReloads();
        while (dropUnread()) {}
    }

    static bool isConstantLoad(const Instruction& i) {
        return i.mnemonic.rfind("LoadConst", 0) == 0 || i.mnemonic == "GetGlobalObject" ||
               i.mnemonic == "GetBuiltinClosure";
    }

    // Whether it gives the same value each time step() runs it.
    bool isReload(const Instruction& i) const { return isConstantLoad(i) || constantAt_.count(i.offset); }

    // The instruction whose result `r` holds before the one at `end`. With more than
    // 256 registers there are copies in between.
    static std::optional<size_t> madeAt(const std::vector<Instruction>& code, size_t end, uint32_t r) {
        for (size_t k = end; k-- > 0;) {
            const auto w = writtenRegisters(code[k]);
            if (std::find(w.begin(), w.end(), r) == w.end()) continue;
            if (!isMove(code[k].mnemonic)) return k;
            r = code[k].operands.at(1).u32;
        }
        return std::nullopt;
    }

    // Drops what can't be reached any more.
    void prune() {
        std::vector<bool> seen(out_.size(), false);
        std::vector<uint32_t> work{0};
        while (!work.empty()) {
            const uint32_t b = work.back();
            work.pop_back();
            if (seen[b]) continue;
            seen[b] = true;
            work.insert(work.end(), out_[b].succ.begin(), out_[b].succ.end());
            work.insert(work.end(), out_[b].tries.begin(), out_[b].tries.end());
        }
        for (uint32_t b = 0; b < out_.size(); b++)
            if (!seen[b]) { out_[b] = Out{}; out_[b].dead = true; }
    }

    // ---- yield* -------------------------------------------------------------
    // Hermes writes `yield* source` out (genYieldStarExpr in lib/IRGen/ESTreeIRGen-expr.cpp
    // of its source):
    //     start:   it = source[Symbol.iterator](); check it; next = it.next; received = undefined
    //     loop:    result = next.call(it, received); check it; if (result.done) goto exit
    //              yield the result as it is; goto resume
    //     resume:  received = what was sent; if (!returning) goto loop
    //              it.return, if any, is called: done, or yield again and goto resume
    //     catch around the yields: the same with it.throw
    //     exit:    the value is result.value
    // It becomes one instruction, `YieldStar value, returning, source`, and a branch
    // on `returning` to the code that runs then.

    bool calls(const Instruction& i, const char* builtin) const {
        return calledBuiltin(i, format_) == builtin;
    }
    bool readsProperty(const Instruction& i, const std::string& name) const {
        const auto& strings = self_.strings();
        return isGetById(i.mnemonic) && i.operands.size() >= 4 && i.operands[3].u32 < strings.size() &&
               strings[i.operands[3].u32] == name;
    }
    bool isDelegated(const Out& o) const {
        return yields(o) && std::any_of(o.code.begin(), o.code.end(), [&](const Instruction& i) {
            return calls(i, "HermesBuiltin.generatorSetDelegated") || i.mnemonic == "SetDelegated"; });
    }
    // The instruction before `before` that computes what `r` holds there.
    static size_t computedAt(const std::vector<Instruction>& code, size_t before, uint32_t r) {
        const auto k = madeAt(code, before, r);
        if (!k) throw GiveUp{};
        return *k;
    }
    // Past the blocks that only move values around.
    uint32_t skipMoves(uint32_t b) const {
        for (size_t steps = 0; steps < out_.size(); steps++) {
            const Out& o = out_[b];
            if (o.succ.size() != 1 || yields(o) || !std::all_of(o.code.begin(), o.code.end(), [](const Instruction& i) {
                    return harmless(i) || i.mnemonic[0] == 'J'; })) return b;
            b = o.succ[0];
        }
        return b;
    }
    // The register an instruction tests, before the copies made in its block.
    static uint32_t testedBy(const Out& o) {
        uint32_t r = o.code.back().operands.at(1).u32;
        for (size_t k = o.code.size() - 1; k-- > 0;)
            if (isMove(o.code[k].mnemonic) && o.code[k].operands[0].u32 == r) r = o.code[k].operands[1].u32;
        return r;
    }
    // Where a block goes when the register it tests is true, or false.
    static uint32_t branchOf(const Out& o, bool value) {
        if (o.succ.size() != 2 || o.code.empty()) throw GiveUp{};
        const std::string mn = shortName(o.code.back().mnemonic);
        if (mn != "JmpTrue" && mn != "JmpFalse") throw GiveUp{};
        return o.succ[(mn == "JmpTrue") == value ? 0 : 1];
    }
    // Replaces `result.value`, the first thing `b` computes, by the value of YieldStar.
    void takeValue(uint32_t b) {
        for (auto& i : out_[b].code) {
            if (readsProperty(i, "value")) { i = move(i.operands[0].u32, sent_); return; }
            // The optimizer can put in front an object made before.
            if (!harmless(i) && i.mnemonic != "NewObject" && i.mnemonic.rfind("NewArray", 0) != 0 &&
                i.mnemonic.rfind("CreateClosure", 0) != 0 && i.mnemonic.rfind("ReifyArguments", 0) != 0) break;
        }
        throw GiveUp{};
    }

    void foldYieldStars() {
        std::set<uint32_t> resumes;  // the yields of one `yield*` share it
        for (const Out& o : out_)
            if (!o.dead && isDelegated(o)) resumes.insert(o.succ.at(0));
        for (uint32_t r : resumes) foldYieldStar(r);
        prune();
        for (const Out& o : out_)
            if (!o.dead && isDelegated(o)) throw GiveUp{};
    }

    // A `finally` is written once per way out, and the optimizer moves what two copies
    // begin with above the branch between them. Puts the part of `yield*` back.
    void sinkIterator(uint32_t start, const std::vector<uint32_t>& preds) {
        auto isStart = [&](const Instruction& i) { return readsProperty(i, "iterator"); };
        if (std::any_of(out_[start].code.begin(), out_[start].code.end(), isStart) || preds.size() != 1) return;
        Out& above = out_[preds[0]];
        if (above.succ.size() != 2 || above.succ[0] == above.succ[1] || !harmlessJump(above.code.back())) return;
        const auto from = std::find_if(above.code.rbegin(), above.code.rend(), isStart);
        if (from == above.code.rend()) return;
        const auto all = predecessors();
        for (uint32_t s : above.succ)
            if (all[s].size() != 1 || out_[s].tries != above.tries) return;
        const std::vector<Instruction> moved(from.base() - 1, above.code.end() - 1);
        const auto tested = reads(above.code.back());
        for (const auto& i : moved)
            for (uint32_t r : writtenRegisters(i))
                if (std::find(tested.begin(), tested.end(), r) != tested.end()) return;
        above.code.erase(from.base() - 1, above.code.end() - 1);
        for (uint32_t s : above.succ) {
            Out& o = out_[s];
            for (size_t k = 0; k < moved.size(); k++) {
                Instruction i = moved[k];
                i.offset = nextOffset_++;
                o.code.insert(o.code.begin() + static_cast<long>(k), std::move(i));
            }
            o.pure &= above.pure;
        }
    }

    void foldYieldStar(uint32_t resume) {
        const Out& r = out_[resume];
        const auto resumption = std::find_if(r.code.begin(), r.code.end(), [](const Instruction& i) {
            return i.mnemonic == "ResumeGenerator"; });
        if (resumption == r.code.end() || r.succ.size() != 2 || testedBy(r) != resumption->operands[1].u32) throw GiveUp{};

        const uint32_t loop = skipMoves(branchOf(r, false));
        const uint32_t exit = branchOf(out_[loop], true);
        auto goesOn = [&](uint32_t b) {
            b = skipMoves(b);
            return isDelegated(out_[b]) && out_[b].succ[0] == resume;
        };
        auto checks = [&](uint32_t b) {
            return std::any_of(out_[b].code.begin(), out_[b].code.end(), [&](const Instruction& i) {
                return calls(i, "HermesBuiltin.ensureObject"); });
        };
        if (!checks(loop) || !goesOn(branchOf(out_[loop], false))) throw GiveUp{};

        // .return(): is there a method, and is the iterator done after it?
        const uint32_t returned = skipMoves(branchOf(r, true));
        const Out& method = out_[returned];
        const std::string test = method.succ.size() == 2 ? shortName(method.code.back().mnemonic) : "";
        if ((test != "JStrictEqual" && test != "JmpTrue") ||
            std::none_of(method.code.begin(), method.code.end(), [&](const Instruction& i) {
                return calls(i, "HermesBuiltin.getMethod"); })) throw GiveUp{};
        const uint32_t called = method.succ[1];
        if (!checks(called) || !goesOn(branchOf(out_[called], false))) throw GiveUp{};
        const uint32_t finished = branchOf(out_[called], true);

        std::optional<uint32_t> start;
        const auto preds = predecessors();
        for (uint32_t p : preds[loop]) {
            if (p == resume || (preds[p].size() == 1 && preds[p][0] == resume)) continue;
            if (start) throw GiveUp{};
            start = p;
        }
        if (!start || out_[*start].succ.size() != 1) throw GiveUp{};
        sinkIterator(*start, preds[*start]);
        auto& code = out_[*start].code;
        size_t check = code.size();
        while (check-- > 0 && !calls(code[check], "HermesBuiltin.ensureObject")) {}
        if (check >= code.size()) throw GiveUp{};
        size_t call = check;
        while (call-- > 0 && (code[call].mnemonic.rfind("Call", 0) != 0 || code[call].mnemonic.rfind("CallBuiltin", 0) == 0)) {}
        if (call >= code.size()) throw GiveUp{};
        const bool inFrame = code[call].mnemonic != "Call1";
        if (inFrame && code[call].mnemonic != "Call") throw GiveUp{};
        const uint32_t source = inFrame ? static_cast<uint32_t>(thisReg_) : code[call].operands.at(2).u32;
        const size_t function = computedAt(code, call, code[call].operands.at(1).u32);
        if (code[function].mnemonic != "GetByVal") throw GiveUp{};
        const size_t key = computedAt(code, function, code[function].operands.at(2).u32);
        if (!readsProperty(code[key], "iterator")) throw GiveUp{};
        size_t next = check;
        while (next < code.size() && !readsProperty(code[next], "next")) next++;
        if (next == code.size()) throw GiveUp{};
        std::set<size_t> gone{function, key, check, next};
        // `Symbol` may come from a register loaded earlier.
        for (size_t k = key; k-- > 0;) {
            const auto w = writtenRegisters(code[k]);
            if (std::find(w.begin(), w.end(), code[key].operands.at(1).u32) == w.end()) continue;
            if (readsProperty(code[k], "Symbol")) gone.insert(k);
            break;
        }
        code[call] = make("YieldStar", {regOp(sent_), regOp(returning_), regOp(source)});
        if (!code.empty() && code.back().mnemonic[0] == 'J') code.pop_back();
        for (auto it = gone.rbegin(); it != gone.rend(); ++it) code.erase(code.begin() + static_cast<long>(*it));
        Operand address{};
        address.type = Operand::Type::Addr32;
        code.push_back(make("JmpTrue", {address, regOp(returning_)}));
        takeValue(exit);
        if (finished != exit) takeValue(finished);
        out_[*start].succ = {finished, exit};
        out_[*start].pure = false;
    }
    void dropReloads() {
        using Held = std::map<uint32_t, uint32_t>;  // register -> offset of the load it holds
        std::vector<std::optional<Held>> in(out_.size());
        std::set<uint32_t> work;
        auto reachHeld = [&](uint32_t b, const Held& h) {
            if (!in[b]) { in[b] = h; work.insert(b); }
            else if (intersectEqual(*in[b], h)) work.insert(b);
        };
        auto step = [&](Held& h, const Instruction& i) {
            for (uint32_t r : writtenRegisters(i)) h.erase(r);
            if (isReload(i)) h[i.operands.at(0).u32] = i.offset;
        };
        reachHeld(0, {});
        while (!work.empty()) {
            const uint32_t b = *work.begin();
            work.erase(work.begin());
            Held h = *in[b];
            const auto& handlers = out_[b].tries;
            auto toHandler = [&] { if (!handlers.empty()) reachHeld(handlers[0], h); };
            toHandler();
            for (const auto& i : out_[b].code) { step(h, i); toHandler(); }
            for (uint32_t s : out_[b].succ) reachHeld(s, h);
        }
        for (uint32_t b = 0; b < out_.size(); b++) {
            if (!in[b]) continue;
            Held h = *in[b];
            std::vector<Instruction> kept;
            for (const auto& i : out_[b].code) {
                auto it = isReload(i) ? h.find(i.operands.at(0).u32) : h.end();
                if (it != h.end() && it->second == i.offset) continue;
                step(h, i);
                kept.push_back(i);
            }
            out_[b].code = std::move(kept);
        }
    }

    // The registers read before being written from the start of each block on.
    std::vector<std::set<uint32_t>> liveness() const {
        std::vector<std::set<uint32_t>> live(out_.size());
        for (bool changed = true; changed;) {
            changed = false;
            for (uint32_t b = static_cast<uint32_t>(out_.size()); b-- > 0;) {
                if (out_[b].dead) continue;
                std::set<uint32_t> now = liveOut(b, live);
                const auto& handlers = out_[b].tries;
                for (size_t k = out_[b].code.size(); k-- > 0;) back(now, out_[b].code[k], handlers, live);
                if (now.size() != live[b].size()) { live[b] = std::move(now); changed = true; }
            }
        }
        return live;
    }

    std::set<uint32_t> liveOut(uint32_t b, const std::vector<std::set<uint32_t>>& live) const {
        std::set<uint32_t> now;
        for (uint32_t s : out_[b].succ) now.insert(live[s].begin(), live[s].end());
        return now;
    }

    void back(std::set<uint32_t>& now, const Instruction& i, const std::vector<uint32_t>& handlers,
              const std::vector<std::set<uint32_t>>& live) const {
        for (uint32_t r : writtenRegisters(i)) now.erase(r);
        if (!handlers.empty()) {
            const auto& h = live[handlers[0]];
            now.insert(h.begin(), h.end());
        }
        for (uint32_t r : reads(i)) now.insert(r);
    }

    bool dropUnread() {
        const auto live = liveness();
        bool dropped = false;
        for (uint32_t b = 0; b < out_.size(); b++) {
            if (out_[b].dead) continue;
            std::set<uint32_t> now = liveOut(b, live);
            const auto& handlers = out_[b].tries;
            auto& code = out_[b].code;
            for (size_t k = code.size(); k-- > 0;) {
                if (isRemovable(code[k]) && !now.count(code[k].operands.at(0).u32)) {
                    code.erase(code.begin() + static_cast<long>(k));
                    dropped = true;
                } else {
                    back(now, code[k], handlers, live);
                }
            }
        }
        return dropped;
    }

    // `sent = yield x; r = sent;` with no other use of `sent` is `r = yield x;`.
    void nameSentValues() {
        dropReloads();
        while (dropUnread()) {}
        const auto live = liveness();
        for (uint32_t b = 0; b < out_.size(); b++) {
            auto& code = out_[b].code;
            if (code.empty() || code[0].mnemonic != "ResumeGenerator" || code[0].operands[0].u32 != sent_) continue;
            const auto& handlers = out_[b].tries;
            if (!handlers.empty() && live[handlers[0]].count(sent_)) continue;
            size_t copy = 0;
            for (size_t k = 1; k < code.size() && !copy; k++)
                if (isMove(code[k].mnemonic) && code[k].operands[1].u32 == sent_) copy = k;
            if (!copy) continue;
            const uint32_t to = code[copy].operands[0].u32;
            bool alone = !liveOut(b, live).count(sent_);
            for (size_t k = 1; k < code.size(); k++) {
                if (k == copy) continue;
                const auto r = reads(code[k]);
                const auto w = writtenRegisters(code[k]);
                alone &= std::find(r.begin(), r.end(), sent_) == r.end();
                if (k < copy)
                    alone &= std::find(r.begin(), r.end(), to) == r.end() &&
                             std::find(w.begin(), w.end(), to) == w.end();
            }
            if (!alone || (!handlers.empty() && live[handlers[0]].count(to))) continue;
            code[0].operands[0] = regOp(to);
            code.erase(code.begin() + static_cast<long>(copy));
        }
    }

    // ---- Result -------------------------------------------------------------

    StepGenerator layOut() {
        // Reverse postorder, so that the blocks read in the order they run.
        std::vector<uint32_t> order;
        std::vector<uint8_t> seen(out_.size(), 0);
        std::vector<std::pair<uint32_t, size_t>> stack{{0, 0}};
        auto next = [&](uint32_t b) {
            std::vector<uint32_t> all;
            const auto& handlers = out_[b].tries;
            if (!handlers.empty()) all.push_back(handlers[0]);
            all.insert(all.end(), out_[b].succ.begin(), out_[b].succ.end());
            return all;
        };
        seen[0] = 1;
        while (!stack.empty()) {
            auto& [b, k] = stack.back();
            const auto all = next(b);
            if (k == all.size()) { order.push_back(b); stack.pop_back(); continue; }
            const uint32_t s = all[k++];
            if (!seen[s]) { seen[s] = 1; stack.push_back({s, 0}); }
        }
        std::reverse(order.begin(), order.end());

        StepGenerator g;
        std::map<uint32_t, uint32_t> idOf;
        for (uint32_t b : order) {
            BasicBlock bb;
            bb.id = idOf[b] = static_cast<uint32_t>(g.cfg.blocks.size());
            bb.startOffset = nextOffset_;
            bb.endOffset = nextOffset_ += 2;
            bb.instructions = out_[b].code;
            if (!bb.instructions.empty() && bb.instructions.back().mnemonic[0] == 'J' && out_[b].succ.size() < 2)
                bb.instructions.pop_back();
            g.instrs.insert(g.instrs.end(), bb.instructions.begin(), bb.instructions.end());
            g.cfg.blocks.push_back(std::move(bb));
        }
        auto addEdge = [&](uint32_t from, uint32_t to, EdgeKind kind) {
            g.cfg.blocks[from].successors.push_back({to, kind});
            g.cfg.blocks[to].predecessors.push_back(from);
        };
        // One per `try`, by its catch. The more there are around it, the further in it is.
        std::map<uint32_t, size_t> depth;
        for (uint32_t b : order)
            for (size_t k = 0; k < out_[b].tries.size(); k++) {
                size_t& d = depth[out_[b].tries[k]];
                d = std::max(d, out_[b].tries.size() - k);
            }
        std::vector<std::pair<size_t, uint32_t>> tries;
        for (const auto& [c, d] : depth) tries.push_back({d, c});
        std::stable_sort(tries.begin(), tries.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (uint32_t b : order) {
            const uint32_t id = idOf[b];
            const auto& succ = out_[b].succ;
            const bool jumps = succ.size() == 2 && !isTableSwitch(out_[b].code.back().mnemonic);
            for (size_t k = 0; k < succ.size(); k++)
                addEdge(id, idOf.at(succ[k]),
                        yields(out_[b]) ? EdgeKind::GeneratorResume
                        : jumps ? (k ? EdgeKind::CondFallThru : EdgeKind::CondTaken)
                        : succ.size() == 1 ? EdgeKind::Jump
                                           : (k ? EdgeKind::SwitchCase : EdgeKind::SwitchDefault));
        }
        for (const auto& [d, h] : tries) {
            (void)d;
            const uint32_t target = idOf.at(h);
            for (uint32_t b : order) {
                const auto& handlers = out_[b].tries;
                if (std::find(handlers.begin(), handlers.end(), h) == handlers.end()) continue;
                const BasicBlock& bb = g.cfg.blocks[idOf[b]];
                g.handlers.push_back({bb.startOffset, bb.endOffset, g.cfg.blocks[target].startOffset});
                addEdge(idOf[b], target, EdgeKind::ExceptionHandler);
            }
        }
        g.cfg.entryId = 0;
        markLoops(g.cfg);
        return g;
    }

    const HBCFile& self_;
    const FunctionInfo& fi_;
    const FormatVersion* format_;
    const int64_t thisReg_;
    const uint32_t sent_, returning_;        // registers for the two results of a yield
    uint32_t nextOffset_;
    std::vector<Out> out_;                   // the first is the entry
    std::set<uint32_t> constantAt_;          // offsets of instructions known to compute a constant
};

class Rebuilder : private Body {
public:
    Rebuilder(const HBCFile& self, uint32_t step, Creation creation)
        : Body(self, step), step_(step), made_(std::move(creation)), instrs_(self.disasm(step)),
          cfg_(buildCFG(instrs_, fi_.bytecodeSizeInBytes, self.version(), fi_.exceptionHandlers)) {}

    StepGenerator run() {
        prepare();
        propagate();
        emitAll();
        mergeBlocks();
        for (Out& o : out_)
            for (uint32_t h : chain(o.handler)) o.tries.push_back(handlerOut_.at(h));
        prune();
        foldYieldStars();
        nameSentValues();
        cleanUp();
        return layOut();
    }

private:
    // ---- What the function looks like ---------------------------------------

    void prepare() {
        for (const auto& a : self_.env_accesses(step_)) {
            if (!a.resolved || !(a.env == made_.env)) continue;
            slotAt_[a.offset] = a.slot;
            initial_.slots.emplace(a.slot, Known{});
        }
        for (const auto& h : fi_.exceptionHandlers)
            if (h.target != fi_.exceptionHandlers.front().target) throw GiveUp{};
        for (const auto& bb : cfg_.blocks) {
            if (!fi_.exceptionHandlers.empty() && bb.startOffset == fi_.exceptionHandlers.front().target)
                handler_ = bb.id;
        }
        // The state is the first variable read; the next case is set before it,
        // the handler after it. The ones never read may be missing.
        std::optional<uint32_t> first;
        for (const auto& i : cfg_.blocks.at(cfg_.entryId).instructions)
            if (auto s = slotAt_.find(i.offset); s != slotAt_.end() && !first) first = s->second;
        auto pos = first ? std::find(made_.hidden.begin(), made_.hidden.end(), *first) : made_.hidden.end();
        if (pos == made_.hidden.end()) throw GiveUp{};
        state_ = *first;
        if (pos - made_.hidden.begin() > 1 || made_.hidden.end() - pos > 2) throw GiveUp{};
        if (pos != made_.hidden.begin()) next_ = *(pos - 1);
        if (pos + 1 != made_.hidden.end()) handlerSlot_ = *(pos + 1);
        for (uint32_t s : made_.hidden) initial_.slots[s] = {Known::Hidden, 0, s};
        for (const auto& [slot, code] : made_.inits)
            if (auto s = initial_.slots.find(slot); s != initial_.slots.end()) initial_.slots.erase(s);

        // The objects { value, done } that step() returns.
        std::unordered_map<uint32_t, InstrAnnot> annots;
        annotateObjectLiterals(self_, cfg_, annots);
        for (const auto& [offset, a] : annots)
            if (a.literal && a.literal->count == 2)
                if (auto values = decodeSLP(self_.obj_value_buffer(), a.literal->values, 2, format_->literalTag6IsUndefined()))
                    results_[offset] = *values;
    }

    bool isHidden(uint32_t slot) const {
        return slot == state_ || slot == next_ || slot == handlerSlot_;
    }

    uint32_t slotRegister(uint32_t slot) {
        auto [it, added] = slotRegs_.emplace(slot, 0);
        if (added) it->second = fi_.frameSize + 1 + static_cast<uint32_t>(slotRegs_.size());
        return it->second;
    }

    static Known get(const std::map<uint32_t, Known>& m, uint32_t k, bool& known) {
        auto it = m.find(k);
        known = it != m.end() && it->second.kind != Known::Unset;
        return known ? it->second : Known{};
    }

    // `a === b`, where it is about the action or a hidden variable.
    struct Verdict {
        enum Kind : uint8_t { Open, False, True, IsReturn } kind = Open;
        bool onNext = false;  // it depends on the next case
    };
    Verdict equal(const State& st, uint32_t a, uint32_t b, bool dispatching) const {
        bool ka, kb;
        Known x = get(st.regs, a, ka), y = get(st.regs, b, kb);
        if (!ka || !kb) return {};
        auto special = [](const Known& k) {
            return k.kind == Known::Hidden || k.kind == Known::Action || k.kind == Known::FirstAction;
        };
        if (!special(x)) std::swap(x, y);
        const bool plain = y.kind == Known::Constant || y.kind == Known::Hidden;
        if (!plain) return {};
        if (x.kind == Known::Action) {
            if (y.n == ACTION_THROW) return {Verdict::False};  // `yield` throws by itself
            if (y.n == ACTION_RETURN) return {Verdict::IsReturn};
            return {};
        }
        if (x.kind == Known::FirstAction) return {y.n == 0 ? Verdict::True : Verdict::False};
        if (x.kind == Known::Hidden || (dispatching && x.kind == Known::Constant)) {
            const bool onNext = next_ && ((x.kind == Known::Hidden && x.slot == *next_) ||
                                          (y.kind == Known::Hidden && y.slot == *next_));
            return {x.n == y.n ? Verdict::True : Verdict::False, onNext};
        }
        return {};
    }

    // ---- One instruction ----------------------------------------------------

    // Applies `i` to `st`, and writes what is left of it to `out`.
    void run(const Instruction& i, State& st, bool dispatching, std::vector<Instruction>* out) {
        std::string_view mn = i.mnemonic;
        const auto& op = i.operands;
        auto emit = [&](Instruction x) { if (out) out->push_back(std::move(x)); };
        auto set = [&](uint32_t r, std::optional<Known> k) {
            if (k) st.regs[r] = *k; else st.regs.erase(r);
        };
        if (const auto p = loadedParam(i)) {
            if (*p == 1) return set(op[0].u32, action_);
            if (*p != 2) throw GiveUp{};
            const bool first = action_.kind == Known::FirstAction;
            set(op[0].u32, first ? std::optional<Known>() : Known{Known::Value});
            return emit(first ? make("LoadConstUndefined", {op[0]}) : move(op[0].u32, sent_));
        }
        if (auto at = slotAt_.find(i.offset); at != slotAt_.end()) {
            const uint32_t slot = at->second;
            bool known;
            if (isEnvStore(mn)) {
                const uint32_t r = op.at(2).u32;
                Known k = get(st.regs, r, known);
                if (isHidden(slot)) {
                    if (!known || (k.kind != Known::Constant && k.kind != Known::Hidden)) throw GiveUp{};
                    st.slots[slot] = {Known::Hidden, k.n, slot};
                    return;
                }
                if (known) st.slots[slot] = k; else st.slots.erase(slot);
                if (!known || k.kind != Known::Environment) emit(move(slotRegister(slot), r));
                return;
            }
            if (!isEnvLoad(mn)) throw GiveUp{};
            const uint32_t r = op.at(0).u32;
            Known k = get(st.slots, slot, known);
            if (isHidden(slot)) {
                if (!known) throw GiveUp{};
                return set(r, k);
            }
            set(r, known ? std::optional<Known>(k) : std::nullopt);
            if (known && k.kind == Known::Environment) return;
            if (known && k.kind == Known::IsReturn) return emit(move(r, returning_));
            if (known && k.kind == Known::Value) return emit(move(r, sent_));
            return emit(move(r, slotRegister(slot)));
        }
        if (isMove(mn)) {
            bool known;
            Known k = get(st.regs, op.at(1).u32, known);
            set(op[0].u32, known ? std::optional<Known>(k) : std::nullopt);
            if (known && (k.kind == Known::Environment || k.kind == Known::Hidden ||
                          k.kind == Known::Action || k.kind == Known::FirstAction)) return;
            return emit(i);
        }
        if (const auto n = loadedInteger(i)) {
            set(op[0].u32, Known{Known::Constant, *n});
            return emit(i);
        }
        if (mn == "StrictEq" || mn == "Eq" || mn == "StrictNeq" || mn == "Neq") {
            const Verdict v = equal(st, op.at(1).u32, op.at(2).u32, dispatching);
            const bool negated = mn == "StrictNeq" || mn == "Neq";
            if (v.kind == Verdict::IsReturn && !negated) {
                set(op[0].u32, Known{Known::IsReturn});
                return emit(move(op[0].u32, returning_));
            }
            if (v.kind == Verdict::True || v.kind == Verdict::False) {
                const bool value = (v.kind == Verdict::True) != negated;
                set(op[0].u32, Known{Known::Bool, value, v.onNext ? 1u : 0u});
                return emit(make(value ? "LoadConstTrue" : "LoadConstFalse", {op[0]}));
            }
            if (v.kind != Verdict::Open) throw GiveUp{};
        }
        const bool makesEnv = createsEnvironment(mn) || mn == "GetParentEnvironment" || mn == "GetEnvironment" ||
                              mn == "ResolveEnvironment" || mn == "GetClosureEnvironment";
        checkReads(i, st);
        for (uint32_t r : writtenRegisters(i)) set(r, std::nullopt);
        if (makesEnv) set(op.at(0).u32, Known{Known::Environment});
        emit(i);
    }

    // No code computes the action and the hidden variables any more: `i` must not
    // need them.
    void checkReads(const Instruction& i, const State& st) const {
        for (uint32_t r : reads(i)) {
            auto k = st.regs.find(r);
            if (k != st.regs.end() && (k->second.kind == Known::Hidden || k->second.kind == Known::Action ||
                                       k->second.kind == Known::FirstAction)) throw GiveUp{};
        }
    }

    // ---- Branches -----------------------------------------------------------

    static std::vector<uint32_t> successors(const BasicBlock& bb) {
        std::vector<uint32_t> out;  // {taken, fall-through}, {default, cases...}
        for (const auto& e : bb.successors)
            if (e.kind != EdgeKind::ExceptionHandler) out.push_back(e.targetId);
        return out;
    }

    struct Decision {
        std::optional<size_t> taken;  // index in successors(), if known
        bool onReturn = false;        // successor 0 is taken when returning
        bool unlessReturn = false;    // ... when not
        bool onNext = false;
    };
    Decision decide(const BasicBlock& bb, const State& st, bool dispatching) const {
        const auto succ = successors(bb);
        if (succ.size() < 2) return {succ.empty() ? std::nullopt : std::optional<size_t>(0)};
        const Instruction& i = bb.instructions.back();
        const std::string mn = shortName(i.mnemonic);
        bool known;
        if (isTableSwitch(i.mnemonic)) {
            const Known k = get(st.regs, i.operands.at(0).u32, known);
            if (!known || k.kind != Known::Hidden || i.mnemonic == "StringSwitchImm") return {};
            const int64_t low = i.operands.at(3).u32;
            const bool inside = k.n >= low && k.n - low < static_cast<int64_t>(i.switchTargets.size());
            return {inside ? static_cast<size_t>(k.n - low) + 1 : 0, false, false, next_ && k.slot == *next_};
        }
        Verdict v;
        bool negated = false;
        if (mn == "JmpTrue" || mn == "JmpFalse") {
            const Known k = get(st.regs, i.operands.at(1).u32, known);
            negated = mn == "JmpFalse";
            if (known && k.kind == Known::Bool) v = {k.n ? Verdict::True : Verdict::False, k.slot == 1};
            else if (known && k.kind == Known::IsReturn) v = {Verdict::IsReturn};
        } else if (mn == "JStrictEqual" || mn == "JEqual" || mn == "JStrictNotEqual" || mn == "JNotEqual") {
            negated = mn.find("Not") != std::string::npos;
            v = equal(st, i.operands.at(1).u32, i.operands.at(2).u32, dispatching);
        }
        Decision d;
        d.onNext = v.onNext;
        if (v.kind == Verdict::IsReturn) (negated ? d.unlessReturn : d.onReturn) = true;
        else if (v.kind != Verdict::Open) d.taken = (v.kind == Verdict::True) != negated ? 0 : 1;
        return d;
    }

    // ---- Nodes of the rebuilt graph -----------------------------------------
    // User nodes are blocks of the function. The others stand for the way from the
    // start of step(), or from its handler, to a user block, for one value of the
    // hidden variables.

    enum Kind : uint8_t { Start, Resume, Catch, User };
    using NodeId = std::pair<Kind, uint32_t>;  // Resume: next case, Catch: handler, User: block

    bool returnsFrom(uint32_t offset) const {
        return std::any_of(fi_.exceptionHandlers.begin(), fi_.exceptionHandlers.end(),
                           [&](const auto& h) { return offset >= h.start && offset < h.end; });
    }

    // Follows the hidden variables from `block` to the user block they lead to, or
    // NO_TARGET if the exception is thrown again.
    static constexpr uint32_t NO_TARGET = UINT32_MAX;
    uint32_t follow(uint32_t block, State& st, std::vector<Instruction>* out) {
        std::set<uint32_t> constants;  // registers
        for (size_t steps = 0; steps <= cfg_.blocks.size(); steps++) {
            const BasicBlock& bb = cfg_.blocks.at(block);
            State after = st;
            std::vector<Instruction> code;
            const size_t count = bb.instructions.size() - (endsInJump(bb) ? 1 : 0);
            if (bb.instructions.empty()) throw GiveUp{};
            bool inside = isExecuting(st);  // may be user code
            for (size_t k = 0; k < count; k++) {
                std::string_view mn = bb.instructions[k].mnemonic;
                if (inside && (mn == "Throw" || mn == "Ret")) return block;
                if (mn == "Throw") return NO_TARGET;
                const Instruction& i = bb.instructions[k];
                const bool constant = isConstantLoad(i) || computesConstant(i, constants);
                if (!inside && !harmless(i) && !constant) throw GiveUp{};
                for (uint32_t r : writtenRegisters(i)) constants.erase(r);
                if (constant) {
                    constants.insert(i.operands.at(0).u32);
                    constantAt_.insert(i.offset);
                }
                run(i, after, true, &code);
                inside |= isExecuting(after);
            }
            const Decision d = decide(bb, after, true);
            // Past the switch, or where it would be if it had a single case.
            if (inside && !d.onNext) return block;
            if (!d.taken) throw GiveUp{};
            if (id_ == Start && out && !inside)
                std::copy_if(code.begin(), code.end(), std::back_inserter(prologue_),
                             [&](const Instruction& i) { return isReload(i); });
            st = after;
            if (out) out->insert(out->end(), code.begin(), code.end());
            block = successors(bb)[*d.taken];
        }
        throw GiveUp{};
    }

    bool isExecuting(const State& st) const {
        auto it = st.slots.find(state_);
        return it != st.slots.end() && it->second.n == EXECUTING;
    }

    struct Exit {
        enum Kind : uint8_t { None, Yield, Return } kind = None;
        uint32_t next = 0;
        bool delegated = false;  // `yield*`: the object is what the inner iterator returned
    };

    // Which kind of `return { value, done }` a block ends in.
    Exit exitOf(const BasicBlock& bb, const State& st) const {
        if (bb.instructions.empty() || bb.instructions.back().mnemonic != "Ret") return {};
        const auto made = madeAt(bb.instructions, bb.instructions.size(), bb.instructions.back().operands.at(0).u32);
        const Instruction* object = made ? &bb.instructions[*made] : nullptr;
        auto result = object ? results_.find(object->offset) : results_.end();
        auto s = st.slots.find(state_);
        const bool delegated = result == results_.end();
        if (s == st.slots.end() || s->second.kind != Known::Hidden) throw GiveUp{};
        const SLPTag done = delegated ? SLPTag::False : result->second[1].tag;
        if (s->second.n == COMPLETED && done == SLPTag::True) return {Exit::Return};
        auto next = next_ ? st.slots.find(*next_) : st.slots.end();
        if (s->second.n != SUSPENDED || done != SLPTag::False || next == st.slots.end()) throw GiveUp{};
        return {Exit::Yield, static_cast<uint32_t>(next->second.n), delegated};
    }

    // Not known where code from inside and outside a `try` meets, up to the next
    // change: nothing can throw there.
    static constexpr uint32_t ANY_HANDLER = UINT32_MAX;
    uint32_t handlerOrAny(const State& st) const {
        if (!handlerSlot_) return 0;
        auto it = st.slots.find(*handlerSlot_);
        return it == st.slots.end() || it->second.kind != Known::Hidden ? ANY_HANDLER
                                                                        : static_cast<uint32_t>(it->second.n);
    }

    uint32_t handlerIn(const State& st) const {
        const uint32_t h = handlerOrAny(st);
        if (h == ANY_HANDLER) throw GiveUp{};
        return h;
    }

    // The state at the end of a Start, Resume or Catch node, and its user block.
    uint32_t enter(NodeId id, State& st, std::vector<Instruction>* out) {
        id_ = id.first;
        action_ = {id.first == Start ? Known::FirstAction : Known::Action};
        if (id.first == Catch) {
            if (!handler_) return NO_TARGET;
            st.slots[state_] = {Known::Hidden, 0, state_};
            return follow(*handler_, st, out);
        }
        return follow(cfg_.entryId, st, out);
    }

    // ---- Fixpoint -----------------------------------------------------------

    void reach(NodeId id, const State& st) {
        auto [it, added] = in_.emplace(id, st);
        const bool regs = !added && meet(it->second.regs, st.regs);
        const bool slots = !added && meet(it->second.slots, st.slots);
        if (added || regs || slots) work_.insert(id);
    }

    void propagate() {
        reach({Start, 0}, initial_);
        while (!work_.empty()) {
            const NodeId id = *work_.begin();
            work_.erase(work_.begin());
            State st = in_.at(id);
            if (id.first != User) {
                const uint32_t target = enter(id, st, nullptr);
                if (target != NO_TARGET) reach({User, target}, st);
                // The caller can throw where the generator is suspended.
                if (id.first == Resume)
                    if (const uint32_t h = handlerIn(st)) reach({Catch, h}, st);
                continue;
            }
            const BasicBlock& bb = cfg_.blocks.at(id.second);
            action_ = {Known::Action};
            const size_t count = bb.instructions.size() - (endsInJump(bb) ? 1 : 0);
            auto throws = [&](const Instruction& i) {
                if (!harmless(i) && returnsFrom(i.offset))
                    if (const uint32_t h = handlerIn(st)) reach({Catch, h}, st);
            };
            for (size_t k = 0; k < count; k++) {
                throws(bb.instructions[k]);
                run(bb.instructions[k], st, false, nullptr);
            }
            if (count < bb.instructions.size() && !harmlessJump(bb.instructions.back())) throws(bb.instructions.back());
            const Exit exit = exitOf(bb, st);
            if (exit.kind == Exit::Yield) {
                st.regs.clear();
                for (auto it = st.slots.begin(); it != st.slots.end();)
                    it = it->second.kind == Known::Value || it->second.kind == Known::IsReturn ? st.slots.erase(it)
                                                                                              : std::next(it);
                reach({Resume, exit.next}, st);
            }
            const auto succ = successors(bb);
            const Decision d = decide(bb, st, false);
            for (size_t k = 0; k < succ.size(); k++)
                if (!d.taken || *d.taken == k) reach({User, succ[k]}, st);
        }
    }

    // ---- Output blocks ------------------------------------------------------

    uint32_t outOf(NodeId id) {
        auto it = outAt_.find(id);
        if (it != outAt_.end()) return it->second;
        const uint32_t n = static_cast<uint32_t>(out_.size());
        outAt_[id] = n;
        out_.emplace_back();
        pending_.push_back(id);
        return n;
    }

    void emitAll() {
        outOf({Start, 0});
        while (!pending_.empty()) {
            const NodeId id = pending_.back();
            pending_.pop_back();
            const uint32_t n = outAt_.at(id);
            State st = in_.at(id);
            if (id.first == User) emitUser(n, cfg_.blocks.at(id.second), st);
            else emitEntry(n, id, st);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (Out& o : out_)
                if (o.handler == ANY_HANDLER && !o.succ.empty() && out_[o.succ[0]].handler != ANY_HANDLER) {
                    o.handler = out_[o.succ[0]].handler;
                    changed = true;
                }
        }
        for (Out& o : out_)
            if (o.handler == ANY_HANDLER) o.handler = 0;
        // Where `catch` is entered the handler is still the one that caught: up to
        // the next change, nothing throws, and the code belongs outside.
        for (const auto& [handler, target] : catchTarget_) {
            Out& o = out_[target];
            if (o.handler != handler) { parent_[handler] = o.handler; continue; }
            if (!o.pure || o.succ.size() != 1) throw GiveUp{};
            parent_[handler] = o.handler = out_[o.succ[0]].handler;
            if (o.handler == handler) throw GiveUp{};
        }
        for (const auto& [handler, target] : catchTarget_) {
            (void)target;
            out_[outAt_.at({Catch, handler})].handler = parent_.at(handler);
            chain(handler);
        }
    }

    void emitEntry(uint32_t n, NodeId id, State& st) {
        std::vector<Instruction> code;
        const uint32_t handler = handlerIn(st);
        if (id.first == Start) {
            code.push_back(make("StartGenerator", {}));
            for (const auto& [slot, init] : made_.inits) {
                if (!initialUsed(slot)) continue;
                for (Instruction i : init) {
                    i.offset = nextOffset_++;
                    code.push_back(std::move(i));
                }
                code.back().operands.at(0) = regOp(slotRegister(slot));
            }
        } else if (id.first == Resume) {
            code.push_back(make("ResumeGenerator", {regOp(sent_), regOp(returning_)}));
        }
        const uint32_t target = enter(id, st, &code);
        if (target == NO_TARGET) throw GiveUp{};  // see caught()
        if (id.first == Catch) {
            // step() has loaded these again when the caller throws at a yield. The
            // handler reads no other register: it can be entered from anywhere.
            if (code.empty() || code[0].mnemonic != "Catch") throw GiveUp{};
            std::vector<Instruction> loads;
            for (const auto& i : prologue_)
                if (i.operands.at(0).u32 != code[0].operands.at(0).u32) loads.push_back(i);
            code.insert(code.begin() + 1, loads.begin(), loads.end());
        }
        if (id.first == Resume) {
            out_[n].pure = false;
            if (caught(handler)) {
                const uint32_t c = outOf({Catch, handler});
                handlerOut_[handler] = c;
            }
        }
        const uint32_t t = outOf({User, target});
        out_[n].code = std::move(code);
        out_[n].succ = {t};
        out_[n].handler = handler;
        if (id.first == Catch) catchTarget_[id.second] = t;
    }

    bool initialUsed(uint32_t slot) const {
        return std::any_of(slotAt_.begin(), slotAt_.end(), [&](const auto& kv) { return kv.second == slot; });
    }

    // Whether the exceptions thrown with this handler set are caught by the function.
    bool caught(uint32_t handler) {
        if (!handler || !in_.count({Catch, handler})) return false;
        auto it = caught_.find(handler);
        if (it == caught_.end()) {
            State st = in_.at({Catch, handler});
            const Known action = action_;
            it = caught_.emplace(handler, enter({Catch, handler}, st, nullptr) != NO_TARGET).first;
            action_ = action;
        }
        return it->second;
    }

    void emitUser(uint32_t n, const BasicBlock& bb, State& st) {
        action_ = {Known::Action};
        out_[n].handler = handlerOrAny(st);
        const size_t count = bb.instructions.size() - (endsInJump(bb) ? 1 : 0);
        const Instruction* last = bb.instructions.empty() ? nullptr : &bb.instructions.back();
        auto throws = [&](const Instruction& i) {
            out_[n].pure = false;
            const uint32_t h = handlerIn(st);
            if (returnsFrom(i.offset) && caught(h)) {
                const uint32_t c = outOf({Catch, h});
                handlerOut_[h] = c;
            }
        };
        for (size_t k = 0; k < count; k++) {
            const Instruction& i = bb.instructions[k];
            if (i.mnemonic == "Ret") continue;
            if (!harmless(i)) throws(i);
            run(i, st, false, &out_[n].code);
            if (const uint32_t now = handlerOrAny(st); now != out_[n].handler) {
                if (out_[n].code.empty()) { out_[n].handler = now; continue; }
                const uint32_t m = static_cast<uint32_t>(out_.size());
                out_.emplace_back();
                out_[m].handler = now;
                out_[n].succ = {m};
                n = m;
            }
        }
        const Exit exit = exitOf(bb, st);
        if (exit.kind != Exit::None) return emitExit(n, *last, exit);
        const auto succ = successors(bb);
        const Decision d = decide(bb, st, false);
        if (count < bb.instructions.size() && succ.size() > 1 && !d.taken) {
            Instruction jump = *last;
            if (d.onReturn || d.unlessReturn)
                jump = make(d.onReturn ? "JmpTrue" : "JmpFalse", {last->operands.at(0), regOp(returning_)});
            else { checkReads(jump, st); if (!harmlessJump(jump)) throws(jump); }
            out_[n].code.push_back(std::move(jump));
        }
        std::vector<uint32_t> to;
        for (size_t k = 0; k < succ.size(); k++)
            if (!d.taken || *d.taken == k) to.push_back(outOf({User, succ[k]}));
        out_[n].succ = to;
    }

    // `return { value, done }` becomes `yield value` or `return value`.
    void emitExit(uint32_t n, const Instruction& ret, Exit exit) {
        auto& code = out_[n].code;
        const uint32_t object = ret.operands.at(0).u32;
        if (exit.delegated) {
            code.push_back(make("SetDelegated", {}));
            code.push_back(make("SaveGenerator", {}));
            code.push_back(ret);
            out_[n].pure = false;
            const uint32_t next = outOf({Resume, exit.next});
            out_[n].succ = {next};
            return;
        }
        const auto made = madeAt(code, code.size(), object);
        if (!made) throw GiveUp{};
        const size_t at = *made;
        const auto literal = results_.at(code[at].offset);
        const Operand to = code[at].operands.at(0);
        std::optional<uint32_t> value;
        std::set<uint32_t> copies{to.u32};
        std::vector<Instruction> kept;
        for (size_t k = at + 1; k < code.size(); k++) {
            const Instruction& i = code[k];
            if (isMove(i.mnemonic)) {
                const uint32_t into = i.operands.at(0).u32;
                if (copies.count(i.operands.at(1).u32)) { copies.insert(into); continue; }
                if (into == value) throw GiveUp{};
                copies.erase(into);
                kept.push_back(i);
            } else if (i.mnemonic.rfind("PutOwnBySlotIdx", 0) == 0 && copies.count(i.operands.at(0).u32) &&
                       i.operands.at(2).u32 == 0 && !value && !copies.count(i.operands.at(1).u32)) {
                value = i.operands.at(1).u32;
            } else {
                throw GiveUp{};
            }
        }
        code.erase(code.begin() + static_cast<long>(at), code.end());
        code.insert(code.end(), kept.begin(), kept.end());
        if (!value) {
            code.push_back(constant(to, literal[0]));
            value = to.u32;
        }
        code.push_back(make(exit.kind == Exit::Yield ? "SaveGenerator" : "CompleteGenerator", {}));
        Instruction r = ret;
        r.operands[0] = regOp(*value);
        code.push_back(std::move(r));
        if (exit.kind == Exit::Yield) {
            out_[n].pure = false;  // it is where the caller throws
            const uint32_t next = outOf({Resume, exit.next});
            out_[n].succ = {next};
        }
    }

    Instruction constant(Operand to, const SLPElement& e) {
        Operand v{};
        switch (e.tag) {
            case SLPTag::Undefined: return make("LoadConstUndefined", {to});
            case SLPTag::Null:      return make("LoadConstNull", {to});
            case SLPTag::True:      return make("LoadConstTrue", {to});
            case SLPTag::False:     return make("LoadConstFalse", {to});
            case SLPTag::Integer:
                v.type = Operand::Type::Imm32;
                v.i32 = e.integer;
                return make("LoadConstInt", {to, v});
            case SLPTag::Number:
                v.type = Operand::Type::Double;
                v.f64 = e.number;
                return make("LoadConstDouble", {to, v});
            default:
                if (!isSLPStringTag(e.tag)) throw GiveUp{};
                v.type = Operand::Type::StringID;
                v.u32 = e.stringIndex;
                return make("LoadConstString", {to, v});
        }
    }

    // The handlers around code whose innermost one is `handler`, itself included.
    std::vector<uint32_t> chain(uint32_t handler) const {
        std::vector<uint32_t> out;
        for (uint32_t h = handler; handlerOut_.count(h); h = parent_.at(h)) {
            if (out.size() > parent_.size()) throw GiveUp{};
            out.push_back(h);
        }
        return out;
    }

    // ---- Clean-up -----------------------------------------------------------

    // Merging moves blocks from one handler to another, which can allow more.
    void mergeBlocks() {
        while (mergeOnce()) {}
    }

    bool mergeOnce() {
        bool merged = false;
        auto preds = predecessors();
        for (const auto& [h, c] : handlerOut_) { (void)h; preds[c].push_back(NO_TARGET); }
        for (uint32_t b = 0; b < out_.size(); b++) {
            while (!out_[b].dead && out_[b].succ.size() == 1) {
                const uint32_t s = out_[b].succ[0];
                Out &x = out_[b], &y = out_[s];
                if (s == b || preds[s].size() != 1) break;
                if (!x.code.empty() && x.code.back().mnemonic == "Ret") break;  // a yield
                if (x.handler != y.handler) {
                    if (x.pure && !handlerStart(b)) x.handler = y.handler;
                    // Not where the `try` goes on after it: that would give it several entries.
                    else if (y.pure && !yields(y) && std::all_of(y.succ.begin(), y.succ.end(), [&](uint32_t t) {
                                 return out_[t].handler != y.handler; })) y.handler = x.handler;
                    else break;
                }
                merged = true;
                x.code.insert(x.code.end(), y.code.begin(), y.code.end());
                x.succ = y.succ;
                x.pure &= y.pure;
                y.dead = true;
                y.code.clear();
                y.succ.clear();
                for (uint32_t t : x.succ) std::replace(preds[t].begin(), preds[t].end(), s, b);
            }
        }
        return merged;
    }

    bool handlerStart(uint32_t b) const {
        return std::any_of(handlerOut_.begin(), handlerOut_.end(), [&](const auto& kv) { return kv.second == b; });
    }
    // An operator on such constants: the optimizer moves those there too.
    bool computesConstant(const Instruction& i, const std::set<uint32_t>& constants) const {
        static const std::set<std::string> OPERATORS = {
            "Add", "AddN", "Sub", "SubN", "Mul", "MulN", "Div", "DivN", "Mod", "BitAnd", "BitOr", "BitXor",
            "BitNot", "LShift", "RShift", "URshift", "Negate", "Not", "TypeOf", "Less", "LessEq", "Greater",
            "GreaterEq", "Eq", "Neq", "StrictEq", "StrictNeq", "ToNumber", "ToNumeric", "ToInt32",
            "AddEmptyString"};
        const auto r = reads(i);
        return OPERATORS.count(i.mnemonic) && !r.empty() &&
               std::all_of(r.begin(), r.end(), [&](uint32_t x) { return constants.count(x) != 0; });
    }

    const uint32_t step_;
    const Creation made_;
    const std::vector<Instruction> instrs_;
    const CFGData cfg_;

    State initial_;
    std::map<uint32_t, uint32_t> slotAt_;    // offset -> variable of the generator object
    std::map<uint32_t, uint32_t> slotRegs_;  // ... -> the register it becomes
    std::map<uint32_t, std::vector<SLPElement>> results_;  // offset of the literal -> value, done
    std::optional<uint32_t> handler_;        // the block that catches everything
    uint32_t state_ = 0;
    std::optional<uint32_t> next_, handlerSlot_;
    Known action_;
    uint8_t id_ = 0;                         // kind of the node being entered
    std::vector<Instruction> prologue_;      // constants step() loads at every call

    std::map<NodeId, State> in_;
    std::set<NodeId> work_;
    std::map<NodeId, uint32_t> outAt_;
    std::vector<NodeId> pending_;
    std::map<uint32_t, bool> caught_;
    std::map<uint32_t, uint32_t> catchTarget_, handlerOut_, parent_;
};

// The body of a v94-v96 generator, as it is but for `yield*`.
class YieldStarFolder : private Body {
public:
    YieldStarFolder(const HBCFile& self, uint32_t function) : Body(self, function) {
        const CFGData cfg = buildCFG(self.disasm(function), fi_.bytecodeSizeInBytes, self.version(), fi_.exceptionHandlers);
        std::set<uint32_t> cuts;
        for (const auto& h : fi_.exceptionHandlers) { cuts.insert(h.start); cuts.insert(h.end); }
        std::vector<uint32_t> first(cfg.blocks.size()), last(cfg.blocks.size());
        if (cfg.entryId != 0) throw GiveUp{};
        for (const auto& bb : cfg.blocks) {
            first.at(bb.id) = static_cast<uint32_t>(out_.size());
            start_.push_back(bb.startOffset);
            out_.emplace_back();
            for (const auto& i : bb.instructions) {
                if (cuts.count(i.offset) && !out_.back().code.empty()) {
                    out_.back().succ = {static_cast<uint32_t>(out_.size())};
                    start_.push_back(i.offset);
                    out_.emplace_back();
                }
                out_.back().code.push_back(i);
            }
            last[bb.id] = static_cast<uint32_t>(out_.size()) - 1;
        }
        for (const auto& bb : cfg.blocks) {
            Out& o = out_[last[bb.id]];
            for (const auto& e : bb.successors)
                if (e.kind != EdgeKind::ExceptionHandler) o.succ.push_back(first[e.targetId]);
        }
        for (const auto& h : fi_.exceptionHandlers) {
            const auto target = std::find(start_.begin(), start_.end(), h.target);
            if (target == start_.end()) throw GiveUp{};
            const uint32_t c = static_cast<uint32_t>(target - start_.begin());
            for (uint32_t b = 0; b < out_.size(); b++)
                if (start_[b] >= h.start && start_[b] < h.end &&
                    std::find(out_[b].tries.begin(), out_[b].tries.end(), c) == out_[b].tries.end())
                    out_[b].tries.push_back(c);
        }
    }

    StepGenerator run() {
        prune();
        foldYieldStars();
        cleanUp();
        return layOut();
    }

private:
    std::vector<uint32_t> start_;  // offset of each block
};

} // namespace

std::optional<EnvKey> stepGeneratorState(const HBCFile& self, uint32_t step) {
    if (auto c = creationOf(self, step)) return c->env;
    return std::nullopt;
}

std::optional<StepGenerator> rebuildStepGenerator(const HBCFile& self, uint32_t step) {
    if (step >= self.functions().size()) return std::nullopt;
    auto creation = creationOf(self, step);
    if (!creation || creation->hidden.empty()) return std::nullopt;
    try {
        return Rebuilder(self, step, std::move(*creation)).run();
    } catch (const GiveUp&) {
        return std::nullopt;
    } catch (const std::out_of_range&) {  // a malformed file
        return std::nullopt;
    }
}

std::optional<StepGenerator> foldYieldStars(const HBCFile& self, uint32_t function) {
    if (function >= self.functions().size()) return std::nullopt;
    const FormatVersion* format = formatForVersion(self.version());
    const auto& code = self.disasm(function);
    if (code.empty() || code.front().mnemonic != "StartGenerator" ||
        std::none_of(code.begin(), code.end(), [&](const Instruction& i) {
            return calledBuiltin(i, format) == "HermesBuiltin.generatorSetDelegated"; }))
        return std::nullopt;
    try {
        return YieldStarFolder(self, function).run();
    } catch (const GiveUp&) {
        return std::nullopt;
    } catch (const std::out_of_range&) {  // a malformed file
        return std::nullopt;
    }
}

} // namespace hbc
