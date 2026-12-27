// Decompiler: HBCFile::decompile(), which puts together the analyses, the
// structurer and the expression emitter. Uses only HBCFile's public API.

#include "decompiler/decompiler.h"
#include "decompiler/cleanup.h"
#include "decompiler/expression.h"
#include "decompiler/local_facts.h"
#include "decompiler/loop_scopes.h"
#include "decompiler/names.h"
#include "decompiler/step_generator.h"
#include "cfg/cfg.h"
#include "analysis/dataflow.h"
#include "format/opcode_categories.h"
#include "hbc/format_version.h"

#include <algorithm>
#include <cstring>
#include <cctype>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hbc {

namespace {

using js::Lines;
using js::NodePtr;

// Register names: rN by default. A register loaded from a parameter takes the
// parameter's name (`this` / param_N) when the two can be treated as one variable.
std::vector<std::string> buildRegNames(const FunctionInfo& fi, const std::vector<Instruction>& instrs,
                                       bool entryIsLoop, bool readsArguments, bool isFactory) {
    uint32_t maxReg = fi.frameSize;
    for (const auto& instr : instrs)
        for (const auto& op : instr.operands)
            if (isRegisterOperand(op) && op.u32 + 1 > maxReg) maxReg = op.u32 + 1;

    std::vector<std::string> regNames(maxReg);
    for (uint32_t i = 0; i < maxReg; i++) regNames[i] = "r" + std::to_string(i);

    // Hermes reuses registers aggressively, so the name is only safe if:
    //   - no other register already has it;
    //   - the register is never written, or (parameters only, `this = x` is a
    //     SyntaxError) only after a load in the straight-line function prologue.
    // Otherwise writing the register would clobber a parameter that is still to
    // be read. The register then stays rN and the load is an explicit copy.
    std::vector<uint32_t> writes(maxReg, 0);
    for (const auto& instr : instrs)
        for (uint32_t r : writtenRegisters(instr))
            if (r < maxReg) writes[r]++;

    // In sloppy code `arguments` follows assignments to the parameters, which it
    // never does in Hermes: with `arguments` in use no parameter is reassigned.
    // Nor are the ones of a Metro factory, whose names also stand for their values.
    const bool usesArguments = readsArguments || std::any_of(instrs.begin(), instrs.end(), [](const Instruction& i) {
        return i.mnemonic.rfind("GetArguments", 0) == 0 || i.mnemonic.rfind("ReifyArguments", 0) == 0 ||
               i.mnemonic.rfind("CreateGenerator", 0) == 0;
    });

    std::set<uint32_t> named;
    std::vector<bool> written(maxReg, false);
    bool prologue = !entryIsLoop && !usesArguments && !isFactory;
    for (const auto& instr : instrs) {
        if (const auto index = loadedParam(instr)) {
            const uint32_t dest = instr.operands[0].u32;
            const bool safe = dest < maxReg &&
                              (writes[dest] <= 1 || (*index > 0 && prologue && !written[dest]));
            if (safe && named.insert(*index).second)
                regNames[dest] = *index == 0 ? "this" : "param_" + std::to_string(*index - 1);
        }
        for (uint32_t r : writtenRegisters(instr))
            if (r < maxReg) written[r] = true;
        if (isBranchMnemonic(instr.mnemonic) || isTableSwitch(instr.mnemonic)) prologue = false;
    }
    return regNames;
}

const char* const kFactoryParamNames[] = {"this", "global", "require", "importDefault",
                                          "importAll", "module", "exports", "dependencyMap"};

// decompile(nested): the function tree under one root, each closure written as a
// function expression where it is created, so that captured variables are shared
// the way they are in the original.
struct NestedScopes {
    NestedScopes(const HBCFile& file, uint32_t root) : self(file) {
        const auto& funcs = self.functions();
        std::vector<uint32_t> work{root};
        if (root < funcs.size()) tree.insert(root);
        for (size_t i = 0; i < work.size() && work[i] < funcs.size(); i++) {
            for (const auto& instr : self.disasm(work[i]))
                if (createsFunction(instr.mnemonic) &&
                    instr.operands.size() > createdFunctionOperand(instr.mnemonic)) {
                    const uint32_t child = instr.operands[createdFunctionOperand(instr.mnemonic)].u32;
                    if (child < funcs.size() && tree.insert(child).second)
                        work.push_back(child);
                }
            for (const auto& a : self.env_accesses(work[i]))
                if (a.resolved) slots.insert({a.env, a.slot});
        }
        for (const auto& [env, slot] : slots) uses[debugName(env, slot)]++;
        for (const auto& i : self.disasm(self.header().globalCodeIndex))
            if (i.mnemonic == "DeclareGlobalVar" && !i.operands.empty() && i.operands[0].u32 < self.strings_wtf8().size())
                globalVars.insert(self.strings_wtf8()[i.operands[0].u32]);
    }

    // The environment that `env` is in the copy being written, nullopt: not known.
    std::optional<EnvKey> inThisCopy(const EnvKey& env) const {
        for (size_t i = standsFor.size(); i-- > 0;)
            if (standsFor[i].first == env) return standsFor[i].second;
        return env;
    }
    EnvKey actual(const EnvKey& env) const { return inThisCopy(env).value_or(env); }

    // The analysis knows one creation site per function. At any other one (v98+
    // copies the closures of the functions it inlines), the environment `assumed`
    // stands for the one captured there, and so do those around it and those of the
    // closures in its slots. Undone by resizing `standsFor`.
    void enterCopy(uint32_t child, const std::optional<EnvKey>& assumed, const std::optional<EnvKey>& captured) {
        std::map<EnvKey, std::optional<EnvKey>> pairs;
        std::vector<std::pair<EnvKey, EnvKey>> work;
        auto add = [&](std::optional<EnvKey> from, std::optional<EnvKey> to) {
            for (; from && pairs.emplace(*from, to).second; from = parent(*from), to = to ? parent(*to) : to)
                if (to && !(*from == *to)) work.push_back({*from, *to});
        };
        if (assumed && !(assumed == captured)) add(assumed, captured);
        std::set<EnvKey> around;  // known from the chain, whatever the slots hold
        for (const auto& entry : pairs) around.insert(entry.first);
        while (!work.empty()) {
            const auto [from, to] = work.back();
            work.pop_back();
            const auto there = self.slot_closures(to);
            for (const auto& [slot, env] : self.slot_closures(from)) {
                if (!env) continue;
                const auto it = std::find_if(there.begin(), there.end(), [s = slot](const auto& x) { return x.first == s; });
                const auto known = pairs.find(*env);
                if (known == pairs.end()) add(env, it == there.end() ? std::nullopt : it->second);
                else if (!around.count(*env) && it != there.end() && !(known->second == it->second))
                    known->second = std::nullopt;
            }
        }
        std::vector<std::pair<EnvKey, std::optional<EnvKey>>> entries;
        for (const auto& [from, to] : pairs) entries.push_back({from, to ? inThisCopy(*to) : to});
        // What the function creates itself is not another copy's.
        for (const auto& e : self.environments(child))
            if (pairs.count(e.env) || !(inThisCopy(e.env) == std::optional<EnvKey>(e.env))) entries.push_back({e.env, e.env});
        standsFor.insert(standsFor.end(), entries.begin(), entries.end());
    }

    // Name of a variable accessed by the function being written.
    std::string access(const EnvKey& env, uint32_t slot) {
        const EnvKey e = actual(env);
        const auto [it, isNew] = used.try_emplace(e);
        it->second.insert(slot);
        if (isNew && self.environment_holder(e)) held.insert(e);
        return name(e, slot);
    }

    // Which variable that is, in the nodes of the code.
    uint32_t variable(const EnvKey& env, uint32_t slot) {
        return variableIds.emplace(std::make_pair(actual(env), slot), static_cast<uint32_t>(variableIds.size())).first->second;
    }

    // The variables of `env` seen so far.
    std::vector<LoopVariable> variables(const EnvKey& env) {
        const std::string f = "f" + std::to_string(env.function) + "_";
        std::vector<LoopVariable> out;
        const auto it = used.find(env);
        if (it == used.end()) return out;
        for (uint32_t slot : it->second) {
            LoopVariable v{variable(env, slot), name(env, slot), ""};
            v.property = v.name;
            for (const std::string& prefix : {f + "env" + std::to_string(env.offset) + "_", f})
                if (v.name.rfind(prefix, 0) == 0) { v.property = v.name.substr(prefix.size()); break; }
            out.push_back(std::move(v));
        }
        return out;
    }

    // One name per variable in the whole tree: the debug name when it is unique.
    std::string name(const EnvKey& env, uint32_t slot) const {
        const std::string f = "f" + std::to_string(env.function);
        const std::string debug = debugName(env, slot);
        if (!debug.empty()) {
            auto it = uses.find(debug);
            return it != uses.end() && it->second > 1
                       ? debug + "_" + f + "_" + std::to_string(slot) : debug;
        }
        return f + (isMain(env) ? "" : "_env" + std::to_string(env.offset)) + "_slot" + std::to_string(slot);
    }

    std::string declaredBy(uint32_t function) const {
        // This runs for every function of the tree: only the environments that can be
        // declared here are looked at.
        std::set<EnvKey> envs;
        auto add = [&](const EnvKey& env) {
            if (!declaredInLoop.count(env) && declaringFunction(env) == function) envs.insert(env);
        };
        for (auto it = used.lower_bound({function, 0}); it != used.end() && it->first.function == function; ++it) add(it->first);
        for (const auto& env : held) add(env);
        std::string out;
        for (const auto& env : envs)
            for (uint32_t slot : used.at(env)) out += (out.empty() ? "" : ", ") + name(env, slot);
        return out;
    }

    // Whether `name`, written in the code, may be something else than the global: a
    // variable of the output, or a word that not every function can use.
    bool hidesGlobal(const std::string& n) const {
        static const std::unordered_set<std::string> TAKEN = {
            "arguments", "caught", "e", "global", "require", "importDefault", "importAll", "module", "exports",
            "dependencyMap", "let", "static", "yield", "await", "implements", "interface", "package", "private",
            "protected", "public"};
        const bool numbered = n.size() > 1 && isAsciiDigit(n[1]) &&  // r12, f3_slot0
                              (n[0] == 'r' || (n[0] == 'f' && n.find('_') != std::string::npos));
        return !isValidIdentifier(n) || TAKEN.count(n) || numbered || n.rfind("param_", 0) == 0 ||
               uses.count(n) || globalVars.count(n);
    }

    // Whether to write the closure in place. Not a function that (in a malformed
    // file) contains itself.
    bool inlined(uint32_t child) const {
        return tree.count(child) && active.size() < 100 &&
               std::find(active.begin(), active.end(), child) == active.end();
    }

    const HBCFile& self;
    std::vector<uint32_t> active;  // functions being written, outermost first
    std::vector<std::pair<EnvKey, std::optional<EnvKey>>> standsFor;  // see enterCopy
    std::set<uint32_t> resumedWithFlag;  // generators written that way, see structureCFG
    std::set<EnvKey> declaredInLoop;     // see declareInLoop()
    std::vector<NameSet> mentioned;      // for each active function, by the ones inside it
    std::set<EnvKey> unread;             // state of generators that keep it in registers now

private:
    std::optional<EnvKey> parent(const EnvKey& env) const {
        for (const auto& e : self.environments(env.function))
            if (e.env == env) return e.parentKnown && e.hasParent ? std::optional<EnvKey>(e.parent) : std::nullopt;
        return std::nullopt;
    }

    // The function whose call the variables of `env` live as long as.
    uint32_t declaringFunction(EnvKey env) const {
        for (int i = 0; i < 8; i++) {
            const auto holder = self.environment_holder(env);
            if (!holder || !tree.count(holder->function) || unread.count(*holder)) break;
            env = actual(*holder);
        }
        return env.function;
    }

    bool isMain(const EnvKey& env) const {
        const auto& envs = self.environments(env.function);
        return !envs.empty() && envs.front().env == env;
    }

    std::string debugName(const EnvKey& env, uint32_t slot) const {
        const auto& funcs = self.functions();
        if (env.function >= funcs.size() || !funcs[env.function].hasDebugInfo || !isMain(env)) return "";
        const auto vars = self.scope_variables(env.function);
        if (slot >= vars.size() || !isValidIdentifier(vars[slot].name)) return "";
        // Must not clash with the names given to registers and parameters.
        const std::string& n = vars[slot].name;
        const bool reserved = n == "arguments" || n == "caught" || n == "e" || n.rfind("param_", 0) == 0 ||
            (n.size() > 1 && n[0] == 'r' && std::all_of(n.begin() + 1, n.end(), [](unsigned char c) {
                 return std::isdigit(c); }));
        return reserved ? "" : n;
    }

    std::set<uint32_t> tree;
    std::set<std::pair<EnvKey, uint32_t>> slots;  // every slot the tree reads or writes
    std::map<EnvKey, std::set<uint32_t>> used;    // the ones written so far
    std::set<EnvKey> held;                        // of these, the ones with an environment_holder()
    std::map<std::pair<EnvKey, uint32_t>, uint32_t> variableIds;
    std::map<std::string, uint32_t> uses;
    std::set<std::string> globalVars;  // written as `var` in the global function
};

// `r0, r1, ...`: the registers the body mentions.
std::string mentionedRegisters(const std::vector<Instruction>& instrs,
                             const std::vector<std::string>& regNames, int64_t thisReg) {
    std::set<uint32_t> regs;
    for (const auto& instr : instrs) {
        std::string_view mn = instr.mnemonic;
        if (createsEnvironment(mn) || mn == "GetEnvironment" || mn == "GetParentEnvironment") continue;
        const size_t env = isEnvStore(mn) ? 0 : isEnvLoad(mn) ? 1
                         : createsFunction(mn) ? capturedEnvOperand(mn) : SIZE_MAX;
        for (size_t i = 0; i < instr.operands.size(); i++)
            if (i != env && isRegisterOperand(instr.operands[i])) regs.insert(instr.operands[i].u32);
        const FrameArgs args = frameArgs(instr);
        for (uint32_t i = args.hasThis ? 0 : 1; args.used && i < args.count && i <= thisReg; i++)
            regs.insert(static_cast<uint32_t>(thisReg - i));
    }
    std::string out;
    for (uint32_t r : regs) {
        const std::string name = r < regNames.size() ? regNames[r] : "r" + std::to_string(r);
        if (name == "r" + std::to_string(r)) out += (out.empty() ? "" : ", ") + name;
    }
    return out;
}

// Offsets of the instructions that create an environment and can run more than once.
std::set<uint32_t> scopesInLoops(const CFGData& cfg) {
    std::set<uint32_t> out;
    for (const auto& bb : cfg.blocks) {
        std::vector<uint32_t> here;
        for (const auto& i : bb.instructions)
            if (createsEnvironment(i.mnemonic)) here.push_back(i.offset);
        if (!here.empty() && canRepeat(cfg, bb.id)) out.insert(here.begin(), here.end());
    }
    return out;
}

// Whether an arrow function would find another `this`, `arguments` or `new.target`.
bool usesOwnThis(const std::vector<Instruction>& instrs) {
    return std::any_of(instrs.begin(), instrs.end(), [](const Instruction& i) {
        std::string_view mn = i.mnemonic;
        return loadedParam(i) == std::optional<uint32_t>(0) || mn.rfind("LoadThis", 0) == 0 ||
               mn.find("Arguments") != std::string::npos || mn == "GetNewTarget" ||
               (isClosureOrGenerator(mn) && !isClosureCreation(mn));  // passes both on
    });
}

NodePtr propertyKey(const std::string& name) { return isIdentifierName(name) ? js::name(name) : js::literal(jsStringLiteral(name)); }

// `({key: value}).key`: how to give a function or a class its name without a variable.
NodePtr namedByProperty(const std::string& name, NodePtr value, bool isMethod = false) {
    const bool isPrototype = name == "__proto__";
    NodePtr key = isPrototype ? js::literal("\"__proto__\"") : propertyKey(name);
    NodePtr property = isMethod ? js::node(js::Kind::Method, "", js::list(isPrototype ? js::name(name) : std::move(key), std::move(value)))
                                : js::property(std::move(key), std::move(value), isPrototype);
    return js::member(js::paren(js::object(js::list(std::move(property)))), name);
}

// Not a plain `r1 = function...`, which would be named "r1".
NodePtr anonymous(NodePtr value) {
    return js::paren(js::node(js::Kind::Sequence, "", js::list(js::literal("0"), std::move(value))));
}

// A closure with the `name` of the original, and which `new` refuses if it did
// there (arrows and methods). `opening`: from after the parameters to the first line.
NodePtr functionExpression(const FunctionInfo& fi, const std::string& params, const std::string& opening,
                           NodePtr body, bool ownThis, const std::string& keyword = "function") {
    // `new` refuses an async function by itself.
    const bool constructs = !fi.prohibitConstruct || keyword != "function";
    const bool isMethod = !constructs && ownThis;
    // The name of a function expression is a variable of its body: only if that
    // hides nothing.
    const bool ownName = constructs && !isAnonymous(fi) && isValidIdentifier(fi.name) && fi.name != "eval" &&
                         fi.name != "arguments" && !js::mentions(*body, fi.name);
    const std::string head = isMethod ? "" : !constructs ? "" : keyword + (ownName ? " " + fi.name : "");
    const std::string arrow = !constructs && !ownThis ? " =>" : "";
    NodePtr function = js::node(js::Kind::Function, head + "(" + params + ")" + arrow + opening, js::list(std::move(body)));
    if (ownName) return function;
    if (!isAnonymous(fi)) return namedByProperty(fi.name, std::move(function), isMethod);
    return isMethod ? namedByProperty("", std::move(function), true) : anonymous(std::move(function));
}

// The class that a constructor is written in: `extends` the one in a register, if any.
struct Heritage {
    std::optional<uint32_t> parent;
    std::string             parentName;
};

// The class with this constructor. `rest`: from its parameters to the first line.
NodePtr classExpression(const FunctionInfo& fi, const Heritage& heritage, const std::string& rest, NodePtr body) {
    // Class code is strict, where more names are reserved.
    static const std::unordered_set<std::string> RESERVED = {
        "eval", "arguments", "let", "static", "yield", "await", "implements", "interface", "package",
        "private", "protected", "public"};
    const bool ownName = !isAnonymous(fi) && isValidIdentifier(fi.name) && !RESERVED.count(fi.name) &&
                         !js::mentions(*body, fi.name);
    auto kids = js::list(js::node(js::Kind::Function, "constructor" + rest, js::list(std::move(body))));
    if (heritage.parent) kids.push_back(js::reg(*heritage.parent, heritage.parentName));
    NodePtr made = js::node(js::Kind::Class, ownName ? "class " + fi.name : "class", std::move(kids));
    if (ownName) return made;
    return isAnonymous(fi) ? anonymous(std::move(made)) : namedByProperty(fi.name, std::move(made));
}

// Marks the object a base class constructor starts by making as `this`.
void annotateThis(const CFGData& cfg, const std::vector<std::string>& strings,
                  std::unordered_map<uint32_t, InstrAnnot>& annots) {
    if (cfg.entryId >= cfg.blocks.size()) return;
    std::map<uint32_t, int> held;  // 1: new.target, 2: its prototype
    for (const auto& i : cfg.blocks[cfg.entryId].instructions) {
        const auto& ops = i.operands;
        auto of = [&](size_t k) { auto it = held.find(ops[k].u32); return it == held.end() ? 0 : it->second; };
        int now = 0;
        if (i.mnemonic == "GetNewTarget") now = 1;
        else if (i.mnemonic.rfind("Mov", 0) == 0 && ops.size() >= 2) now = of(1);
        else if (isGetById(i.mnemonic) && ops.size() >= 4 && of(1) == 1 && ops[3].u32 < strings.size() &&
                 strings[ops[3].u32] == "prototype") now = 2;
        else if (i.mnemonic == "NewObjectWithParent" && ops.size() >= 2) {
            if (of(1) == 2) annots[i.offset].isThis = true;
            return;
        }
        for (uint32_t r : writtenRegisters(i)) held[r] = 0;
        if (now) held[ops[0].u32] = now;
    }
}

// Hermes compiles a generator to two functions and an async function to three:
//     function: async only: return spawnAsync(shell, this, arguments)
//     shell:    makes the generator object; also runs it up to its first yield when
//               the parameters have default values
//     body:     what the source has, with a yield for each await
// At -O0 the first ones also fill variables, functions included, that nobody reads.
struct LoweredParts {
    uint32_t function = 0, shell = 0, body = 0;
    bool async = false, setupYield = false;
};

std::optional<LoweredParts> loweredParts(const HBCFile& self, uint32_t functionIndex) {
    const auto& funcs = self.functions();
    const FormatVersion* format = formatForVersion(self.version());
    static const char* const BOOKKEEPING[] = {
        "CreateEnvironment", "CreateFunctionEnvironment", "GetEnvironment", "GetParentEnvironment", "Mov",
        "LoadConst", "LoadParam", "LoadThisNS", "CoerceThisNS", "GetNewTarget", "ReifyArguments",
        "CreateArguments", "Store", "Ret"};
    struct Contents {
        std::optional<uint32_t> child;  // the next of the parts
        bool isBody = false;            // ... is the last
        bool spawns = false;
        size_t calls = 0, reads = 0;
    };
    // nullopt if `f` does anything else.
    auto contents = [&](uint32_t f) -> std::optional<Contents> {
        Contents c;
        if (f >= funcs.size() || !funcs[f].exceptionHandlers.empty()) return std::nullopt;
        for (const auto& i : self.disasm(f)) {
            std::string_view mn = i.mnemonic;
            if (isClosureOrGenerator(mn) && i.operands.size() >= 3) {
                const uint32_t made = i.operands[2].u32;
                const bool isBody = !isClosureCreation(mn);
                if (isBody || (made < funcs.size() && funcs[made].name.rfind("?anon_0_", 0) == 0)) {
                    if (c.child) return std::nullopt;
                    c.child = made;
                    c.isBody = isBody;
                }
            } else if (mn == "GetBuiltinClosure" && i.operands.size() >= 2) {
                const char* name = format->builtinName(i.operands[1].u32);
                if (!name || std::string(name) != "HermesBuiltin.spawnAsync") return std::nullopt;
                c.spawns = true;
            } else if (mn.rfind("CallBuiltin", 0) == 0) {
                if (!isRestArgsCopy(i, format)) return std::nullopt;
            } else if (mn.rfind("Call", 0) == 0) {
                c.calls++;
            } else if (mn.rfind("GetById", 0) == 0) {
                c.reads++;
            } else if (std::none_of(std::begin(BOOKKEEPING), std::end(BOOKKEEPING),
                                    [&](const char* p) { return mn.rfind(p, 0) == 0; })) {
                return std::nullopt;
            }
        }
        if (!c.child) return std::nullopt;
        return c;
    };
    LoweredParts parts;
    parts.function = parts.shell = functionIndex;
    auto shell = contents(functionIndex);
    if (!shell) return std::nullopt;
    if (shell->spawns) {
        if (shell->isBody || shell->calls != 1 || shell->reads) return std::nullopt;
        parts.async = true;
        parts.shell = *shell->child;
        shell = contents(parts.shell);
    }
    if (!shell || !shell->isBody || shell->spawns || shell->calls != shell->reads) return std::nullopt;
    if (shell->calls > 1) return std::nullopt;
    parts.setupYield = shell->calls == 1;
    parts.body = *shell->child;
    if (parts.body >= funcs.size()) return std::nullopt;
    const auto& code = self.disasm(parts.body);
    if (code.empty() || (code.front().mnemonic != "StartGenerator" && !rebuildStepGenerator(self, parts.body)))
        return std::nullopt;
    // The body computes the default values of the parameters: in a `function*` that
    // would be at the first next(), not at the call.
    if (!parts.async && parts.setupYield) return std::nullopt;
    return parts;
}

// `creationVisible`: false for a function that no code can see, only its calls.
// `lowered`: `functionIndex` is the body of this generator or async function.
// `heritage`: it is the constructor of this class.
// `clean`: see cleanUp(); also for the functions inside it.
// Returns an expression for an inner function, else a Block with the whole output;
// nullptr if it can't be written as one function.
NodePtr decompileFunction(const HBCFile& self, uint32_t functionIndex, NestedScopes* nest, bool clean,
                              bool creationVisible = true, const LoweredParts* lowered = nullptr,
                              const Heritage* heritage = nullptr);

} // namespace

std::string HBCFile::decompile(uint32_t functionIndex, bool nested, bool clean) const {
    NodePtr code;
    if (nested) {
        NestedScopes scopes(*this, functionIndex);
        code = decompileFunction(*this, functionIndex, &scopes, clean);
    } else {
        code = decompileFunction(*this, functionIndex, nullptr, clean);
    }
    return js::printLines(code->kids, 0);
}

namespace {

// What the steps below share about the function being written.
struct FunctionCode {
    const HBCFile&                           self;
    uint32_t                                 index;
    const FunctionInfo&                      fi;
    const std::vector<Instruction>&          original;  // as disassembled
    const CFGData&                           cfg;       // of the rebuilt body, if it is one
    bool                                     rebuilt;
    // What the analyses see of the handlers: they compare instructions of one block,
    // and a rebuilt block is never cut by a `try`.
    const std::vector<ExceptionHandlerInfo>& handlers;
    int64_t                                  thisReg;
    const FormatVersion*                     format;
    const std::vector<std::string>&          envSlotNames;
    NestedScopes*                            nest;
    const Heritage*                          heritage;
};

// It may have been an unpaired surrogate (see HBCFile::strings_wtf8).
bool inexact(const std::string& name) { return name.find("\xEF\xBF\xBD") != std::string::npos; }

// The names of values and environment slots, as seen from one function.
class ValueNames {
public:
    explicit ValueNames(const FunctionCode& code) : code_(code) {
        for (const auto& i : code.original) {
            const bool store = i.mnemonic.rfind("Put", 0) == 0 || i.mnemonic.rfind("TryPut", 0) == 0 ||
                               i.mnemonic.rfind("Del", 0) == 0 || i.mnemonic.rfind("Define", 0) == 0;
            for (const auto& op : i.operands) {
                if (op.type == Operand::Type::Addr8 || op.type == Operand::Type::Addr32)
                    jumpsBack_ |= op.i32 <= 0;
                if (op.type != Operand::Type::StringID || op.u32 >= code.self.strings_wtf8().size()) continue;
                const std::string& name = code.self.strings_wtf8()[op.u32];
                if (store) lastStore_[name] = i.offset;
                else firstRead_.emplace(name, i.offset);
            }
        }
    }

    // Text that can be written instead of a register holding `v`, or "". Reading a
    // property or a global again may give another value, or run a getter twice: the
    // code to run (nested) never does it, the code to read does unless this very
    // function may change the property after having read it.
    std::string inPlaceOf(const AbstractValue& v) {
        using K = AbstractValue::Kind;
        if (code_.nest)
            return v.kind == K::FactoryParam || v.kind == K::GlobalObject || v.kind == K::DepIndex ? value(v) : "";
        for (const AbstractValue* p = &v; p; p = p->base.get())
            if ((p->kind == K::Prop || p->kind == K::Global) && changesAfterReading(p->name)) return "";
        return value(v);
    }

    // Name of a value that is an entity worth naming; "" for constants,
    // object literals and anything unknown (the register stays rN).
    std::string value(const AbstractValue& v) {
        using K = AbstractValue::Kind;
        switch (v.kind) {
            case K::FactoryParam:  return v.index < 8 ? kFactoryParamNames[v.index] : "";
            case K::GlobalObject:  return "globalThis";
            case K::Global:        return isValidIdentifier(v.name) ? v.name : "";
            case K::Closure:       return code_.nest ? "" : functionRefName(code_.self.functions(), v.index);
            case K::Module:        return "module_" + std::to_string(v.index);
            case K::ImportDefault: return isES(v.index) ? "module_" + std::to_string(v.index)
                                                        : "importDefaultOf(module_" + std::to_string(v.index) + ")";
            case K::DepIndex:      return "dependencyMap[" + std::to_string(v.index) + "]";
            case K::Prop: {
                if (!v.base) return "";
                // _interopRequireDefault(m).default is m itself for a CommonJS module
                if (v.base->kind == K::ImportDefault && v.name == "default" && !isES(v.base->index))
                    return "module_" + std::to_string(v.base->index);
                const std::string b = value(*v.base);
                return b.empty() || inexact(v.name) ? "" : propAccess(b, v.name);
            }
            default: return "";
        }
    }

    std::string slot(const EnvAccess& a) {
        if (!a.resolved || (code_.nest && !code_.nest->inThisCopy(a.env))) return "";
        if (code_.nest) return code_.nest->access(a.env, a.slot);
        const auto& envs = code_.self.environments(a.env.function);
        if (!envs.empty() && envs.front().env.offset != a.env.offset)  // not the main scope
            return "f" + std::to_string(a.env.function) + "_env" + std::to_string(a.env.offset) +
                   "_slot" + std::to_string(a.slot);
        if (a.env.function == code_.index) {
            if (a.slot < code_.envSlotNames.size() && isValidIdentifier(code_.envSlotNames[a.slot]))
                return code_.envSlotNames[a.slot];
            return "envSlot_" + std::to_string(a.slot);
        }
        auto it = debugNames_.find(a.env.function);
        if (it == debugNames_.end()) {
            std::vector<std::string> names;
            if (a.env.function < code_.self.functions().size() && code_.self.functions()[a.env.function].hasDebugInfo)
                for (const auto& sv : code_.self.scope_variables(a.env.function)) names.push_back(sv.name);
            it = debugNames_.emplace(a.env.function, std::move(names)).first;
        }
        if (a.slot < it->second.size() && isValidIdentifier(it->second[a.slot]))
            return it->second[a.slot];
        return "f" + std::to_string(a.env.function) + "_slot" + std::to_string(a.slot);
    }

private:
    bool changesAfterReading(const std::string& name) const {
        const auto store = lastStore_.find(name);
        if (store == lastStore_.end()) return false;
        const auto read = firstRead_.find(name);
        return jumpsBack_ || (read != firstRead_.end() && read->second < store->second);
    }

    bool isES(uint32_t m) {
        auto it = esModule_.find(m);
        if (it == esModule_.end()) it = esModule_.emplace(m, code_.self.module_exports(m).esModule).first;
        return it->second;
    }

    const FunctionCode& code_;
    std::map<uint32_t, bool> esModule_;
    std::map<std::string, uint32_t> lastStore_, firstRead_;  // property -> offset
    bool jumpsBack_ = false;
    std::map<uint32_t, std::vector<std::string>> debugNames_;  // owner -> scope variables
};

using Annotations = std::unordered_map<uint32_t, InstrAnnot>;

// What value_flow() knows about the operands and the result of each instruction.
void annotateValues(const FunctionCode& code, ValueNames& names, Annotations& annots) {
    using K = AbstractValue::Kind;
    std::unordered_map<uint32_t, const Instruction*> instrAt;
    for (const auto& i : code.original) instrAt[i.offset] = &i;
    for (const auto& iv : code.self.value_flow(code.index)) {
        auto ii = instrAt.find(iv.offset);
        if (ii == instrAt.end()) continue;
        const Instruction& instr = *ii->second;
        InstrAnnot& an = annots[iv.offset];
        const auto written = writtenRegisters(instr);
        const bool writesOp0 = !written.empty() && !instr.operands.empty() &&
                               isRegisterOperand(instr.operands[0]) &&
                               written.front() == instr.operands[0].u32;
        an.operandNames.resize(iv.operands.size());
        for (size_t k = 0; k < iv.operands.size(); ++k)
            if (iv.operands[k] && !(k == 0 && writesOp0))
                an.operandNames[k] = names.inPlaceOf(*iv.operands[k]);
        std::string_view mn = instr.mnemonic;
        if ((isAccessorDefinition(mn) || mn == "ToPropertyKey") && iv.operands.size() >= 2 &&
            iv.operands[1] && iv.operands[1]->kind == K::String &&
            !inexact(iv.operands[1]->name))
            an.operandNames[1] = jsStringLiteral(iv.operands[1]->name);
        if ((mn == "Call1" || mn == "Call2" || mn == "Call3" || mn == "Call4") &&
            iv.operands.size() >= 3) {
            const auto& callee = iv.operands[1];
            const auto& self = iv.operands[2];
            if (self && self->kind == K::Undefined) an.dropThis = true;
            else if (self && callee && callee->kind == K::Prop && callee->base &&
                     *callee->base == *self && !an.operandNames[1].empty())
                an.methodCall = true;
            if (callee && callee->kind == K::FactoryParam && callee->index == 2 &&
                iv.result && iv.result->kind == K::Module)
                an.comment = names.value(*iv.result);
            // Not written in place of the register, but good to know.
            else if (code.nest && callee && callee->kind != K::FactoryParam && !an.methodId)
                an.comment = commentText(names.value(*callee));
        }
        if (isEnvLoad(mn) && iv.result)
            (code.nest ? an.comment : an.loadValue) = code.nest ? commentText(names.value(*iv.result)) : names.value(*iv.result);
    }
}

// The environments whose variables nobody reads: the body of a v98+ generator that
// could be rebuilt takes its parameters from the call, not from the copies made for it.
std::set<EnvKey> unreadEnvironments(const FunctionCode& code) {
    const HBCFile& self = code.self;
    std::set<EnvKey> unread;
    if (code.rebuilt)
        if (const auto env = stepGeneratorState(self, code.index)) unread.insert(*env);
    for (const auto& i : code.original)
        if (isClosureOrGenerator(i.mnemonic) && !isClosureCreation(i.mnemonic) && i.operands.size() >= 3 &&
            rebuildStepGenerator(self, i.operands[2].u32))
            if (const auto env = stepGeneratorState(self, i.operands[2].u32)) unread.insert(*env);
    return unread;
}

// Everything the analyses know about each instruction, in render form.
void annotateFunction(const FunctionCode& code, Annotations& annots) {
    const HBCFile& self = code.self;
    const CFGData& cfg = code.cfg;
    ValueNames names(code);
    annotateValues(code, names, annots);
    annotateObjectLiterals(self, cfg, annots);
    annotateTemplates(cfg, code.thisReg, code.format, annots);
    // The fields of a class are defined on an object made elsewhere.
    const std::string& own = code.fi.name;
    const bool definesFields = code.heritage || own.rfind("<instance_members_initializer:", 0) == 0 ||
        own.rfind("<static_elements_initializer:", 0) == 0 ||
        std::any_of(code.original.begin(), code.original.end(), [](const Instruction& i) { return isClassCreation(i.mnemonic); });
    annotateAccessors(cfg, self.value_flow(code.index), self.strings(), code.thisReg, code.format,
                      definesFields, annots);
    annotateUninitialized(cfg, annots);
    annotateSpreads(self, cfg, code.thisReg, code.handlers, annots);
    annotateCalls(cfg, code.thisReg, code.handlers, annots);
    if (code.heritage) {
        if (!code.heritage->parent) annotateThis(cfg, self.strings(), annots);
        annotateConstructor(cfg, code.thisReg, code.format, annots);
    }

    const std::set<EnvKey> unread = unreadEnvironments(code);
    if (code.nest) code.nest->unread.insert(unread.begin(), unread.end());
    if (code.nest)
        for (const auto& i : code.original)
            if (i.mnemonic.rfind("TryGetById", 0) == 0 && i.operands.size() >= 4 &&
                i.operands[3].u32 < self.strings_wtf8().size() &&
                !code.nest->hidesGlobal(self.strings_wtf8()[i.operands[3].u32]))
                annots[i.offset].globalName = self.strings_wtf8()[i.operands[3].u32];
    for (const auto& i : code.original)
        if (i.mnemonic == "GetClosureEnvironment")
            if (const auto env = self.closure_environment(code.index, i.offset))
                annots[i.offset].drop = !code.nest || code.nest->inThisCopy(*env);  // its variables have names
    for (const auto& a : self.env_accesses(code.index)) {
        if (a.resolved && unread.count(a.env)) annots[a.offset].drop = true;
        else {
            InstrAnnot& an = annots[a.offset];
            an.slotName = names.slot(a);
            if (code.nest && !an.slotName.empty()) an.variable = code.nest->variable(a.env, a.slot);
        }
    }
    for (const auto& rc : self.resolved_calls(code.index))
        if (rc.via == ResolvedCall::Via::Export) {
            auto& an = annots[rc.offset];
            const std::string target = "-> func[" + std::to_string(rc.callee) + "] " +
                                       commentText(self.functions()[rc.callee].name);
            an.comment = an.comment.empty() ? target : an.comment + ", " + target;
        }

    // Calls the value analysis already names as base.m(...) keep that form.
    for (auto& [off, an] : annots)
        if (an.methodCall) an.methodId.reset();
}

// "show source" directive (see Function Source Table): Hermes kept the
// function's original source, which beats any decompilation.
NodePtr originalSource(const FunctionInfo& fi) {
    return js::block(js::list(
        js::note("func[" + std::to_string(fi.index) + "] " + commentText(fi.name) +
                 " \xe2\x80\x94 ORIGINAL SOURCE, NOT decompiled"),
        js::note("Recovered verbatim from Hermes' Function Source Table "
                 "(\"show source\" directive) \xe2\x80\x94 comments and formatting are the author's."),
        js::line(js::code(fi.preservedSource))));
}

struct ParameterList {
    std::string text;
    bool simple = true;  // no default values and no rest parameter
};

// `counted`: how many the header counts. `rest`: the index of the rest parameter.
// `keepLength`: write the others so that `length` is the original one.
ParameterList parameterList(const std::vector<std::string>& names, uint32_t counted,
                            std::optional<uint32_t> rest, bool keepLength) {
    ParameterList list;
    for (uint32_t i = 0; i < names.size(); i++) {
        if (i > 0) list.text += ", ";
        if (rest && i == *rest) {
            list.text += "..." + names[i];
            list.simple = false;
        } else if (i >= counted && keepLength) {
            // A parameter from the first default value on: not counted in `length`.
            // The body computes the actual default.
            list.text += names[i] + " = undefined";
            list.simple = false;
        } else {
            list.text += names[i];
        }
    }
    return list;
}

NodePtr decompileFunction(const HBCFile& self, uint32_t functionIndex, NestedScopes* nest, bool clean,
                          bool creationVisible, const LoweredParts* lowered, const Heritage* heritage) {
    const bool isInner = nest && !nest->active.empty();  // written as a function expression
    const auto& funcs = self.functions();
    if (functionIndex >= funcs.size()) {
        throw std::out_of_range(
            "decompile: function index " + std::to_string(functionIndex) +
            " out of range (functionCount=" + std::to_string(funcs.size()) + ")");
    }

    if (!lowered)
        if (const auto parts = loweredParts(self, functionIndex);
            parts && !(funcs[functionIndex].hasPreservedSource && !funcs[functionIndex].sourceIsHidden && !isInner)) {
            NodePtr code = decompileFunction(self, parts->body, nest, clean, creationVisible, &*parts);
            // Not if something does read a variable of the functions left out.
            if (code &&
                (!nest || (nest->declaredBy(parts->function).empty() && nest->declaredBy(parts->shell).empty())))
                return code;
        }
    const FunctionInfo& fi = funcs[functionIndex];
    const uint32_t shownIndex = lowered ? lowered->function : functionIndex;
    const FunctionInfo& shown = funcs[shownIndex];  // the one the code outside knows

    if (fi.hasPreservedSource && !fi.sourceIsHidden && !isInner) return originalSource(fi);

    const auto& original = self.disasm(functionIndex);
    // The body of a generator on v98+: from here on as on v94-96.
    auto step = rebuildStepGenerator(self, functionIndex);
    if (!step) step = foldYieldStars(self, functionIndex);
    const auto& instrs = step ? step->instrs : original;
    // Generator resume edges (SaveGenerator block -> its resume point) let the
    // structurer reconstruct `function*`/`yield`; a non-generator has no
    // SaveGenerator, so this adds no edges there.
    const auto cfgData = step ? step->cfg
                              : buildCFG(instrs, fi.bytecodeSizeInBytes, self.version(),
                                         fi.exceptionHandlers, /*generatorResume=*/true);
    const auto& handlers = step ? step->handlers : fi.exceptionHandlers;
    const auto& handlersAt = step ? std::vector<ExceptionHandlerInfo>{} : fi.exceptionHandlers;

    const FormatVersion* format = formatForVersion(self.version());
    const int64_t extra = format->callerExtraRegisters();
    const int64_t thisReg = static_cast<int64_t>(fi.frameSize) - extra - 1;  // < 0: makes no calls
    const uint32_t headerParams = shown.paramCount > 0 ? shown.paramCount - 1 : 0;  // paramCount includes `this`

    std::unordered_map<uint32_t, InstrAnnot> annots;
    annotateBuiltinArgs(cfgData, thisReg, format, annots);
    const std::optional<uint32_t> rest = restParameter(cfgData, headerParams, format, annots);
    // Without a rest parameter, copyRestArgs is written on top of `arguments`,
    // as is applyArguments.
    const bool copiesArguments = std::any_of(instrs.begin(), instrs.end(), [&](const Instruction& i) {
        return (!rest && isRestArgsCopy(i, format)) ||
               calledBuiltin(i, format) == "HermesBuiltin.applyArguments";
    });

    // A Metro factory's parameters are (global, require, importDefault,
    // importAll, module, exports, dependencyMap).
    const bool isFactory = self.factory_module(functionIndex).has_value();
    auto regNames = buildRegNames(fi, instrs, !cfgData.blocks.empty() &&
                                              cfgData.blocks[cfgData.entryId].isLoopHeader, copiesArguments, isFactory);

    auto paramName = [&](uint32_t jsIndex) -> std::string {  // 0-based JS parameter
        if (isFactory && jsIndex + 1 < 8) return kFactoryParamNames[jsIndex + 1];
        return "param_" + std::to_string(jsIndex);
    };
    if (isFactory)
        for (auto& n : regNames)
            if (n.rfind("param_", 0) == 0) n = paramName(std::stoul(n.substr(6)));

    // Names of the function's OWN scope variables, and the register of its
    // environment (from its first CreateEnvironment). Outer scopes aren't resolved.
    std::vector<std::string> envSlotNames;
    if (fi.hasDebugInfo)
        for (const auto& v : self.scope_variables(functionIndex)) envSlotNames.push_back(v.name);

    int64_t ownEnvReg = -1;
    for (const auto& instr : instrs) {
        if (instr.mnemonic == "CreateEnvironment" && !instr.operands.empty()) {
            ownEnvReg = instr.operands[0].u32;
            break;
        }
    }

    const FunctionCode shared{self, functionIndex, fi, original, cfgData, step.has_value(), handlersAt,
                              thisReg, format, envSlotNames, nest, heritage};
    const std::set<uint32_t> loopScopes = nest ? scopesInLoops(cfgData) : std::set<uint32_t>{};
    annotateFunction(shared, annots);
    for (uint32_t offset : loopScopes) annots[offset].newScope = offset;

    std::vector<std::string> paramNames;
    // A function can read more parameters than its header counts (the step
    // function of a v98+ generator does).
    uint32_t jsParams = rest ? *rest + 1 : headerParams;
    for (const auto& instr : instrs)
        if (const auto index = loadedParam(instr)) jsParams = std::max(jsParams, std::min(*index, 255u));
    for (uint32_t i = 0; i < jsParams; i++) paramNames.push_back(paramName(i));

    DecompileContext ctx{regNames, funcs, self.strings_wtf8(), envSlotNames, ownEnvReg,
                         self.array_buffer(), self.obj_key_buffer(), self.obj_value_buffer(), self.bigints(), &annots,
                         &paramNames, thisReg, format, {}};
    ctx.inDerivedConstructor = heritage && heritage->parent;
    if (nest) ctx.resumedWithFlag = [&](uint32_t f) { return nest->resumedWithFlag.count(f) != 0; };
    if (nest)
        ctx.closure = [&](const Instruction& at, uint32_t child) -> NodePtr {
            if (!nest->inlined(child)) return nullptr;
            const size_t outside = nest->standsFor.size();
            nest->enterCopy(child, self.captured_environment(child), self.closure_environment(functionIndex, at.offset));
            // The body of a generator is only ever called by the generator object.
            Heritage heritage;
            if (at.mnemonic.rfind("CreateDerivedClass", 0) == 0)
                heritage = {at.operands[3].u32, regName(ctx, at.operands[3].u32)};
            const bool isClass = isClassCreation(at.mnemonic);
            NodePtr made = decompileFunction(self, child, nest, clean, isClass || isClosureCreation(at.mnemonic), nullptr,
                                             isClass ? &heritage : nullptr);
            nest->standsFor.resize(outside);
            return made;
        };

    std::vector<SourceLocation> srcLocs;
    if (fi.hasDebugInfo) srcLocs = self.source_locations(functionIndex);
    // The instructions made by rebuildStepGenerator are past the end: no line.
    if (!srcLocs.empty()) { srcLocs.push_back({}); srcLocs.back().address = fi.bytecodeSizeInBytes; }

    // Declare the scope variables, or `count = ...;` would assign to an
    // undeclared identifier (ReferenceError in strict mode).
    Lines body;
    std::string declared;
    for (const auto& name : envSlotNames) {
        if (!isValidIdentifier(name)) continue;
        if (!declared.empty()) declared += ", ";
        declared += name;
    }
    // A generator inner function starts its body with StartGenerator; this drives
    // both the `function*` keyword and the yield/resume reconstruction.
    const bool isGenerator =
        cfgData.entryId < cfgData.blocks.size() &&
        !cfgData.blocks[cfgData.entryId].instructions.empty() &&
        cfgData.blocks[cfgData.entryId].instructions[0].mnemonic == "StartGenerator";

    if (nest) {
        nest->active.push_back(functionIndex);
        nest->mentioned.emplace_back();
    }
    bool resumedWithFlag = false;
    Lines code =
        structureCFG(cfgData, handlers, srcLocs, ctx,
                     {isGenerator, lowered && lowered->async, lowered && lowered->setupYield}, &resumedWithFlag);
    NameSet taken;  // the names in the functions inside this one, and then in this one
    if (nest) {
        nest->active.pop_back();
        taken = std::move(nest->mentioned.back());
        nest->mentioned.pop_back();
    }
    bool sharedScope = false;
    std::string lastScopes;  // see declareInLoop
    for (uint32_t offset : loopScopes) {
        const EnvKey env = nest->actual({functionIndex, offset});
        std::optional<std::string> placed;
        // Not in code that isn't in blocks: as if it were not known when a turn ends.
        const std::string object = "f" + std::to_string(env.function) + "_scope" + std::to_string(env.offset);
        if (!isUnstructured(code)) placed = declareInLoop(code, offset, nest->variables(env), object);
        if (placed && !placed->empty()) lastScopes += ", " + *placed;
        if (placed) nest->declaredInLoop.insert(env);
        else nest->declaredInLoop.erase(env);
        sharedScope |= !placed;
    }
    if (lowered && resumedWithFlag) return nullptr;
    if (nest && resumedWithFlag) nest->resumedWithFlag.insert(functionIndex);
    std::string registers;  // to declare here
    if (nest) {
        declared = nest->declaredBy(functionIndex) + lastScopes;
        if (declared.rfind(", ", 0) == 0) declared.erase(0, 2);
    }
    if (clean) {
        const CleanupFacts facts{regNames, paramNames, fi.isStrictMode, ctx.inDerivedConstructor};
        taken.addFrom(declared);
        for (const auto& name : paramNames) taken.add(name);
        taken.add(shown.name);  // else the function could not have it, see functionExpression()
        if (!isUnstructured(code, false)) {
            cleanUp(code, facts, taken);
        } else {
            registers = registersIn(code);
            taken.addFrom(code, facts);
        }
        if (isInner) nest->mentioned.back().add(taken);
    }

    const std::string keyword = lowered && lowered->async ? "async function" : isGenerator ? "function*" : "function";
    const auto [params, simpleParams] =
        parameterList(paramNames, headerParams, rest, creationVisible && (nest || rest));

    // "use strict" is a SyntaxError in a function with such parameters: it goes
    // in one around it.
    bool strictAround = false;
    auto strict = [&](NodePtr function) {
        return strictAround ? js::raw("(function() { \"use strict\"; return %a; })()", js::list(std::move(function)))
                            : std::move(function);
    };
    if (nest) {
        const bool strictParent = isInner && funcs[nest->active.back()].isStrictMode;
        if (fi.isStrictMode && !strictParent && !heritage) {
            if (simpleParams) body.push_back(js::line(js::expression(js::literal("\"use strict\""))));
            else strictAround = true;
        }
        if (!clean) registers = mentionedRegisters(instrs, regNames, thisReg);
        if (!registers.empty()) body.push_back(js::line(js::node(js::Kind::Var, registers)));
        if (sharedScope)
            body.push_back(js::note("note: a captured scope is created once per iteration, shown here as shared"));
    }
    if (!declared.empty()) body.push_back(js::line(js::node(js::Kind::Let, declared)));
    if (resumedWithFlag)
        body.push_back(js::note("each yield gives [value, returning]: returning is true on .return(value)"));
    for (auto& line : code) body.push_back(std::move(line));

    if (isInner) {
        const std::string opening = " {  // func[" + std::to_string(shownIndex) + "] " + commentText(shown.name) +
                                    (lowered ? ", body in func[" + std::to_string(functionIndex) + "]" : "");
        NodePtr block = js::block(std::move(body));
        if (heritage) return classExpression(fi, *heritage, "(" + params + ")" + opening, std::move(block));
        if (lowered) return strict(functionExpression(shown, params, opening, std::move(block), true, keyword));
        if (isGenerator || !creationVisible)
            return strict(js::node(js::Kind::Function, keyword + "(" + params + ")" + opening, js::list(std::move(block)),
                                   isGenerator ? 1 : 0));
        return strict(functionExpression(fi, params, opening, std::move(block), usesOwnThis(instrs) || copiesArguments));
    }

    // CallDirect is rare in RN: user functions are mostly closures (CreateClosure*).
    const bool calledDirectly = self.called_directly(shownIndex);

    const auto module = self.factory_module(shownIndex);
    const std::string name = functionRefName(funcs, shownIndex);

    Lines out;
    out.push_back(js::note("func[" + std::to_string(shownIndex) + "] " + commentText(shown.name) + " \xe2\x80\x94 decompiled by hermit"));
    if (lowered)
        out.push_back(js::note(std::string(lowered->async ? "async function" : "generator") + ", body in func[" + std::to_string(functionIndex) + "]"));
    out.push_back(js::note("paramCount = " + std::to_string(shown.paramCount) + " (this + " + std::to_string(jsParams) +
                           (jsParams == 1 ? " param" : " params") + "), JS params = " + std::to_string(jsParams)));
    if (module && static_cast<int32_t>(*module) >= 0) out.push_back(js::note("module #" + std::to_string(*module)));

    const bool declaration = calledDirectly && !strictAround;
    NodePtr function = js::node(js::Kind::Function, keyword + (declaration ? " " + name : "") + "(" + params + ") {",
                                js::list(js::block(std::move(body))));
    out.push_back(js::line(declaration ? std::move(function)
                                       : js::raw("const " + name + " = %a", js::list(strict(std::move(function))))));
    return js::block(std::move(out));
}

} // namespace

} // namespace hbc
