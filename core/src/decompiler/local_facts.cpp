#include "decompiler/local_facts.h"

#include "analysis/dataflow.h"
#include "format/opcode_categories.h"
#include "hbc/format_version.h"
#include "util/slp.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace hbc {

FrameArgs frameArgs(const Instruction& instr) {
    const auto& ops = instr.operands;
    const std::string& mn = instr.mnemonic;
    if (ops.size() < 3) return {};
    if (mn == "Call" || mn == "CallLong" || mn == "Construct" || mn == "ConstructLong")
        return {true, ops[2].u32, true};
    if (mn == "CallDirect" || mn == "CallDirectLongIndex") return {true, ops[1].u32, true};
    if (mn == "CallBuiltin" || mn == "CallBuiltinLong") return {true, ops[2].u32, false};
    if (mn == "CallWithNewTarget" && ops.size() >= 4) return {true, ops[3].u32, true};
    return {};
}

namespace {

bool startsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool readsRegister(const Instruction& instr, uint32_t reg, int64_t thisReg) {
    const auto written = writtenRegisters(instr);
    for (size_t i = 0; i < instr.operands.size(); ++i) {
        const Operand& op = instr.operands[i];
        if (!isRegisterOperand(op) || op.u32 != reg || (i == 1 && isClassCreation(instr.mnemonic))) continue;
        if (i > 0 || written.empty() || written.front() != reg) return true;
    }
    const FrameArgs args = frameArgs(instr);
    return args.used && static_cast<int64_t>(reg) <= thisReg &&
           thisReg - static_cast<int64_t>(reg) < static_cast<int64_t>(args.count);
}

using Blocks = std::map<uint32_t, const BasicBlock*>;  // by id

Blocks blocksById(const CFGData& cfg) {
    Blocks blocks;
    for (const auto& bb : cfg.blocks) blocks[bb.id] = &bb;
    return blocks;
}

// True if some path starting after instruction `from` of `block` reads `reg`
// before overwriting it.
bool mayBeRead(const Blocks& blocks, const BasicBlock& block, size_t from,
               uint32_t reg, int64_t thisReg) {
    std::set<uint32_t> seen;
    std::vector<std::pair<const BasicBlock*, size_t>> work{{&block, from}};
    while (!work.empty()) {
        const auto [bb, start] = work.back();
        work.pop_back();
        bool overwritten = false;
        for (size_t i = start; i < bb->instructions.size() && !overwritten; ++i) {
            if (readsRegister(bb->instructions[i], reg, thisReg)) return true;
            const auto written = writtenRegisters(bb->instructions[i]);
            overwritten = std::find(written.begin(), written.end(), reg) != written.end();
        }
        if (overwritten) continue;
        for (const auto& e : bb->successors) {
            auto it = blocks.find(e.targetId);
            if (it != blocks.end() && seen.insert(e.targetId).second) work.push_back({it->second, 0});
        }
    }
    return false;
}

// What a register holds, tracked within one basic block.
struct Value {
    enum Kind : uint8_t { Other, Undefined, Fresh, Prop, NewThis, Constructed, Global } kind = Other;
    uint32_t base = 0;                   // Prop: the object's value; Constructed: its `this`
    const Instruction* source = nullptr;
    size_t at = 0;                       // position of `source` in the block
    std::optional<uint32_t> parent;      // NewObjectWithParent: the prototype's value
};

} // namespace

void annotateCalls(const CFGData& cfg, int64_t thisReg,
                   const std::vector<ExceptionHandlerInfo>& handlers,
                   std::unordered_map<uint32_t, InstrAnnot>& annots) {
    auto blocks = blocksById(cfg);

    // `new` makes `this` by itself: removes the CreateThis at `created` and its
    // copy into the call frame, unless something else before `end` reads them.
    auto dropThis = [&](const BasicBlock& bb, const Value& created, const Instruction* construct,
                        size_t end, uint32_t reg) {
        if (created.source->operands[0].u32 != reg) return;
        std::vector<const Instruction*> dead{created.source};
        for (size_t k = created.at + 1; k < end; ++k) {
            const Instruction& in = bb.instructions[k];
            if (&in == construct || !readsRegister(in, reg, thisReg)) continue;
            if (in.mnemonic != "Mov" || in.operands[1].u32 != reg ||
                static_cast<int64_t>(in.operands[0].u32) != thisReg) return;
            dead.push_back(&in);
        }
        if (dead.size() > 1 && mayBeRead(blocks, bb, end, static_cast<uint32_t>(thisReg), thisReg)) return;
        for (const Instruction* d : dead) annots[d->offset].drop = true;
    };

    // Whether the call at position `at` is the only reader of the method loaded
    // by `method`, and no try range starts or ends in between.
    auto onlyReadBy = [&](const BasicBlock& bb, const Value& method, size_t at) {
        const Instruction& call = bb.instructions[at];
        const uint32_t reg = method.source->operands[0].u32;
        if (call.operands[1].u32 != reg) return false;
        for (size_t k = method.at + 1; k < at; ++k)
            if (readsRegister(bb.instructions[k], reg, thisReg)) return false;
        for (size_t k = 2; k < call.operands.size(); ++k)
            if (isRegisterOperand(call.operands[k]) && call.operands[k].u32 == reg) return false;
        const FrameArgs args = frameArgs(call);
        if (args.used && static_cast<int64_t>(reg) <= thisReg &&
            thisReg - static_cast<int64_t>(reg) < static_cast<int64_t>(args.count)) return false;
        for (const auto& h : handlers)
            for (uint32_t bound : {h.start, h.end})
                if (bound > method.source->offset && bound <= call.offset) return false;
        return call.operands[0].u32 == reg || !mayBeRead(blocks, bb, at + 1, reg, thisReg);
    };

    for (const auto& bb : cfg.blocks) {
        std::vector<Value> values;
        std::unordered_map<uint32_t, uint32_t> held;  // register -> index in values
        auto valueOf = [&](uint32_t reg) {
            auto [it, isNew] = held.try_emplace(reg, static_cast<uint32_t>(values.size()));
            if (isNew) values.push_back({});
            return it->second;
        };
        size_t sideEffect = 0;  // 1 + position of the last instruction that may replace a method
        size_t read = 0;        // 1 + position of the last property read, which may run a getter

        for (size_t i = 0; i < bb.instructions.size(); ++i) {
            const Instruction& instr = bb.instructions[i];
            const auto& ops = instr.operands;
            const std::string& mn = instr.mnemonic;
            Value result;
            result.source = &instr;
            result.at = i;

            const FrameArgs args = frameArgs(instr);
            const bool shortCall = callArgInfo(mn).isCall && ops.size() >= 3;
            if (shortCall || (args.used && args.hasThis && args.count > 0 && thisReg >= 0)) {
                const uint32_t self = valueOf(shortCall ? ops[2].u32 : static_cast<uint32_t>(thisReg));
                if (startsWith(mn, "Construct")) {
                    // Static Hermes may build `this` from the callee's prototype itself.
                    const Value made = values[self];
                    const bool fromParent = made.kind == Value::Fresh && made.parent &&
                        values[*made.parent].kind == Value::Prop &&
                        values[*made.parent].base == valueOf(ops[1].u32);
                    if (made.kind == Value::NewThis || fromParent) {
                        result.kind = Value::Constructed;
                        result.base = self;
                        // Static Hermes skips SelectObject when it knows the
                        // constructor returns nothing, and goes on using `this`.
                        const Value created = values[self];
                        const uint32_t reg = created.source->operands[0].u32;
                        if (reg != ops[0].u32 && valueOf(reg) == self &&
                            !mayBeRead(blocks, bb, i + 1, ops[0].u32, thisReg)) {
                            annots[instr.offset].newInto = reg;
                            dropThis(bb, created, &instr, i + 1, reg);
                        }
                    }
                } else if (mn == "CallWithNewTarget") {
                    if (values[self].kind == Value::NewThis) {
                        result.kind = Value::Constructed;
                        result.base = self;
                    }
                } else if (values[self].kind == Value::Undefined) {
                    annots[instr.offset].dropThis = true;
                } else if (!startsWith(mn, "CallDirect")) {
                    // The method is read again at the call, which is only the same
                    // thing if nothing could have replaced it in the meantime.
                    const Value callee = values[valueOf(ops[1].u32)];
                    if (callee.kind == Value::Prop && callee.base == self && callee.at >= sideEffect &&
                        callee.at + 1 >= read &&
                        onlyReadBy(bb, callee, i)) {
                        // Reading it once matters: it may be a getter.
                        annots[callee.source->offset].drop = true;
                        annots[instr.offset].methodId = callee.source->operands[3].u32;
                    }
                }
            } else if (mn == "SelectObject" && ops.size() >= 3) {
                // `new` already returns the object SelectObject would pick.
                const uint32_t self = valueOf(ops[1].u32);
                const Value made = values[valueOf(ops[2].u32)];
                if (made.kind == Value::Constructed && made.base == self) {
                    annots[instr.offset].selectsNew = true;
                    if (ops[1].u32 == ops[0].u32 ||
                        !mayBeRead(blocks, bb, i + 1, ops[1].u32, thisReg))
                        dropThis(bb, values[self], made.source, i, ops[1].u32);
                }
            } else if (mn == "LoadConstUndefined") {
                result.kind = Value::Undefined;
            } else if (startsWith(mn, "New")) {
                result.kind = Value::Fresh;
                if (mn == "NewObjectWithParent" && ops.size() >= 2) result.parent = valueOf(ops[1].u32);
            } else if (isGetById(mn) && ops.size() >= 4) {
                result.kind = Value::Prop;
                result.base = valueOf(ops[1].u32);
            } else if (mn == "GetGlobalObject") {
                result.kind = Value::Global;
            } else if (mn == "CreateThis" || mn == "CreateThisForNew" || mn == "CreateThisForSuper") {
                result.kind = Value::NewThis;
            }

            if (startsWith(mn, "GetBy") && ops.size() >= 2 && values[valueOf(ops[1].u32)].kind != Value::Global)
                read = i + 1;
            const bool store = startsWith(mn, "Put") || startsWith(mn, "TryPut") || startsWith(mn, "DefineOwn");
            if (store ? values[valueOf(ops[0].u32)].kind != Value::Fresh
                      : startsWith(mn, "Call") || startsWith(mn, "Construct") || startsWith(mn, "DelBy") ||
                        startsWith(mn, "DirectEval") || startsWith(mn, "Iterator") ||
                        startsWith(mn, "ResumeGenerator") || mn == "ToPropertyKey" ||
                        startsWith(mn, "CreateDerivedClass"))
                sideEffect = i + 1;

            const bool copy = isMove(mn) && ops.size() >= 2;
            const uint32_t copied = copy ? valueOf(ops[1].u32) : 0;
            for (uint32_t r : writtenRegisters(instr)) {
                if (copy) { held[r] = copied; continue; }
                held[r] = static_cast<uint32_t>(values.size());
                values.push_back(result);
            }
        }
    }
}

void annotateUninitialized(const CFGData& cfg, std::unordered_map<uint32_t, InstrAnnot>& annots) {
    auto checked = [](const Instruction& i) -> std::optional<uint32_t> {  // the register
        if ((i.mnemonic == "ThrowIfEmpty" || i.mnemonic == "ThrowIfUndefined") && i.operands.size() >= 2)
            return i.operands[1].u32;
        if (i.mnemonic == "ThrowIfThisInitialized" && !i.operands.empty()) return i.operands[0].u32;
        return std::nullopt;
    };
    if (std::none_of(cfg.blocks.begin(), cfg.blocks.end(), [&](const BasicBlock& bb) {
            return std::any_of(bb.instructions.begin(), bb.instructions.end(),
                               [&](const Instruction& i) { return checked(i).has_value(); });
        })) return;

    using Known = std::map<uint32_t, bool>;  // register -> is it empty; absent: it may be
    auto apply = [&](const Instruction& i, Known& known) {
        const std::string& mn = i.mnemonic;
        if (mn == "Catch") known.clear();  // entered from anywhere in the `try`
        std::optional<bool> value = false;
        if (mn == "LoadConstEmpty") value = true;
        else if (isEnvLoad(mn)) value.reset();
        else if (isMove(mn) && i.operands.size() >= 2) {
            auto it = known.find(i.operands[1].u32);
            value = it == known.end() ? std::nullopt : std::optional<bool>(it->second);
        }
        // Past the check, it is known.
        if (const auto r = checked(i); r && mn != "ThrowIfUndefined") known[*r] = mn == "ThrowIfThisInitialized";
        for (uint32_t r : writtenRegisters(i)) {
            if (value) known[r] = *value;
            else known.erase(r);
        }
    };
    replayBlocks(cfg, forwardDataflow(cfg, Known{}, eachInstruction(apply), intersectEqual<Known>),
                 [&](const Instruction& i, Known& known) {
        if (const auto r = checked(i); r && i.mnemonic != "ThrowIfUndefined") {
            InstrAnnot& a = annots[i.offset];
            if (auto it = known.find(*r); it != known.end()) a.isEmpty = it->second;
            const bool passes = a.isEmpty == (i.mnemonic == "ThrowIfThisInitialized");
            if (passes && (i.operands.size() < 2 || i.operands[0].u32 == *r)) a.drop = true;
        }
        apply(i, known);
    });
}

void annotateObjectLiterals(const HBCFile& self, const CFGData& cfg,
                            std::unordered_map<uint32_t, InstrAnnot>& annots) {
    const FormatVersion* format = formatForVersion(self.version());
    if (!format || !format->objectLiteralUsesShapeTable()) return;

    auto isLiteral = [](const std::string& mn) { return startsWith(mn, "NewObjectWithBuffer"); };
    auto isSlotPut = [](const std::string& mn) { return startsWith(mn, "PutOwnBySlotIdx"); };
    bool any = false;
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) any |= isLiteral(i.mnemonic);
    if (!any) return;

    const uint8_t* shapes = nullptr;
    uint32_t shapeBytes = 0;
    for (const auto& s : self.section_map())
        if (s.name == std::string(format->objValueWordSection())) {
            shapes = self.raw_data() + s.offset;
            shapeBytes = s.size;
        }
    if (!shapes) return;

    std::map<uint32_t, std::vector<SLPElement>> keysOf;  // literal offset -> keys, slot order
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) {
            if (!isLiteral(i.mnemonic) || i.operands.size() < 3) continue;
            std::vector<uint32_t> ops{i.operands[0].u32};
            // NewObjectWithBufferAndParent has the parent as an extra operand.
            for (size_t k = i.operands.size() - 2; k < i.operands.size(); ++k) ops.push_back(i.operands[k].u32);
            LiteralRef ref;
            if (!format->objectLiteral(ops, shapes, shapeBytes, ref.keys, ref.count, ref.values)) continue;
            annots[i.offset].literal = ref;
            auto keys = decodeSLP(self.obj_key_buffer(), ref.keys, ref.count, format->literalTag6IsUndefined());
            if (keys) keysOf[i.offset] = std::move(*keys);
        }

    using State = std::map<uint32_t, uint32_t>;  // register -> literal it holds
    auto apply = [&](const Instruction& instr, State& st) {
        std::optional<uint32_t> v;
        if (isLiteral(instr.mnemonic)) {
            v = instr.offset;
        } else if (isMove(instr.mnemonic) && instr.operands.size() >= 2) {
            auto it = st.find(instr.operands[1].u32);
            if (it != st.end()) v = it->second;
        }
        const auto written = writtenRegisters(instr);
        for (uint32_t r : written) st.erase(r);
        if (v && !written.empty()) st[written.front()] = *v;
    };
    const auto in = forwardDataflow(cfg, State{}, eachInstruction(apply), intersectEqual<State>);
    replayBlocks(cfg, in, [&](const Instruction& i, State& st) {
        if (isSlotPut(i.mnemonic) && i.operands.size() >= 3) {
            auto lit = st.find(i.operands[0].u32);
            auto keys = lit == st.end() ? keysOf.end() : keysOf.find(lit->second);
            if (keys != keysOf.end() && i.operands[2].u32 < keys->second.size()) {
                const SLPElement& key = keys->second[i.operands[2].u32];
                if (isSLPStringTag(key.tag)) annots[i.offset].slotKey = key.stringIndex;
                else if (key.tag == SLPTag::Integer && key.integer >= 0)
                    annots[i.offset].slotIndex = static_cast<uint32_t>(key.integer);
                else if (key.tag == SLPTag::Number && key.number >= 0 && key.number < 4294967295.0 &&
                         key.number == std::floor(key.number))
                    annots[i.offset].slotIndex = static_cast<uint32_t>(key.number);
            }
        }
        apply(i, st);
    });
}

void annotateConstructor(const CFGData& cfg, int64_t thisReg, const FormatVersion* format,
                         std::unordered_map<uint32_t, InstrAnnot>& annots) {
    auto blocks = blocksById(cfg);
    auto annotOf = [&](const Instruction& i) {
        auto it = annots.find(i.offset);
        return it == annots.end() ? nullptr : &it->second;
    };
    // Whether what is written for `i` reads the register.
    auto reads = [&](const Instruction& i, uint32_t reg) {
        const InstrAnnot* a = annotOf(i);
        if (a && (a->drop || a->isThis)) return false;
        // A list written as `[a, ...b]` where it is used reads registers that the
        // instruction itself doesn't.
        auto inList = [&](const ListText& list) {
            return list.spread == reg || std::find(list.regs.begin(), list.regs.end(), reg) != list.regs.end();
        };
        if (a && a->apply && inList(a->apply->list)) return true;
        if (a && a->spread && (a->spread->source == reg || a->spread->base == reg ||
                               (a->spread->list && inList(*a->spread->list)))) return true;
        const std::string& mn = i.mnemonic;
        const int64_t argument = thisReg - static_cast<int64_t>(reg);  // 0: `this`
        if (mn == "CreateThisForSuper") return false;
        if (mn == "SelectObject" && a && a->selectsNew) return i.operands[2].u32 == reg;
        if (mn == "CallWithNewTarget") return argument > 0 && argument < static_cast<int64_t>(i.operands[3].u32);
        const std::string builtin = calledBuiltin(i, format);
        if (builtin == "HermesBuiltin.applyArguments") return false;
        if (builtin == "HermesBuiltin.applyWithNewTarget") return argument == 2;
        if (!builtin.empty() && argument == 0) return false;
        return readsRegister(i, reg, thisReg);
    };
    auto isRead = [&](const BasicBlock& block, size_t from, uint32_t reg) {
        std::set<uint32_t> seen;
        std::vector<std::pair<const BasicBlock*, size_t>> work{{&block, from}};
        while (!work.empty()) {
            const auto [bb, start] = work.back();
            work.pop_back();
            bool overwritten = false;
            for (size_t k = start; k < bb->instructions.size() && !overwritten; k++) {
                if (reads(bb->instructions[k], reg)) return true;
                // What isn't written out doesn't overwrite anything either.
                if (const InstrAnnot* a = annotOf(bb->instructions[k]); a && a->drop) continue;
                const auto w = writtenRegisters(bb->instructions[k]);
                overwritten = std::find(w.begin(), w.end(), reg) != w.end();
            }
            if (overwritten) continue;
            for (const auto& e : bb->successors) {
                auto it = blocks.find(e.targetId);
                if (it != blocks.end() && seen.insert(e.targetId).second) work.push_back({it->second, 0});
            }
        }
        return false;
    };
    std::set<uint32_t> prototypeReads;  // of new.target
    for (const auto& bb : cfg.blocks) {
        std::set<uint32_t> newTarget;
        for (const auto& i : bb.instructions) {
            if (isGetById(i.mnemonic) && newTarget.count(i.operands[1].u32)) prototypeReads.insert(i.offset);
            const bool copy = startsWith(i.mnemonic, "Mov") && newTarget.count(i.operands[1].u32);
            for (uint32_t r : writtenRegisters(i)) newTarget.erase(r);
            if (i.mnemonic == "GetNewTarget" || copy) newTarget.insert(i.operands[0].u32);
        }
    }
    const bool usesThis = std::any_of(annots.begin(), annots.end(), [](const auto& a) { return a.second.isThis; });
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto& bb : cfg.blocks)
            for (size_t k = 0; k < bb.instructions.size(); k++) {
                const Instruction& i = bb.instructions[k];
                const std::string& mn = i.mnemonic;
                if (const InstrAnnot* a = annotOf(i); a && a->drop) continue;
                if (mn != "GetNewTarget" && mn != "LoadParentNoTraps" && mn != "CreateThisForSuper" &&
                    mn != "LoadConstEmpty" && !startsWith(mn, "Mov") && !isEnvLoad(mn) &&
                    !(usesThis && prototypeReads.count(i.offset))) continue;
                if (isRead(bb, k + 1, i.operands[0].u32)) continue;
                annots[i.offset].drop = changed = true;
            }
    }
}

bool isAccessorDefinition(const std::string& mn) {
    return mn == "PutOwnGetterSetterByVal" || mn == "DefineOwnGetterSetterByVal";
}

namespace {

// A store that defines an own property whatever the object already has, and its
// name when it is a constant.
struct OwnStore {
    bool is = false;
    std::optional<std::string> key;
    bool maybeProto = false;  // the key can be "__proto__", which an assignment doesn't define
};

std::optional<std::string> constantKey(const std::optional<AbstractValue>& v) {
    if (v && v->kind == AbstractValue::Kind::String) return v->name;
    // Other numbers would need JS number formatting.
    if (v && v->kind == AbstractValue::Kind::Number && v->number >= 0 && v->number < 4294967296.0 &&
        v->number == static_cast<double>(static_cast<uint32_t>(v->number)))
        return std::to_string(static_cast<uint32_t>(v->number));
    return std::nullopt;
}

} // namespace

std::string calledBuiltin(const Instruction& instr, const FormatVersion* format) {
    if (!format || !startsWith(instr.mnemonic, "CallBuiltin") || instr.operands.size() < 3) return "";
    const char* called = format->builtinName(instr.operands[1].u32);
    return called ? called : "";
}

bool isRestArgsCopy(const Instruction& instr, const FormatVersion* format) {
    // The "Fast" one (v99) is for typed code: same elements, another array class.
    const std::string name = calledBuiltin(instr, format);
    return name == "HermesBuiltin.copyRestArgs" || name == "HermesBuiltin.copyRestArgsFast";
}

void annotateAccessors(const CFGData& cfg, const std::vector<InstrValues>& values,
                       const std::vector<std::string>& strings, int64_t thisReg,
                       const FormatVersion* format, bool definesFields,
                       std::unordered_map<uint32_t, InstrAnnot>& annots) {
    using Kind = AbstractValue::Kind;
    auto hasParent = [](const std::string& mn) {
        return mn == "NewObjectWithParent" || mn == "NewObjectWithBufferAndParent";
    };
    auto setsParent = [&](const Instruction& i) {
        return calledBuiltin(i, format) == "HermesBuiltin.silentSetPrototypeOf";
    };
    std::unordered_map<uint32_t, const InstrValues*> valuesAt;
    for (const auto& v : values) valuesAt[v.offset] = &v;
    auto operand = [&](const Instruction& instr, size_t k) -> std::optional<AbstractValue> {
        auto it = valuesAt.find(instr.offset);
        return it != valuesAt.end() && k < it->second->operands.size() ? it->second->operands[k] : std::nullopt;
    };
    auto stringAt = [&](uint32_t id) {
        return id < strings.size() ? std::optional<std::string>(strings[id]) : std::nullopt;
    };
    auto ownStore = [&](const Instruction& instr) -> OwnStore {
        const std::string& mn = instr.mnemonic;
        const auto& ops = instr.operands;
        if (ops.size() < 3) return {};
        if (mn == "PutOwnByVal" || mn == "DefineOwnByVal") {
            const auto key = operand(instr, 2);
            const bool primitive = key && (key->kind == Kind::Number || key->kind == Kind::Boolean ||
                                           key->kind == Kind::Null || key->kind == Kind::Undefined);
            auto it = annots.find(instr.offset);
            const bool index = it != annots.end() && it->second.lastArg;
            return {true, constantKey(key),
                    key && key->kind == Kind::String ? key->name == "__proto__" : !primitive && !index};
        }
        auto named = [&](uint32_t id) -> OwnStore {
            const auto key = stringAt(id);
            return {true, key, key == std::optional<std::string>("__proto__")};
        };
        if (startsWith(mn, "PutNewOwn")) return named(ops[2].u32);
        if (startsWith(mn, "DefineOwnById") && ops.size() >= 4) return named(ops[3].u32);
        if (startsWith(mn, "PutOwnByIndex") || startsWith(mn, "DefineOwnByIndex"))
            return {true, std::to_string(ops[2].u32)};
        if (startsWith(mn, "PutOwnBySlotIdx")) {
            auto it = annots.find(instr.offset);
            if (it != annots.end() && it->second.slotKey) return named(*it->second.slotKey);
            if (it != annots.end() && it->second.slotIndex)
                return {true, std::to_string(*it->second.slotIndex)};
        }
        return {};
    };

    bool any = false, accessors = false;
    std::set<uint32_t> arrays;  // offsets of the array allocations
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) {
            accessors |= isAccessorDefinition(i.mnemonic) || hasParent(i.mnemonic) || setsParent(i);
            any |= ownStore(i).maybeProto;
            if (startsWith(i.mnemonic, "NewArray")) arrays.insert(i.offset);
        }
    if (!any && !accessors && !definesFields) return;

    // nullopt in a key set: some accessor whose name is not known.
    using Keys = std::set<std::optional<std::string>>;
    struct State {
        std::map<uint32_t, uint32_t> holds;  // register -> offset of the object's allocation
        std::map<uint32_t, Keys> accessors;  // allocation -> accessors it may have
    };
    auto apply = [&](const Instruction& instr, State& st) {
        const auto& ops = instr.operands;
        const std::string& mn = instr.mnemonic;
        if (isAccessorDefinition(mn) && ops.size() >= 5) {
            auto obj = st.holds.find(ops[0].u32);
            if (obj != st.holds.end()) st.accessors[obj->second].insert(constantKey(operand(instr, 1)));
            return;
        }
        if (setsParent(instr) && thisReg >= 2) {
            auto obj = st.holds.find(static_cast<uint32_t>(thisReg - 1));
            auto known = annots.find(instr.offset);
            if (obj != st.holds.end() && (known == annots.end() || !known->second.lastIsNull))
                st.accessors[obj->second].insert(std::nullopt);
        }
        std::optional<uint32_t> held;
        if (startsWith(mn, "New")) {
            // An object of an earlier iteration is no longer told apart.
            for (auto it = st.holds.begin(); it != st.holds.end();)
                it = it->second == instr.offset ? st.holds.erase(it) : std::next(it);
            st.accessors.erase(instr.offset);
            if (hasParent(mn)) {
                const auto parent = operand(instr, 1);
                if (!parent || parent->kind != Kind::Null) st.accessors[instr.offset].insert(std::nullopt);
            }
            held = instr.offset;
        } else if (isMove(mn) && ops.size() >= 2) {
            auto it = st.holds.find(ops[1].u32);
            if (it != st.holds.end()) held = it->second;
        }
        const auto written = writtenRegisters(instr);
        for (uint32_t r : written) st.holds.erase(r);
        if (held && !written.empty()) st.holds[written.front()] = *held;
    };
    const auto in = forwardDataflow(
        cfg, State{}, eachInstruction(apply),
        [](State& into, const State& from) {
            bool changed = intersectEqual(into.holds, from.holds);
            for (const auto& [object, keys] : from.accessors)
                for (const auto& key : keys) changed |= into.accessors[object].insert(key).second;
            return changed;
        });

    auto present = [&](const Instruction& instr, size_t k) -> std::optional<bool> {
        const auto v = operand(instr, k);
        if (!v) return std::nullopt;
        if (v->kind == Kind::Undefined) return false;
        if (v->kind == Kind::Closure) return true;
        return std::nullopt;
    };
    replayBlocks(cfg, in, [&](const Instruction& i, State& st) {
        if (isAccessorDefinition(i.mnemonic) && i.operands.size() >= 5) {
            annots[i.offset].hasGetter = present(i, 2);
            annots[i.offset].hasSetter = present(i, 3);
        } else if (const OwnStore store = ownStore(i); store.is) {
            auto obj = st.holds.find(i.operands[0].u32);
            // An object of unknown origin may be a literal started before a
            // `yield`: the generator (v98+) reloads it from its environment.
            bool hit = accessors || store.maybeProto || definesFields;
            if (obj != st.holds.end()) {
                auto keys = st.accessors.find(obj->second);
                hit = (store.maybeProto && !arrays.count(obj->second)) ||
                      (keys != st.accessors.end() && !keys->second.empty() &&
                      (!store.key || keys->second.count(std::nullopt) || keys->second.count(store.key)));
            }
            if (hit) annots[i.offset].defineOwn = true;
        }
        apply(i, st);
    });
}

void annotateTemplates(const CFGData& cfg, int64_t thisReg, const FormatVersion* format,
                       std::unordered_map<uint32_t, InstrAnnot>& annots) {
    auto wanted = [&](const Instruction& i) {
        return calledBuiltin(i, format) == "HermesBuiltin.getTemplateObject";
    };
    if (std::none_of(cfg.blocks.begin(), cfg.blocks.end(), [&](const BasicBlock& bb) {
            return std::any_of(bb.instructions.begin(), bb.instructions.end(), wanted); })) return;

    static constexpr int64_t TRUE_VALUE = -1, FALSE_VALUE = -2;
    using State = std::map<uint32_t, int64_t>;  // register -> string id or boolean it holds
    auto apply = [](const Instruction& instr, State& st) {
        std::optional<int64_t> v;
        const std::string& mn = instr.mnemonic;
        if (mn == "LoadConstTrue") v = TRUE_VALUE;
        else if (mn == "LoadConstFalse") v = FALSE_VALUE;
        else if (startsWith(mn, "LoadConstString") && instr.operands.size() >= 2) v = instr.operands[1].u32;
        else if (isMove(mn) && instr.operands.size() >= 2) {
            auto it = st.find(instr.operands[1].u32);
            if (it != st.end()) v = it->second;
        }
        const auto written = writtenRegisters(instr);
        for (uint32_t r : written) st.erase(r);
        if (v && !written.empty()) st[written.front()] = *v;
    };
    const auto in = forwardDataflow(cfg, State{}, eachInstruction(apply), intersectEqual<State>);
    replayBlocks(cfg, in, [&](const Instruction& i, State& st) {
        // (this, id, cooked are the same, raw..., cooked...)
        const int64_t count = frameArgs(i).count;
        if (wanted(i) && count >= 4 && count <= thisReg + 1) {
            auto arg = [&](int64_t k) -> std::optional<int64_t> {
                auto it = st.find(static_cast<uint32_t>(thisReg - k));
                return it == st.end() ? std::nullopt : std::optional<int64_t>(it->second);
            };
            std::vector<uint32_t> raw;
            const auto same = arg(2);
            const int64_t parts = same == TRUE_VALUE ? count - 3 : same == FALSE_VALUE ? (count - 3) / 2 : 0;
            for (int64_t k = 0; k < parts; k++)
                if (const auto id = arg(3 + k); id && *id >= 0) raw.push_back(static_cast<uint32_t>(*id));
            if (parts > 0 && static_cast<int64_t>(raw.size()) == parts)
                annots[i.offset].templateRaw = std::move(raw);
        }
        apply(i, st);
    });
}

void annotateBuiltinArgs(const CFGData& cfg, int64_t thisReg, const FormatVersion* format,
                         std::unordered_map<uint32_t, InstrAnnot>& annots) {
    auto wanted = [&](const Instruction& i) {
        return startsWith(calledBuiltin(i, format), "HermesBuiltin.");
    };
    auto isStoreByValue = [](const Instruction& i) {
        return (i.mnemonic == "PutOwnByVal" || i.mnemonic == "DefineOwnByVal") && i.operands.size() >= 3;
    };
    bool any = false;
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) any |= wanted(i) || isStoreByValue(i);
    if (!any) return;

    static constexpr int64_t UNDEFINED = -1, NULL_VALUE = -2;
    using State = std::map<uint32_t, int64_t>;  // register -> constant it holds
    auto apply = [](const Instruction& instr, State& st) {
        const auto& ops = instr.operands;
        std::optional<int64_t> v;
        if (instr.mnemonic == "LoadConstZero") v = 0;
        else if (instr.mnemonic == "LoadConstUndefined") v = UNDEFINED;
        else if (instr.mnemonic == "LoadConstNull") v = NULL_VALUE;
        else if ((instr.mnemonic == "Add" || instr.mnemonic == "AddN") && ops.size() >= 3) {
            // The next index of an array literal, not folded at -O0.
            auto a = st.find(ops[1].u32), b = st.find(ops[2].u32);
            if (a != st.end() && b != st.end() && a->second >= 0 && b->second >= 0 &&
                a->second + b->second < INT32_MAX) v = a->second + b->second;
        }
        else if (instr.mnemonic == "LoadConstUInt8" && ops.size() >= 2) v = ops[1].u32;
        else if (instr.mnemonic == "LoadConstInt" && ops.size() >= 2 && ops[1].i32 >= 0)
            v = ops[1].i32;
        else if (isMove(instr.mnemonic) && ops.size() >= 2) {
            auto it = st.find(ops[1].u32);
            if (it != st.end()) v = it->second;
        }
        const auto written = writtenRegisters(instr);
        for (uint32_t r : written) st.erase(r);
        if (v && !written.empty()) st[written.front()] = *v;
    };
    const auto in = forwardDataflow(cfg, State{}, eachInstruction(apply), intersectEqual<State>);
    replayBlocks(cfg, in, [&](const Instruction& i, State& st) {
        const FrameArgs args = frameArgs(i);
        auto it = st.end();
        if (isStoreByValue(i)) it = st.find(i.operands[2].u32);
        else if (wanted(i) && args.count >= 2 && args.count <= thisReg + 1)
            it = st.find(static_cast<uint32_t>(thisReg - (args.count - 1)));
        if (it != st.end()) {
            InstrAnnot& an = annots[i.offset];
            an.lastIsUndefined = it->second == UNDEFINED;
            an.lastIsNull = it->second == NULL_VALUE;
            if (it->second >= 0) an.lastArg = static_cast<uint32_t>(it->second);
        }
        apply(i, st);
        if (i.mnemonic == "Add") {
            auto sum = st.find(i.operands[0].u32);
            if (sum != st.end()) annots[i.offset].lastArg = static_cast<uint32_t>(sum->second);
        }
    });
}

namespace {

// Follows one basic block to find the arrays and objects under construction that
// a spread fills. Values are numbered: 0..regs-1 is what each register holds when
// the block starts. An instruction marked as dropped no longer writes anything,
// so what registers really hold is recomputed by replaying the block.
class SpreadFinder {
public:
    SpreadFinder(const HBCFile& self, const CFGData& cfg, int64_t thisReg,
                 const std::vector<ExceptionHandlerInfo>& handlers,
                 std::unordered_map<uint32_t, InstrAnnot>& annots)
        : self_(self), format_(formatForVersion(self.version())), cfg_(cfg), thisReg_(thisReg),
          handlers_(handlers), annots_(annots), blocks_(blocksById(cfg)) {}

    void run() {
        for (const auto& bb : cfg_.blocks)
            if (std::any_of(bb.instructions.begin(), bb.instructions.end(), [&](const Instruction& i) {
                    const std::string b = calledBuiltin(i, format_);
                    return b == "HermesBuiltin.arraySpread" || b == "HermesBuiltin.copyDataProperties";
                }))
                block(bb);
    }

private:
    using Held = std::map<uint32_t, uint32_t>;  // register -> value, when not the initial one

    // An array or object literal while only its own construction uses it.
    struct Literal {
        bool     isArray = false;
        size_t   start = 0;              // the allocation
        Held     before;                 // registers just before it
        std::vector<size_t> own;         // instructions that only build it or copy it around
        ListText list;                   // array: elements stored so far
        std::vector<uint32_t> elements;  // the values of list.regs
        size_t   count = 0;
        bool     empty = true;           // object: nothing in it yet
        // Array with one spread, its last element, which can still move into a call.
        bool     spreadDone = false;
        size_t   spreadAt = 0;
        uint32_t source = 0, length = 0; // values: what is spread, the index returned
    };
    struct Method { size_t at = 0; uint32_t base = 0, id = 0; };

    static uint32_t valueIn(const Held& held, uint32_t reg) {
        auto it = held.find(reg);
        return it == held.end() ? reg : it->second;
    }
    uint32_t valueOf(uint32_t reg) const { return valueIn(held_, reg); }

    Held replay(const Literal& lit, size_t to, const std::set<size_t>& without) const {
        Held held = lit.before;
        for (size_t k = lit.start; k < to; ++k)
            if (!without.count(k))
                for (const auto& [reg, value] : writes_[k]) held[reg] = value;
        return held;
    }

    // Registers the instruction reads, frame arguments included.
    std::vector<uint32_t> reads(const Instruction& instr) const {
        std::vector<uint32_t> out;
        const auto written = writtenRegisters(instr);
        for (size_t k = written.empty() ? 0 : 1; k < instr.operands.size(); ++k)
            if (isRegisterOperand(instr.operands[k])) out.push_back(instr.operands[k].u32);
        const FrameArgs args = frameArgs(instr);
        for (uint32_t k = args.hasThis ? 0 : 1; args.used && k < args.count && k <= thisReg_; ++k)
            out.push_back(static_cast<uint32_t>(thisReg_ - k));
        return out;
    }

    // Registers holding `value` that are read after instruction `at`, which
    // overwrites `dest`.
    std::vector<uint32_t> liveHolders(uint32_t value, size_t at, uint32_t dest) const {
        std::vector<uint32_t> out;
        for (const auto& [reg, v] : held_)
            if (v == value && reg != dest && mayBeRead(blocks_, *bb_, at + 1, reg, thisReg_))
                out.push_back(reg);
        return out;
    }

    // Can't run user code nor throw, and gives the same value wherever user code
    // runs: a captured variable doesn't.
    bool isPureAt(size_t k) const {
        const std::string& mn = bb_->instructions[k].mnemonic;
        // An element of the array, or its index, both computed from constants.
        auto it = annots_.find(bb_->instructions[k].offset);
        if (it != annots_.end() && (it->second.drop || (mn == "Add" && it->second.lastArg))) return true;
        return startsWith(mn, "LoadConst") || startsWith(mn, "LoadParam") || startsWith(mn, "Mov") ||
               startsWith(mn, "NewArray") || startsWith(mn, "NewObject") || startsWith(mn, "CreateClosure") ||
               startsWith(mn, "ReifyArguments") || startsWith(mn, "PutOwnByIndex") ||
               startsWith(mn, "DefineOwnByIndex") || startsWith(mn, "DefineOwnInDenseArray") ||
               mn == "LoadThisNS" || mn == "GetGlobalObject" || mn == "GetEnvironment" ||
               mn == "GetParentEnvironment" || mn == "AddN" || mn == "StrictEq" ||
               mn == "StrictNeq" || mn == "TypeOf" || mn == "Not";
    }

    bool sameTryRanges(size_t from, size_t to) const {
        const uint32_t a = bb_->instructions[from].offset, b = bb_->instructions[to].offset;
        for (const auto& h : handlers_)
            for (uint32_t bound : {h.start, h.end})
                if (bound > a && bound <= b) return false;
        return true;
    }

    void drop(const std::vector<size_t>& indices) {
        for (size_t k : indices) {
            annots_[bb_->instructions[k].offset].drop = true;
            writes_[k].clear();
        }
    }

    // True if the registers of `list` still hold its elements in `held`.
    static bool available(const Literal& lit, const Held& held) {
        for (size_t k = 0; k < lit.elements.size(); ++k)
            if (valueIn(held, lit.list.regs[k]) != lit.elements[k]) return false;
        return true;
    }

    // Nothing but `at` reads `value` from instruction `from` on.
    bool onlyMovedUntil(uint32_t value, size_t from, size_t at) const {
        return std::none_of(uses_.begin(), uses_.end(), [&](const auto& use) {
            return use.first == value && use.second >= from && use.second < at &&
                   !startsWith(bb_->instructions[use.second].mnemonic, "Mov");
        });
    }

    void block(const BasicBlock& bb) {
        bb_ = &bb;
        held_.clear();
        literals_.clear();
        methods_.clear();
        uses_.clear();
        writes_.assign(bb.instructions.size(), {});
        next_ = 0;
        for (const auto& i : bb.instructions) {
            for (const auto& op : i.operands)
                if (isRegisterOperand(op)) next_ = std::max(next_, op.u32 + 1);
        }
        next_ = std::max(next_, static_cast<uint32_t>(thisReg_ + 1));

        for (size_t at = 0; at < bb.instructions.size(); ++at) {
            const Instruction& instr = bb.instructions[at];
            const std::string& mn = instr.mnemonic;
            const auto& ops = instr.operands;
            const std::string builtin = calledBuiltin(instr, format_);
            const FrameArgs args = frameArgs(instr);
            const bool inFrame = args.used && static_cast<int64_t>(args.count) <= thisReg_ + 1;
            auto frame = [&](uint32_t k) { return static_cast<uint32_t>(thisReg_ - k); };

            for (uint32_t r : reads(instr)) uses_.push_back({valueOf(r), at});

            if (isMove(mn) && ops.size() >= 2) {
                const uint32_t v = valueOf(ops[1].u32);
                for (auto& [value, lit] : literals_)
                    if (value == v || (lit.spreadDone && lit.length == v)) lit.own.push_back(at);
                write(at, ops[0].u32, v);
                continue;
            }
            if (builtin == "HermesBuiltin.arraySpread" && inFrame && args.count == 4 &&
                spread(at, frame(1), frame(2))) continue;
            if (builtin == "HermesBuiltin.copyDataProperties" && inFrame && copy(at, args.count, frame(1), frame(2)))
                continue;
            if (builtin == "HermesBuiltin.apply" && inFrame && (args.count == 3 || args.count == 4))
                apply(at, args.count == 3);

            if (!elementStore(at)) {
                for (uint32_t r : reads(instr)) {
                    auto lit = literals_.find(valueOf(r));
                    if (lit == literals_.end()) continue;
                    if (!lit->second.isArray && propertyStore(instr) && ops[0].u32 == r && ops[1].u32 != r)
                        lit->second.empty = false;
                    else literals_.erase(lit);
                }
            }

            const Held before = held_;
            for (uint32_t r : writtenRegisters(instr)) write(at, r, next_++);
            if (writes_[at].empty()) continue;
            const uint32_t made = writes_[at].front().second;
            const bool array = startsWith(mn, "NewArray");
            if (array || mn == "NewObject" || mn == "NewObjectWithBuffer" || mn == "NewObjectWithBufferLong") {
                Literal lit;
                lit.isArray = array;
                lit.start = at;
                lit.before = before;
                lit.own = {at};
                lit.empty = mn == "NewObject";
                if (startsWith(mn, "NewArrayWithBuffer")) {
                    if (ops.size() < 4 || !decodeSLP(self_.array_buffer(), ops[3].u32, ops[2].u32,
                                                     format_->literalTag6IsUndefined())) continue;
                    lit.list.literal = &instr;
                    lit.count = ops[2].u32;
                }
                literals_[made] = std::move(lit);
            } else if (isGetById(mn) && !startsWith(mn, "Try") && ops.size() >= 4) {
                methods_[made] = {at, valueIn(before, ops[1].u32), ops[3].u32};
            }
        }
    }

    void write(size_t at, uint32_t reg, uint32_t value) {
        held_[reg] = value;
        writes_[at].push_back({reg, value});
    }

    // `[a, b]`: the next element of an array being built.
    bool elementStore(size_t at) {
        const Instruction& instr = bb_->instructions[at];
        const std::string& mn = instr.mnemonic;
        const auto& ops = instr.operands;
        std::optional<uint32_t> index;
        if (ops.size() < 3) return false;
        if (startsWith(mn, "PutOwnByIndex") || startsWith(mn, "DefineOwnByIndex") ||
            startsWith(mn, "DefineOwnInDenseArray")) index = ops[2].u32;
        else if (mn == "PutOwnByVal" || mn == "DefineOwnByVal") {
            auto it = annots_.find(instr.offset);
            if (it != annots_.end()) index = it->second.lastArg;
        }
        auto lit = literals_.find(valueOf(ops[0].u32));
        if (!index || lit == literals_.end() || !lit->second.isArray || lit->second.spreadDone ||
            lit->second.count != *index || valueOf(ops[1].u32) == lit->first) return false;
        const uint32_t element = valueOf(ops[1].u32);
        lit->second.own.push_back(at);
        lit->second.list.regs.push_back(ops[1].u32);
        lit->second.elements.push_back(element);
        lit->second.count++;
        literals_.erase(element);  // out of our hands from here on
        return true;
    }

    // Stores that leave `{...o}` a faithful copy of a plain object literal.
    bool propertyStore(const Instruction& instr) const {
        const std::string& mn = instr.mnemonic;
        const auto& ops = instr.operands;
        if (ops.size() < 3) return false;
        if (startsWith(mn, "PutNewOwn")) return !startsWith(mn, "PutNewOwnNE");
        if (mn == "PutOwnByVal" || mn == "DefineOwnByVal")
            return ops.size() < 4 || (ops[3].u32 && ops[2].u32 != ops[0].u32);
        // v96 -O fills the placeholders of a literal with it.
        if ((mn == "PutById" || mn == "PutByIdLong") && ops.size() >= 4)
            return ops[3].u32 < self_.strings().size() && self_.strings()[ops[3].u32] != "__proto__";
        return startsWith(mn, "DefineOwnById") || startsWith(mn, "PutOwnBySlotIdx") ||
               startsWith(mn, "PutOwnByIndex") || startsWith(mn, "DefineOwnByIndex");
    }

    bool spread(size_t at, uint32_t targetReg, uint32_t sourceReg) {
        const Instruction& instr = bb_->instructions[at];
        const uint32_t target = valueOf(targetReg), source = valueOf(sourceReg);
        auto it = literals_.find(target);
        auto known = annots_.find(instr.offset);
        if (it == literals_.end() || !it->second.isArray || it->second.spreadDone || source == target ||
            known == annots_.end() || known->second.lastArg != std::optional<uint32_t>(it->second.count))
            return false;
        Literal& lit = it->second;
        const std::set<size_t> own(lit.own.begin(), lit.own.end());
        const Held real = replay(lit, at, own);
        if (!available(lit, real) || valueIn(real, sourceReg) != source || !sameTryRanges(lit.start, at))
            return false;

        literals_.erase(source);
        const uint32_t dest = instr.operands[0].u32;
        SpreadText text;
        text.targets = liveHolders(target, at, dest);
        text.list = lit.list;
        text.list->spread = text.source = sourceReg;
        annots_[instr.offset].spread = text;
        // What `apply` would have to drop too, if the whole array moves there.
        lit.list.spread = sourceReg;
        lit.source = source;
        lit.spreadAt = at;
        lit.spreadDone = true;
        lit.length = next_++;
        drop(lit.own);
        lit.own.clear();

        held_ = replay(lit, at, {});
        for (uint32_t r : text.targets) write(at, r, target);
        write(at, dest, lit.length);
        return true;
    }

    bool copy(size_t at, uint32_t count, uint32_t targetReg, uint32_t sourceReg) {
        const Instruction& instr = bb_->instructions[at];
        const uint32_t target = valueOf(targetReg), source = valueOf(sourceReg);
        auto it = literals_.find(target);
        if (it == literals_.end() || it->second.isArray || source == target || count < 3 ||
            (count > 3 && !annots_[instr.offset].lastIsUndefined) || !sameTryRanges(it->second.start, at))
            return false;
        Literal& lit = it->second;
        const uint32_t dest = instr.operands[0].u32;
        SpreadText text;
        text.source = sourceReg;
        text.targets = liveHolders(target, at, dest);
        text.targets.push_back(dest);
        if (lit.empty) {
            const std::set<size_t> own(lit.own.begin(), lit.own.end());
            if (valueIn(replay(lit, at, own), sourceReg) != source) return false;
            drop(lit.own);
            held_ = replay(lit, at, {});
        } else {
            text.base = targetReg;
            // The registers that aren't assigned keep the old object.
            const uint32_t old = next_++;
            for (auto& [reg, value] : held_)
                if (value == target) value = old;
            for (auto& written : writes_)
                for (auto& [reg, value] : written)
                    if (value == target) value = old;
        }
        literals_.erase(source);
        lit.empty = false;
        lit.own.clear();
        annots_[instr.offset].spread = text;
        for (uint32_t r : text.targets) write(at, r, target);
        return true;
    }

    void apply(size_t at, bool construct) {
        const Instruction& instr = bb_->instructions[at];
        auto frame = [&](uint32_t k) { return static_cast<uint32_t>(thisReg_ - k); };
        const uint32_t array = valueOf(frame(2)), callee = valueOf(frame(1));
        auto it = literals_.find(array);
        if (it == literals_.end() || !it->second.spreadDone || callee == array ||
            (!construct && valueOf(frame(3)) == array)) return;
        const Literal& lit = it->second;
        for (size_t k = lit.spreadAt + 1; k < at; ++k)
            if (!isPureAt(k)) return;
        if (!sameTryRanges(lit.spreadAt, at)) return;
        // Neither the array nor its length may be needed anywhere else.
        const uint32_t dest = instr.operands[0].u32;
        if (!onlyMovedUntil(array, lit.spreadAt + 1, at) || !onlyMovedUntil(lit.length, lit.spreadAt + 1, at) ||
            !liveHolders(array, at, dest).empty() || !liveHolders(lit.length, at, dest).empty()) return;

        std::set<size_t> gone(lit.own.begin(), lit.own.end());
        gone.insert(lit.spreadAt);
        auto usable = [&](const std::set<size_t>& without, bool withCallee) {
            const Held real = replay(lit, at, without);
            return available(lit, real) && valueIn(real, lit.list.spread) == lit.source &&
                   (!withCallee || valueIn(real, frame(1)) == callee) &&
                   (construct || valueIn(real, frame(3)) == valueOf(frame(3)));
        };
        if (!usable(gone, true)) return;
        ApplyText text;
        text.list = lit.list;

        // `o.m(...a)` reads o.m before it runs the iterator, as long as nothing
        // could tell the original position of the read.
        auto method = methods_.find(callee);
        if (!construct && method != methods_.end() && method->second.base == valueOf(frame(3)) &&
            onlyMovedUntil(callee, method->second.at, at) && liveHolders(callee, at, dest).empty() &&
            sameTryRanges(method->second.at, at)) {
            bool pure = true;
            for (size_t k = method->second.at + 1; k < at; ++k)
                pure &= k == lit.spreadAt || isPureAt(k);
            std::set<size_t> alsoGone = gone;
            std::vector<size_t> loads{method->second.at};
            for (size_t k = method->second.at + 1; k < at; ++k)
                for (const auto& [reg, value] : writes_[k])
                    if (value == callee) loads.push_back(k);
            alsoGone.insert(loads.begin(), loads.end());
            // `before` of the array may already hold the method: fine, since only
            // registers proved to hold something else are read.
            if (pure && usable(alsoGone, false)) {
                text.methodId = method->second.id;
                drop(loads);
            }
        }
        annots_[bb_->instructions[lit.spreadAt].offset].spread.reset();
        drop(std::vector<size_t>(gone.begin(), gone.end()));
        annots_[instr.offset].apply = text;
        held_ = replay(lit, at, {});
    }

    const HBCFile& self_;
    const FormatVersion* format_;
    const CFGData& cfg_;
    const int64_t thisReg_;
    const std::vector<ExceptionHandlerInfo>& handlers_;
    std::unordered_map<uint32_t, InstrAnnot>& annots_;
    Blocks blocks_;

    const BasicBlock* bb_ = nullptr;
    Held held_;
    std::map<uint32_t, Literal> literals_;  // by value
    std::map<uint32_t, Method> methods_;    // by value
    std::vector<std::pair<uint32_t, size_t>> uses_;                    // (value, instruction)
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> writes_;   // per instruction: (register, value)
    uint32_t next_ = 0;
};

} // namespace

void annotateSpreads(const HBCFile& self, const CFGData& cfg, int64_t thisReg,
                     const std::vector<ExceptionHandlerInfo>& handlers,
                     std::unordered_map<uint32_t, InstrAnnot>& annots) {
    if (thisReg >= 0) SpreadFinder(self, cfg, thisReg, handlers, annots).run();
}

bool canRepeat(const CFGData& cfg, uint32_t block) {
    auto blocks = blocksById(cfg);
    std::set<uint32_t> seen;
    std::vector<uint32_t> work{block};
    while (!work.empty()) {
        const uint32_t b = work.back();
        work.pop_back();
        for (const auto& e : blocks[b]->successors) {
            if (e.targetId == block) return true;
            if (blocks.count(e.targetId) && seen.insert(e.targetId).second) work.push_back(e.targetId);
        }
    }
    return false;
}

std::optional<uint32_t> loadedParam(const Instruction& instr) {
    const auto& op = instr.operands;
    if ((instr.mnemonic == "LoadParam" || instr.mnemonic == "LoadParamLong") && op.size() >= 2)
        return op[1].u32;
    if (instr.mnemonic == "LoadThisNS" && !op.empty()) return 0;
    return std::nullopt;
}

std::optional<uint32_t> restParameter(const CFGData& cfg, uint32_t headerParams,
                                      const FormatVersion* format,
                                      std::unordered_map<uint32_t, InstrAnnot>& annots) {
    const Instruction* copy = nullptr;
    uint32_t block = 0, params = 0;
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) {
            if (const auto index = loadedParam(i)) params = std::max(params, *index);
            if (!isRestArgsCopy(i, format)) continue;
            if (copy) return std::nullopt;
            copy = &i;
            block = bb.id;
        }
    if (!copy || canRepeat(cfg, block)) return std::nullopt;
    auto it = annots.find(copy->offset);
    if (it == annots.end() || !it->second.lastArg) return std::nullopt;
    const uint32_t from = *it->second.lastArg;
    // Hermes counts the rest parameter in `length` up to v96, so its parser gives
    // `...param` the same extra one.
    if (from > 254 || params > from || headerParams > from + 1) return std::nullopt;
    it->second.isRestParam = true;
    return from;
}

} // namespace hbc
