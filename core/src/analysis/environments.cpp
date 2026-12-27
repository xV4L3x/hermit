// Closure environment model (HBCFile::env_accesses() and friends).
//
// Two passes:
//  1. per function, a forward dataflow over its CFG tracks which environment
//     each register holds, symbolically: Own(offset) after
//     Create[Inner]Environment, Captured(level) after GetEnvironment (v98+:
//     GetParentEnvironment), either followed by `up` parent links. Recorded:
//     the environments it creates (inner ones with their symbolic parent), the
//     closures it creates with the captured environment, every slot access.
//  2. a walk of the closure-creation tree from the global function resolves the
//     symbolic references: the environment a function captured is the one its
//     creator passed to CreateClosure*; Captured(level) is that environment
//     followed by `level` parent links (see EnvKey in hbc.h for the semantics).
// GetClosureEnvironment (v98+) reads the environment of a closure, which the
// compiler has usually kept in a slot: the walk is repeated with the closures found
// in the slots, until nothing changes.
// Functions never created by a closure instruction keep their own-environment
// accesses resolved and the captured ones unresolved.

#include "analysis/analysis.h"
#include "analysis/dataflow.h"
#include "decompiler/local_facts.h"
#include "format/opcode_categories.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace hbc {

namespace {

struct EnvRef {
    // Loaded: read from a slot (v98+ generators keep their scope in one).
    // OfLoaded: the environment of the closure read from a slot.
    enum class Kind : uint8_t { Own, Captured, Loaded, OfLoaded } kind = Kind::Own;
    uint32_t value = 0;  // Own, Loaded, OfLoaded: offset of the instruction; Captured: level
    uint32_t up = 0;     // parent links to follow from there
    bool ofClosure = false;  // the register holds a closure created in that environment
    // Other references that reach the same point along other paths. They may
    // still turn out to be one environment (a generator body creates its scope
    // on the first step and reads it back from a slot on the next ones).
    std::vector<EnvRef> others = {};
    bool same(const EnvRef& o) const {
        return kind == o.kind && value == o.value && up == o.up && ofClosure == o.ofClosure;
    }
    bool operator==(const EnvRef& o) const { return same(o) && others == o.others; }
    void climb(uint32_t links) {
        up += links;
        for (auto& o : others) o.up += links;
    }
    void markClosure(bool is) {
        ofClosure = is;
        for (auto& o : others) o.ofClosure = is;
    }
};

using EnvState = std::map<uint32_t, EnvRef>;  // register -> environment

bool joinEnv(EnvState& into, const EnvState& from) {
    constexpr size_t MAX_OTHERS = 8;
    bool changed = false;
    for (auto it = into.begin(); it != into.end();) {
        auto f = from.find(it->first);
        if (f == from.end() || f->second.ofClosure != it->second.ofClosure) {
            it = into.erase(it);
            changed = true;
            continue;
        }
        EnvRef& mine = it->second;
        auto add = [&](EnvRef r) {
            r.others.clear();
            if (mine.same(r)) return;
            for (const auto& o : mine.others) if (o.same(r)) return;
            mine.others.push_back(r);
            changed = true;
        };
        add(f->second);
        for (const auto& o : f->second.others) add(o);
        if (mine.others.size() > MAX_OTHERS) {
            it = into.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    return changed;
}

bool isRelevant(std::string_view mn) {
    return createsFunction(mn) || isEnvLoad(mn) || isEnvStore(mn) ||
           createsEnvironment(mn) || mn == "GetEnvironment" || mn == "GetParentEnvironment" ||
           mn == "GetClosureEnvironment";
}

// The register holding the parent of a new environment, if it is explicit:
// CreateInnerEnvironment, and CreateEnvironment from v98 on.
std::optional<size_t> parentOperand(const Instruction& instr) {
    const bool explicitParent = instr.mnemonic == "CreateInnerEnvironment" ||
                                instr.mnemonic == "CreateEnvironment";
    if (explicitParent && instr.operands.size() >= 2 && isRegisterOperand(instr.operands[1])) return 1;
    return std::nullopt;
}

void applyEnv(const Instruction& instr, EnvState& st) {
    const auto& ops = instr.operands;
    std::string_view mn = instr.mnemonic;
    std::optional<EnvRef> v;
    if (createsEnvironment(mn)) {
        v = EnvRef{EnvRef::Kind::Own, instr.offset};
    } else if (mn == "GetEnvironment" && ops.size() >= 3) {  // v98+: from, levels
        auto it = st.find(ops[1].u32);
        if (it != st.end() && !it->second.ofClosure) { v = it->second; v->climb(ops[2].u32); }
    } else if ((mn == "GetEnvironment" || mn == "GetParentEnvironment") && ops.size() >= 2) {
        v = EnvRef{EnvRef::Kind::Captured, ops[1].u32};
    } else if (isEnvLoad(mn)) {
        v = EnvRef{EnvRef::Kind::Loaded, instr.offset};
    } else if (mn == "GetClosureEnvironment" && ops.size() >= 2) {
        auto it = st.find(ops[1].u32);
        if (it != st.end() && it->second.ofClosure) { v = it->second; v->markClosure(false); }
        else if (it != st.end() && it->second.kind == EnvRef::Kind::Loaded && !it->second.up && it->second.others.empty())
            v = EnvRef{EnvRef::Kind::OfLoaded, it->second.value};
    } else if ((isClosureCreation(mn) || isClassCreation(mn)) && ops.size() > capturedEnvOperand(mn)) {
        auto it = st.find(ops[capturedEnvOperand(mn)].u32);
        if (it != st.end() && !it->second.ofClosure) { v = it->second; v->markClosure(true); }
    } else if (isMove(mn) && ops.size() >= 2) {
        auto it = st.find(ops[1].u32);
        if (it != st.end()) v = it->second;
    }
    const auto written = writtenRegisters(instr);
    for (uint32_t r : written) st.erase(r);
    if (v && !written.empty()) st[written.front()] = *v;
}

struct LocalFacts {
    struct OwnEnv { uint32_t offset; bool isInner; std::optional<EnvRef> parent; };
    struct Closure { uint32_t offset; uint32_t child; std::optional<EnvRef> env; };
    struct Access {
        uint32_t offset; bool isStore; uint32_t slot; std::optional<EnvRef> env;
        std::optional<EnvRef> stored;  // the environment a store writes, if it is one
        std::optional<EnvRef> storedClosure;  // ... that of the closure it writes
    };
    struct ClosureRead { uint32_t offset; std::optional<EnvRef> env; };  // GetClosureEnvironment
    std::vector<OwnEnv>  ownEnvs;   // in offset order
    std::vector<Closure> closures;
    std::vector<Access>  accesses;  // in offset order
    std::vector<ClosureRead> closureReads;
};

LocalFacts localFacts(const HBCFile& self, uint32_t f) {
    LocalFacts facts;
    const auto& instrs = self.disasm(f);
    bool relevant = false;
    for (const auto& i : instrs)
        if (isRelevant(i.mnemonic)) { relevant = true; break; }
    if (!relevant) return facts;

    const CFGData& cfg = self.cfg(f);
    const auto in = forwardDataflow(cfg, EnvState{}, eachInstruction(applyEnv), joinEnv);

    auto lookup = [](const EnvState& st, const Operand& op) -> std::optional<EnvRef> {
        if (!isRegisterOperand(op)) return std::nullopt;
        auto it = st.find(op.u32);
        if (it == st.end() || it->second.ofClosure) return std::nullopt;
        return it->second;
    };

    auto closureAt = [](const EnvState& st, const Operand& op) -> std::optional<EnvRef> {
        if (!isRegisterOperand(op)) return std::nullopt;
        auto it = st.find(op.u32);
        if (it == st.end() || !it->second.ofClosure) return std::nullopt;
        EnvRef env = it->second;
        env.markClosure(false);
        return env;
    };

    replayBlocks(cfg, in, [&](const Instruction& instr, EnvState& st) {
        const auto& mn  = instr.mnemonic;
        const auto& ops = instr.operands;
        if (createsEnvironment(mn)) {
            const auto parent = parentOperand(instr);
            const auto ref = parent ? lookup(st, ops[*parent]) : std::nullopt;
            // v98+ also passes the captured environment explicitly: that is
            // still the function's own scope, not an inner one.
            const bool inner = parent && !(ref && ref->kind == EnvRef::Kind::Captured &&
                                           ref->value == 0 && ref->up == 0);
            facts.ownEnvs.push_back({instr.offset, inner, ref});
        } else if (createsFunction(mn) && ops.size() > createdFunctionOperand(mn)) {
            facts.closures.push_back({instr.offset, ops[createdFunctionOperand(mn)].u32,
                                      lookup(st, ops[capturedEnvOperand(mn)])});
        } else if (isEnvLoad(mn) && ops.size() >= 3) {
            facts.accesses.push_back({instr.offset, false, ops[2].u32, lookup(st, ops[1]), std::nullopt, std::nullopt});
        } else if (isEnvStore(mn) && ops.size() >= 3) {
            facts.accesses.push_back({instr.offset, true, ops[1].u32,
                                      lookup(st, ops[0]), lookup(st, ops[2]), closureAt(st, ops[2])});
        }
        applyEnv(instr, st);
        if (mn == "GetClosureEnvironment" && !ops.empty())
            facts.closureReads.push_back({instr.offset, lookup(st, ops[0])});
    });
    auto byOffset = [](const auto& a, const auto& b) { return a.offset < b.offset; };
    std::sort(facts.ownEnvs.begin(), facts.ownEnvs.end(), byOffset);
    std::sort(facts.accesses.begin(), facts.accesses.end(), byOffset);
    return facts;
}

// Slot -> the environment of every closure stored there, nullopt if they differ, or
// one is not known or not always the same (see fixedFor).
using ClosureSlots = std::map<std::pair<EnvKey, uint32_t>, std::optional<EnvKey>>;

// One walk of the creation tree. `closureInSlot`: found by the walk before.
EnvModel walkEnvironments(const HBCFile& self, const std::vector<LocalFacts>& facts,
                          const ClosureSlots& closureInSlot, ClosureSlots& found) {
    const uint32_t n = static_cast<uint32_t>(self.functions().size());
    EnvModel model;
    model.accesses.resize(n);
    model.environments.resize(n);
    model.captured.resize(n);

    // Creator of each function: (parent function, symbolic env). Step 1 of B30
    // verified one creating site per function on real bundles; a second site
    // keeps the first.
    struct Creator { uint32_t parent; std::optional<EnvRef> env; };
    std::vector<std::optional<Creator>> creator(n);
    for (uint32_t f = 0; f < n; ++f)
        for (const auto& c : facts[f].closures)
            if (c.child < n && !creator[c.child]) creator[c.child] = Creator{f, c.env};

    // Resolved state.
    std::map<EnvKey, std::optional<EnvKey>> parentOf;   // nullopt value: no parent
    std::map<EnvKey, bool>                  parentKnown;
    // captured[f]: known + optional key (nullopt = no environment, global scope)
    std::vector<bool>                    capturedKnown(n, false);
    std::vector<std::optional<EnvKey>>   capturedEnv(n);

    // Environments kept in slots: the one every store so far agrees on, and what
    // the loads of a function read. nullopt: anything else was stored.
    std::map<std::pair<EnvKey, uint32_t>, std::optional<EnvKey>> envInSlot;
    std::map<std::pair<uint32_t, uint32_t>, EnvKey> loadedEnv;  // (function, offset of the load)

    std::function<std::optional<EnvKey>(uint32_t, const std::optional<EnvRef>&)> resolve;

    // The slot read at `offset` in `f`, if its environment is known.
    int loadDepth = 0;
    auto slotReadAt = [&](uint32_t f, uint32_t offset) -> std::optional<std::pair<EnvKey, uint32_t>> {
        const auto& accesses = facts[f].accesses;
        const auto a = std::lower_bound(accesses.begin(), accesses.end(), offset,
                                        [](const LocalFacts::Access& x, uint32_t o) { return x.offset < o; });
        if (a == accesses.end() || a->offset != offset || loadDepth >= 16) return std::nullopt;
        ++loadDepth;
        const auto env = resolve(f, a->env);
        --loadDepth;
        if (!env) return std::nullopt;
        return std::pair{*env, a->slot};
    };
    auto ofLoadedClosure = [&](uint32_t f, uint32_t offset) -> std::optional<EnvKey> {
        if (closureInSlot.empty()) return std::nullopt;
        const auto slot = slotReadAt(f, offset);
        if (!slot) return std::nullopt;
        const auto it = closureInSlot.find(*slot);
        return it == closureInSlot.end() ? std::nullopt : it->second;
    };
    // Whether code that sees `env` sees one `other`, always the same: it is around
    // `env`, or the same call creates it, once or together with `env`. If not, a slot
    // of `env` can hold the closure of another call or turn, whose variables are not
    // the ones that the code around has under that name.
    auto fixedFor = [&](const EnvKey& env, const EnvKey& other) {
        std::optional<EnvKey> e = env;
        for (int i = 0; e && i < 256; ++i) {
            if (*e == other) return true;
            const auto known = parentKnown.find(*e);
            e = known != parentKnown.end() && known->second ? parentOf[*e] : std::nullopt;
        }
        if (env.function != other.function) return false;
        const CFGData& cfg = self.cfg(env.function);
        auto blockOf = [&](uint32_t at) -> std::optional<uint32_t> {
            for (const auto& bb : cfg.blocks)
                for (const auto& i : bb.instructions)
                    if (i.offset == at) return bb.id;
            return std::nullopt;
        };
        const auto block = blockOf(other.offset);
        return block && (!canRepeat(cfg, *block) || block == blockOf(env.offset));
    };

    resolve = [&](uint32_t f, const std::optional<EnvRef>& ref) -> std::optional<EnvKey> {
        if (!ref) return std::nullopt;
        if (!ref->others.empty()) {  // known only if every path agrees
            EnvRef one = *ref;
            one.others.clear();
            const auto first = resolve(f, one);
            for (const auto& o : ref->others)
                if (const auto k = resolve(f, o); !first || !k || !(*k == *first)) return std::nullopt;
            return first;
        }
        EnvKey e{f, ref->value};
        uint32_t links = ref->up;
        if (ref->kind == EnvRef::Kind::Captured) {
            if (!capturedKnown[f] || !capturedEnv[f]) return std::nullopt;
            e = *capturedEnv[f];
            links += ref->value;
        } else if (ref->kind == EnvRef::Kind::Loaded) {
            auto it = loadedEnv.find({f, ref->value});
            if (it == loadedEnv.end()) return std::nullopt;
            e = it->second;
        } else if (ref->kind == EnvRef::Kind::OfLoaded) {
            const auto env = ofLoadedClosure(f, ref->value);
            if (!env) return std::nullopt;
            e = *env;
        }
        for (uint32_t lv = 0; lv < links; ++lv) {
            auto known = parentKnown.find(e);
            if (known == parentKnown.end() || !known->second) return std::nullopt;
            const auto& p = parentOf[e];
            if (!p) return std::nullopt;
            e = *p;
        }
        return e;
    };

    auto processFunction = [&](uint32_t f) {
        for (const auto& own : facts[f].ownEnvs) {
            const EnvKey key{f, own.offset};
            parentKnown[key] = !own.isInner && capturedKnown[f];
            parentOf[key]    = own.isInner ? std::nullopt : capturedEnv[f];
        }
        // An environment can be found through another one that is kept in a slot, or
        // be the child of one: repeat until stable.
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& own : facts[f].ownEnvs) {
                const EnvKey key{f, own.offset};
                if (!own.isInner || parentKnown[key]) continue;
                if (const auto p = resolve(f, own.parent)) {
                    parentOf[key] = p;
                    parentKnown[key] = changed = true;
                }
            }
            // A stored value matters only where an environment is stored too. Undefined
            // initialisers are not tracked, so only environment stores are compared.
            bool conflict = false;
            for (const auto& a : facts[f].accesses) {
                if (!a.isStore || !a.stored) continue;
                const auto slotEnv = resolve(f, a.env), stored = resolve(f, a.stored);
                if (!slotEnv || !stored) continue;
                auto [it, isNew] = envInSlot.try_emplace({*slotEnv, a.slot}, stored);
                if (!isNew && it->second && it->second != stored) {
                    it->second = std::nullopt;
                    conflict = true;
                }
            }
            if (conflict) {  // start again without that slot
                loadedEnv.erase(loadedEnv.lower_bound({f, 0}), loadedEnv.upper_bound({f, UINT32_MAX}));
                for (const auto& own : facts[f].ownEnvs)
                    if (own.isInner) parentKnown[{f, own.offset}] = false;
                changed = true;
                continue;
            }
            for (const auto& a : facts[f].accesses) {
                if (a.isStore || loadedEnv.count({f, a.offset})) continue;
                const auto slotEnv = resolve(f, a.env);
                if (!slotEnv) continue;
                auto it = envInSlot.find({*slotEnv, a.slot});
                if (it == envInSlot.end() || !it->second) continue;
                loadedEnv[{f, a.offset}] = *it->second;
                changed = true;
            }
        }
        // Only its creator's: a v98+ generator also keeps a shortcut to the
        // scopes around it, which live on their own.
        for (const auto& a : facts[f].accesses) {
            if (!a.isStore || !a.stored || a.stored->kind == EnvRef::Kind::Loaded ||
                a.stored->kind == EnvRef::Kind::OfLoaded) continue;
            const auto slotEnv = resolve(f, a.env), stored = resolve(f, a.stored);
            if (slotEnv && stored && stored->function == f && !(*slotEnv == *stored))
                model.keptIn.try_emplace(*stored, *slotEnv);
        }
        for (const auto& own : facts[f].ownEnvs) {
            const EnvKey key{f, own.offset};
            EnvironmentInfo info;
            info.env         = key;
            info.isInner     = own.isInner;
            info.parentKnown = parentKnown[key];
            if (info.parentKnown && parentOf[key]) {
                info.hasParent = true;
                info.parent    = *parentOf[key];
            }
            model.environments[f].push_back(info);
        }
        for (const auto& c : facts[f].closures)
            if (auto e = resolve(f, c.env)) model.closureEnv[{f, c.offset}] = *e;
        for (const auto& c : facts[f].closureReads)
            if (auto e = resolve(f, c.env)) model.closureEnv[{f, c.offset}] = *e;
        for (const auto& a : facts[f].accesses) {
            const bool isCopy = a.stored && a.stored->kind == EnvRef::Kind::Loaded && !a.stored->up &&
                                a.stored->others.empty();  // of what another slot holds
            if (!a.isStore || !(a.storedClosure || isCopy)) continue;
            const auto slotEnv = resolve(f, a.env);
            if (!slotEnv) continue;
            std::optional<EnvKey> env;
            if (isCopy) {
                const auto from = slotReadAt(f, a.stored->value);
                const auto it = from ? closureInSlot.find(*from) : closureInSlot.end();
                if (it == closureInSlot.end()) continue;
                if (fixedFor(*slotEnv, from->first)) env = it->second;
            } else if ((env = resolve(f, a.storedClosure)) && !fixedFor(*slotEnv, *env)) {
                env = std::nullopt;
            }
            const auto [it, isNew] = found.try_emplace({*slotEnv, a.slot}, env);
            if (!isNew && it->second != env) it->second = std::nullopt;
        }
        for (const auto& a : facts[f].accesses) {
            EnvAccess acc;
            acc.offset  = a.offset;
            acc.isStore = a.isStore;
            acc.slot    = a.slot;
            if (auto e = resolve(f, a.env)) { acc.resolved = true; acc.env = *e; }
            model.accesses[f].push_back(acc);
        }
        model.captured[f] = capturedKnown[f] ? capturedEnv[f] : std::nullopt;
    };

    // Walk the creation tree from the global function (captures no environment).
    std::vector<std::vector<uint32_t>> children(n);
    for (uint32_t f = 0; f < n; ++f)
        if (creator[f]) children[creator[f]->parent].push_back(f);

    std::vector<bool> done(n, false);
    std::vector<uint32_t> queue;
    const uint32_t global = self.header().globalCodeIndex;
    if (global < n) {
        capturedKnown[global] = true;
        queue.push_back(global);
    }
    size_t next = 0;
    auto enter = [&](uint32_t c, const Creator& by) {
        if (auto e = resolve(by.parent, by.env)) {
            capturedKnown[c] = true;
            capturedEnv[c]   = *e;
        }
        queue.push_back(c);
    };
    for (bool more = true; more;) {
        for (; next < queue.size(); ++next) {
            const uint32_t f = queue[next];
            if (done[f]) continue;
            done[f] = true;
            processFunction(f);
            for (uint32_t c : children[f])
                if (!done[c]) enter(c, *creator[c]);
        }
        // A recursive function inlined in itself (v98+) is also created by its own
        // code, which may come first: enter it from a site that has been reached.
        more = false;
        std::set<uint32_t> entered;
        for (uint32_t f = 0; f < n; ++f) {
            if (!done[f]) continue;
            for (const auto& c : facts[f].closures) {
                if (c.child >= n || done[c.child] || !entered.insert(c.child).second) continue;
                enter(c.child, {f, c.env});
                more = true;
            }
        }
    }
    // Functions outside the tree: own environments only.
    for (uint32_t f = 0; f < n; ++f)
        if (!done[f]) processFunction(f);

    for (uint32_t f = 0; f < n; ++f)
        for (const auto& a : model.accesses[f])
            if (a.resolved)
                model.slotUses[{a.env, a.slot}].push_back({f, a.offset, a.isStore});
    return model;
}

} // namespace

EnvModel computeEnvironments(const HBCFile& self) {
    std::vector<LocalFacts> facts(self.functions().size());
    bool readsClosures = false;
    for (uint32_t f = 0; f < facts.size(); ++f) {
        facts[f] = localFacts(self, f);
        readsClosures |= !facts[f].closureReads.empty();
    }
    ClosureSlots known, found;
    EnvModel model = walkEnvironments(self, facts, known, found);
    if (!readsClosures) return model;
    // An environment found this way can lead to other closures.
    constexpr int MAX_WALKS = 8;
    for (int i = 0; i < MAX_WALKS; ++i) {
        if (found == known) break;
        known = std::move(found);
        found.clear();
        model = walkEnvironments(self, facts, known, found);
    }
    if (found == known) {
        model.closureInSlot = std::move(found);
        return model;
    }
    found.clear();
    return walkEnvironments(self, facts, {}, found);
}

} // namespace hbc
