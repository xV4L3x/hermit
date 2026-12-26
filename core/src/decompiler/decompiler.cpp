// Decompiler: HBCFile::decompile(), which puts together the analyses, the
// structurer and the expression emitter. Uses only HBCFile's public API.

#include "decompiler/decompiler.h"
#include "decompiler/expression.h"
#include "decompiler/local_facts.h"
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
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hbc {

namespace {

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
        used.insert({e, slot});
        return (loopScopes.count(e) ? std::string(1, IN_LOOP) : "") + name(e, slot);
    }

    // The variables of `env` seen so far.
    std::vector<std::string> variables(const EnvKey& env) const {
        std::vector<std::string> out;
        for (auto it = used.lower_bound({env, 0}); it != used.end() && it->first == env; ++it)
            out.push_back(name(env, it->second));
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
        std::string out;
        const EnvKey* last = nullptr;  // `used` is sorted by environment
        bool here = false;
        for (const auto& [env, slot] : used) {
            if (!last || !(*last == env)) here = !declaredInLoop.count(env) && declaringFunction(env) == function;
            last = &env;
            if (here) out += (out.empty() ? "" : ", ") + name(env, slot);
        }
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
    // Environments created in a loop of a function being written. Their variables
    // have IN_LOOP before the name until declareInLoop() has placed them.
    static constexpr char IN_LOOP = '\x01', CREATED = '\x02';
    std::set<EnvKey> loopScopes;
    std::set<EnvKey> declaredInLoop;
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
    std::set<std::pair<EnvKey, uint32_t>> used;   // the ones written so far
    std::map<std::string, uint32_t> uses;
    std::set<std::string> globalVars;  // written as `var` in the global function
};

// `var r0, r1, ...;` for the registers the body mentions.
std::string declareRegisters(const std::vector<Instruction>& instrs,
                             const std::vector<std::string>& regNames, int64_t thisReg) {
    std::set<uint32_t> regs;
    for (const auto& instr : instrs) {
        const std::string& mn = instr.mnemonic;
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
    return out.empty() ? "" : "  var " + out + ";\n";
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

// Writes the variables of an environment that is new at each turn of a loop: a
// `let` in the block that is left before the loop creates the next one. `mark`: the
// line where the environment is created. If the function goes on using it after the
// loop, they become properties of an object, which has a second name outside.
// Returns what is to be declared for the whole function, or nullopt if it can't be
// done. The code is one statement per line, indented by block.
std::optional<std::string> declareInLoop(std::string& code, const std::string& mark,
                                         const std::vector<std::string>& variables, const EnvKey& env) {
    std::vector<std::string> lines;
    std::istringstream in(code);
    for (std::string l; std::getline(in, l);) lines.push_back(std::move(l));
    auto indent = [&](size_t i) { return lines[i].find_first_not_of(' '); };  // npos: empty line
    auto inside = [&](size_t i, size_t depth) { return indent(i) == std::string::npos || indent(i) >= depth; };
    // Where the statement starts, after its label if it has one.
    auto statementAt = [&](size_t i) {
        const size_t at = indent(i);
        size_t end = at + 1;
        while (end < lines[i].size() && isAsciiDigit(lines[i][end])) end++;
        return lines[i][at] == 'L' && end > at + 1 && lines[i].compare(end, 2, ": ") == 0 ? end + 2 : at;
    };
    auto startsWithAny = [&](size_t i, std::initializer_list<const char*> texts) {
        const size_t at = statementAt(i);
        return std::any_of(texts.begin(), texts.end(), [&](const char* t) { return lines[i].compare(at, strlen(t), t) == 0; });
    };
    // Position of the variable in the line, from `p` on.
    auto findUse = [&](const std::string& l, const std::string& v, size_t p) {
        const std::string marked = NestedScopes::IN_LOOP + v;
        for (p = l.find(marked, p); p != std::string::npos; p = l.find(marked, p + 1)) {
            const size_t end = p + marked.size();
            if (end == l.size() || !(isAsciiLetter(l[end]) || isAsciiDigit(l[end]) || l[end] == '_' || l[end] == '$')) break;
        }
        return p;
    };

    std::set<size_t> marks, uses;
    for (size_t i = 0; i < lines.size(); i++) {
        if (indent(i) != std::string::npos && lines[i].compare(indent(i), std::string::npos, mark) == 0) marks.insert(i);
        for (const auto& v : variables)
            if (findUse(lines[i], v, 0) != std::string::npos) uses.insert(i);
    }
    if (marks.empty()) return uses.empty() ? std::optional<std::string>("") : std::nullopt;

    // The smallest block around each mark that holds every use, up to the body of the
    // loop. `first`: where the declaration goes.
    struct Block { size_t first, last; };
    std::vector<Block> blocks;
    for (size_t m : marks) {
        Block b{m, m};
        for (size_t depth = indent(m);; depth = indent(b.first - 1)) {
            const size_t from = b.first;
            while (b.first > 0 && inside(b.first - 1, depth)) b.first--;
            while (b.last + 1 < lines.size() && inside(b.last + 1, depth)) b.last++;
            if (b.first == 0) return std::nullopt;  // not in a loop that was recognised
            // Nothing can be declared for all the cases inside the switch.
            const bool notScope = startsWithAny(b.first - 1, {"case ", "default:", "switch ("});
            auto holdsAll = [&](size_t first) {
                return !notScope && (uses.empty() || (*uses.begin() >= first && *uses.rbegin() <= b.last));
            };
            auto other = marks.lower_bound(b.first);
            if (other != marks.end() && *other == m) ++other;
            const bool alone = other == marks.end() || *other > b.last;
            if (from == m && alone && holdsAll(m)) { b.first = m; break; }
            // Any other block may be a loop.
            const bool once = notScope || startsWithAny(b.first - 1, {"if (", "} else", "try {", "} catch", "} finally", "{"});
            if (holdsAll(b.first) || !once) break;
        }
        blocks.push_back(b);
    }
    auto inBlock = [&](size_t i) {
        return std::any_of(blocks.begin(), blocks.end(), [&](const Block& b) { return i >= b.first && i <= b.last; });
    };
    bool usedAfter = false;
    for (size_t u : uses) {
        if (inBlock(u)) continue;
        usedAfter = true;
        // A closure made there would have to keep the object of that moment.
        for (size_t i = u, depth = indent(u); i-- > 0 && depth > 0;) {
            if (inside(i, depth)) continue;
            depth = indent(i);
            const size_t text = statementAt(i);
            static const char* const CONTROL[] = {"if (", "} else", "try {", "} catch", "} finally", "switch (", "case ",
                                                  "default:", "while (", "do {", "for (", "{"};
            if (std::none_of(std::begin(CONTROL), std::end(CONTROL), [&](const char* t) { return lines[i].compare(text, strlen(t), t) == 0; }))
                return std::nullopt;
        }
    }

    const std::string f = "f" + std::to_string(env.function);
    const std::string object = f + "_scope" + std::to_string(env.offset), last = object + "_last";
    std::string declaration;
    for (const auto& v : variables) declaration += (declaration.empty() ? "let " : ", ") + v;
    if (usedAfter) declaration = "let " + object + ";";
    else if (!declaration.empty()) declaration += ";";
    auto property = [&](const std::string& v) {
        for (const std::string& prefix : {f + "_env" + std::to_string(env.offset) + "_", f + "_"})
            if (v.rfind(prefix, 0) == 0) return v.substr(prefix.size());
        return v;
    };

    std::set<size_t> before;
    for (const Block& b : blocks) before.insert(b.first);
    code.clear();
    for (size_t i = 0; i < lines.size(); i++) {
        if (before.count(i) && !declaration.empty()) {
            size_t k = i;
            while (indent(k) == std::string::npos) k++;
            code += std::string(indent(k), ' ') + declaration + "\n";
        }
        if (marks.count(i)) {
            if (usedAfter) code += std::string(indent(i), ' ') + object + " = " + last + " = {};\n";
            continue;
        }
        if (usedAfter && uses.count(i))
            for (const auto& v : variables)
                for (size_t p = findUse(lines[i], v, 0); p != std::string::npos; p = findUse(lines[i], v, p))
                    lines[i].replace(p, v.size() + 1, (inBlock(i) ? object : last) + "." + property(v));
        code += lines[i] + "\n";
    }
    return usedAfter ? last : "";
}

// Whether an arrow function would find another `this`, `arguments` or `new.target`.
bool usesOwnThis(const std::vector<Instruction>& instrs) {
    return std::any_of(instrs.begin(), instrs.end(), [](const Instruction& i) {
        const std::string& mn = i.mnemonic;
        return loadedParam(i) == std::optional<uint32_t>(0) || mn.rfind("LoadThis", 0) == 0 ||
               mn.find("Arguments") != std::string::npos || mn == "GetNewTarget" ||
               (isClosureOrGenerator(mn) && !isClosureCreation(mn));  // passes both on
    });
}

bool mentions(const std::string& code, const std::string& name) {
    auto inName = [&](size_t i) {
        return i < code.size() && (isAsciiLetter(code[i]) || isAsciiDigit(code[i]) || code[i] == '_' || code[i] == '$');
    };
    for (size_t i = code.find(name); i != std::string::npos; i = code.find(name, i + 1))
        if (!(i > 0 && inName(i - 1)) && !inName(i + name.size())) return true;
    return false;
}

// A closure with the `name` of the original, and which `new` refuses if it did
// there (arrows and methods). `rest`: from the parameters on.
std::string functionExpression(const FunctionInfo& fi, const std::string& params, const std::string& rest,
                               const std::string& body, bool ownThis, const std::string& keyword = "function") {
    // `new` refuses an async function by itself.
    const bool constructs = !fi.prohibitConstruct || keyword != "function";
    const std::string arrow = "(" + params + ") => " + rest.substr(params.size() + 3);
    if (isAnonymous(fi)) {
        // Not a plain `r1 = function...`, which would be named "r1".
        if (constructs) return "(0, " + keyword + rest + ")";
        if (!ownThis) return "(0, " + arrow + ")";
        return "({\"\"" + rest + "})[\"\"]";
    }
    // The name of a function expression is a variable of its body: only if that
    // hides nothing.
    if (constructs && isValidIdentifier(fi.name) && fi.name != "eval" && fi.name != "arguments" &&
        !mentions(body, fi.name)) return keyword + " " + fi.name + rest;
    std::string key = isIdentifierName(fi.name) ? fi.name : jsStringLiteral(fi.name);
    if ((constructs || !ownThis) && fi.name == "__proto__") key = "[\"__proto__\"]";
    const std::string value = constructs ? ": " + keyword + rest : ownThis ? rest : ": " + arrow;
    return "({" + key + value + "})" + propAccess("", fi.name);
}

// The class with this constructor. `rest`: from its parameters on.
std::string classExpression(const FunctionInfo& fi, const std::string& heritage, const std::string& rest,
                            const std::string& body) {
    std::string constructor = "\n  constructor";
    for (char c : rest) { constructor += c; if (c == '\n') constructor += "  "; }
    const std::string text = heritage + " {" + constructor + "\n}";
    if (isAnonymous(fi)) return "(0, class" + text + ")";
    // Class code is strict, where more names are reserved.
    static const std::unordered_set<std::string> RESERVED = {
        "eval", "arguments", "let", "static", "yield", "await", "implements", "interface", "package",
        "private", "protected", "public"};
    if (isValidIdentifier(fi.name) && !RESERVED.count(fi.name) && !mentions(body, fi.name))
        return "class " + fi.name + text;
    const std::string key = fi.name == "__proto__" ? "[\"__proto__\"]"
                          : isIdentifierName(fi.name) ? fi.name : jsStringLiteral(fi.name);
    return "({" + key + ": class" + text + "})" + propAccess("", fi.name);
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
            const std::string& mn = i.mnemonic;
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
// `heritage`: it is the constructor of a class, which extends this ("" if none).
// Returns "" if it can't be written as one function.
std::string decompileFunction(const HBCFile& self, uint32_t functionIndex, NestedScopes* nest,
                              bool creationVisible = true, const LoweredParts* lowered = nullptr,
                              const std::string* heritage = nullptr);

} // namespace

std::string HBCFile::decompile(uint32_t functionIndex, bool nested) const {
    std::string code;
    if (nested) {
        NestedScopes scopes(*this, functionIndex);
        code = decompileFunction(*this, functionIndex, &scopes);
    } else {
        code = decompileFunction(*this, functionIndex, nullptr);
    }
    std::replace(code.begin(), code.end(), KEPT_NEWLINE, '\n');
    return code;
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
    const std::string*                       heritage;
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
        const std::string& mn = instr.mnemonic;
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
        if (code.heritage->empty()) annotateThis(cfg, self.strings(), annots);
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
        else annots[a.offset].slotName = names.slot(a);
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
std::string originalSource(const FunctionInfo& fi) {
    return "// func[" + std::to_string(fi.index) + "] " + commentText(fi.name) +
           " \xe2\x80\x94 ORIGINAL SOURCE, NOT decompiled\n"
           "// Recovered verbatim from Hermes' Function Source Table "
           "(\"show source\" directive) \xe2\x80\x94 comments and formatting are the author's.\n" +
           fi.preservedSource + "\n";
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

std::string decompileFunction(const HBCFile& self, uint32_t functionIndex, NestedScopes* nest,
                              bool creationVisible, const LoweredParts* lowered, const std::string* heritage) {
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
            std::string code = decompileFunction(self, parts->body, nest, creationVisible, &*parts);
            // Not if something does read a variable of the functions left out.
            if (!code.empty() &&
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
    for (uint32_t offset : loopScopes) nest->loopScopes.insert(nest->actual({functionIndex, offset}));
    annotateFunction(shared, annots);
    auto scopeMark = [](uint32_t offset) { return NestedScopes::CREATED + std::to_string(offset) + ";"; };
    for (uint32_t offset : loopScopes) annots[offset].newScope = scopeMark(offset);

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
    ctx.inDerivedConstructor = heritage && !heritage->empty();
    if (nest) ctx.resumedWithFlag = [&](uint32_t f) { return nest->resumedWithFlag.count(f) != 0; };
    if (nest)
        ctx.closureText = [&](const Instruction& at, uint32_t child) -> std::string {
            if (!nest->inlined(child)) return "";
            const size_t outside = nest->standsFor.size();
            nest->enterCopy(child, self.captured_environment(child), self.closure_environment(functionIndex, at.offset));
            // The body of a generator is only ever called by the generator object.
            std::string heritage;
            if (at.mnemonic.rfind("CreateDerivedClass", 0) == 0) heritage = " extends " + regName(ctx, at.operands[3].u32);
            const bool isClass = isClassCreation(at.mnemonic);
            std::string text = decompileFunction(self, child, nest, isClass || isClosureCreation(at.mnemonic), nullptr,
                                                 isClass ? &heritage : nullptr);
            nest->standsFor.resize(outside);
            return text;
        };

    std::vector<SourceLocation> srcLocs;
    if (fi.hasDebugInfo) srcLocs = self.source_locations(functionIndex);
    // The instructions made by rebuildStepGenerator are past the end: no line.
    if (!srcLocs.empty()) { srcLocs.push_back({}); srcLocs.back().address = fi.bytecodeSizeInBytes; }

    // Declare the scope variables, or `count = ...;` would assign to an
    // undeclared identifier (ReferenceError in strict mode).
    std::string body;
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

    if (nest) nest->active.push_back(functionIndex);
    bool resumedWithFlag = false;
    std::string code =
        structureCFG(cfgData, handlers, srcLocs, ctx,
                     {isGenerator, lowered && lowered->async, lowered && lowered->setupYield}, &resumedWithFlag);
    if (nest) nest->active.pop_back();
    bool sharedScope = false;
    std::string lastScopes;  // see declareInLoop
    for (uint32_t offset : loopScopes) {
        const EnvKey env = nest->actual({functionIndex, offset});
        std::optional<std::string> placed;
        if (code.find("// unstructured region") == std::string::npos)
            placed = declareInLoop(code, scopeMark(offset), nest->variables(env), env);
        if (placed && !placed->empty()) lastScopes += ", " + *placed;
        if (placed) nest->declaredInLoop.insert(env);
        else nest->declaredInLoop.erase(env);
        sharedScope |= !placed;
        nest->loopScopes.erase(env);
        for (const auto& v : nest->variables(env))
            for (size_t p = code.find(NestedScopes::IN_LOOP + v); p != std::string::npos; p = code.find(NestedScopes::IN_LOOP + v, p))
                code.erase(p, 1);
        for (size_t p = code.find(scopeMark(offset)); p != std::string::npos; p = code.find(scopeMark(offset))) {
            const size_t start = code.rfind('\n', p) + 1;  // npos + 1 == 0
            code.erase(start, code.find('\n', p) + 1 - start);
        }
    }
    if (lowered && resumedWithFlag) return "";
    if (nest && resumedWithFlag) nest->resumedWithFlag.insert(functionIndex);

    const std::string keyword = lowered && lowered->async ? "async function" : isGenerator ? "function*" : "function";
    const auto [params, simpleParams] =
        parameterList(paramNames, headerParams, rest, creationVisible && (nest || rest));

    // "use strict" is a SyntaxError in a function with such parameters: it goes
    // in one around it.
    std::string strictOpen, strictClose;
    if (nest) {
        const bool strictParent = isInner && funcs[nest->active.back()].isStrictMode;
        if (fi.isStrictMode && !strictParent && !heritage) {
            if (simpleParams) body += "  \"use strict\";\n";
            else { strictOpen = "(function() { \"use strict\"; return "; strictClose = "; })()"; }
        }
        declared = nest->declaredBy(functionIndex) + lastScopes;
        if (declared.rfind(", ", 0) == 0) declared.erase(0, 2);
        body += declareRegisters(instrs, regNames, thisReg);
        if (sharedScope)
            body += "  // note: a captured scope is created once per iteration, shown here as shared\n";
    }
    if (!declared.empty()) body += "  let " + declared + ";\n";
    if (resumedWithFlag)
        body += "  // each yield gives [value, returning]: returning is true on .return(value)\n";
    body += code;

    if (isInner) {
        const std::string rest = "(" + params + ") {  // func[" + std::to_string(shownIndex) + "] " +
                                 commentText(shown.name) + (lowered ? ", body in func[" + std::to_string(functionIndex) + "]" : "") +
                                 "\n" + body + "}";
        if (heritage) return classExpression(fi, *heritage, rest, body);
        if (lowered) return strictOpen + functionExpression(shown, params, rest, body, true, keyword) + strictClose;
        if (isGenerator || !creationVisible)
            return strictOpen + keyword + rest + strictClose;
        return strictOpen + functionExpression(fi, params, rest, body, usesOwnThis(instrs) || copiesArguments) +
               strictClose;
    }

    // CallDirect is rare in RN: user functions are mostly closures (CreateClosure*).
    const bool calledDirectly = self.called_directly(shownIndex);

    const auto module = self.factory_module(shownIndex);
    const std::string name = functionRefName(funcs, shownIndex);

    std::ostringstream out;
    out << "// func[" << shownIndex << "] " << commentText(shown.name) << " \xe2\x80\x94 decompiled by hermit\n";
    if (lowered) out << (lowered->async ? "// async function" : "// generator") << ", body in func[" << functionIndex << "]\n";
    out << "// paramCount = " << shown.paramCount << " (this + " << jsParams
        << (jsParams == 1 ? " param" : " params") << "), JS params = " << jsParams << "\n";
    if (module && static_cast<int32_t>(*module) >= 0) out << "// module #" << *module << "\n";

    if (calledDirectly && strictOpen.empty())
        out << keyword << " " << name << "(" << params << ") {\n";
    else
        out << "const " << name << " = " << strictOpen << keyword << "(" << params << ") {\n";
    out << body;
    out << "}" << strictClose << "\n";

    return out.str();
}

} // namespace

} // namespace hbc
