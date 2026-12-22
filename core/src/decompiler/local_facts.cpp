#include "decompiler/local_facts.h"

#include "analysis/dataflow.h"
#include "format/opcode_categories.h"
#include "hbc/format_version.h"
#include "util/slp.h"

#include <algorithm>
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
        if (!isRegisterOperand(op) || op.u32 != reg) continue;
        if (i > 0 || written.empty() || written.front() != reg) return true;
    }
    const FrameArgs args = frameArgs(instr);
    return args.used && static_cast<int64_t>(reg) <= thisReg &&
           thisReg - static_cast<int64_t>(reg) < static_cast<int64_t>(args.count);
}

// True if some path starting after instruction `from` of `block` reads `reg`
// before overwriting it.
bool mayBeRead(const CFGData& cfg, const std::map<uint32_t, const BasicBlock*>& blocks,
               const BasicBlock& block, size_t from, uint32_t reg, int64_t thisReg) {
    (void)cfg;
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
    enum Kind : uint8_t { Other, Undefined, Fresh, Prop, NewThis, Constructed } kind = Other;
    uint32_t base = 0;                   // Prop: the object's value; Constructed: its `this`
    const Instruction* source = nullptr;
    size_t at = 0;                       // position of `source` in the block
    std::optional<uint32_t> parent;      // NewObjectWithParent: the prototype's value
};

} // namespace

void annotateCalls(const CFGData& cfg, int64_t thisReg,
                   const std::vector<ExceptionHandlerInfo>& handlers,
                   std::unordered_map<uint32_t, InstrAnnot>& annots) {
    std::map<uint32_t, const BasicBlock*> blocks;
    for (const auto& bb : cfg.blocks) blocks[bb.id] = &bb;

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
        if (dead.size() > 1 && mayBeRead(cfg, blocks, bb, end, static_cast<uint32_t>(thisReg), thisReg)) return;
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
        return call.operands[0].u32 == reg || !mayBeRead(cfg, blocks, bb, at + 1, reg, thisReg);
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
                            !mayBeRead(cfg, blocks, bb, i + 1, ops[0].u32, thisReg)) {
                            annots[instr.offset].newInto = reg;
                            dropThis(bb, created, &instr, i + 1, reg);
                        }
                    }
                } else if (values[self].kind == Value::Undefined) {
                    annots[instr.offset].dropThis = true;
                } else if (!startsWith(mn, "CallDirect") && !startsWith(mn, "CallWith")) {
                    // The method is read again at the call, which is only the same
                    // thing if nothing could have replaced it in the meantime.
                    const Value callee = values[valueOf(ops[1].u32)];
                    if (callee.kind == Value::Prop && callee.base == self && callee.at >= sideEffect &&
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
                        !mayBeRead(cfg, blocks, bb, i + 1, ops[1].u32, thisReg))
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
            } else if (mn == "CreateThis" || mn == "CreateThisForNew") {
                result.kind = Value::NewThis;
            }

            const bool store = startsWith(mn, "Put") || startsWith(mn, "TryPut") || startsWith(mn, "DefineOwn");
            if (store ? values[valueOf(ops[0].u32)].kind != Value::Fresh
                      : startsWith(mn, "Call") || startsWith(mn, "Construct") || startsWith(mn, "DelBy") ||
                        startsWith(mn, "DirectEval") || startsWith(mn, "Iterator") ||
                        startsWith(mn, "ResumeGenerator") || mn == "ToPropertyKey")
                sideEffect = i + 1;

            const bool copy = (mn == "Mov" || mn == "MovLong") && ops.size() >= 2;
            const uint32_t copied = copy ? valueOf(ops[1].u32) : 0;
            for (uint32_t r : writtenRegisters(instr)) {
                if (copy) { held[r] = copied; continue; }
                held[r] = static_cast<uint32_t>(values.size());
                values.push_back(result);
            }
        }
    }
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

    std::map<uint32_t, std::vector<uint32_t>> keysOf;  // literal offset -> string ids, slot order
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) {
            if (!isLiteral(i.mnemonic) || i.operands.size() < 3) continue;
            std::vector<uint32_t> ops{i.operands[0].u32};
            // NewObjectWithBufferAndParent has the parent as an extra operand.
            for (size_t k = i.operands.size() - 2; k < i.operands.size(); ++k) ops.push_back(i.operands[k].u32);
            LiteralRef ref;
            if (!format->objectLiteral(ops, shapes, shapeBytes, ref.keys, ref.count, ref.values)) continue;
            annots[i.offset].literal = ref;
            const auto keys = decodeSLP(self.obj_key_buffer(), ref.keys, ref.count, format->literalTag6IsUndefined());
            if (!keys) continue;
            std::vector<uint32_t> ids;
            for (const auto& k : *keys)
                if (isSLPStringTag(k.tag)) ids.push_back(k.stringIndex);
            if (ids.size() == keys->size()) keysOf[i.offset] = std::move(ids);
        }

    using State = std::map<uint32_t, uint32_t>;  // register -> literal it holds
    auto apply = [&](const Instruction& instr, State& st) {
        std::optional<uint32_t> v;
        if (isLiteral(instr.mnemonic)) {
            v = instr.offset;
        } else if ((instr.mnemonic == "Mov" || instr.mnemonic == "MovLong") && instr.operands.size() >= 2) {
            auto it = st.find(instr.operands[1].u32);
            if (it != st.end()) v = it->second;
        }
        const auto written = writtenRegisters(instr);
        for (uint32_t r : written) st.erase(r);
        if (v && !written.empty()) st[written.front()] = *v;
    };
    const auto in = forwardDataflow(
        cfg, State{},
        [&](const BasicBlock& bb, State& st) { for (const auto& i : bb.instructions) apply(i, st); },
        [](State& into, const State& from) { return intersectEqual(into, from); });
    for (const auto& bb : cfg.blocks) {
        if (bb.id >= in.size() || !in[bb.id]) continue;
        State st = *in[bb.id];
        for (const auto& i : bb.instructions) {
            if (isSlotPut(i.mnemonic) && i.operands.size() >= 3) {
                auto lit = st.find(i.operands[0].u32);
                auto keys = lit == st.end() ? keysOf.end() : keysOf.find(lit->second);
                if (keys != keysOf.end() && i.operands[2].u32 < keys->second.size())
                    annots[i.offset].slotKey = keys->second[i.operands[2].u32];
            }
            apply(i, st);
        }
    }
}

bool isAccessorDefinition(const std::string& mn) {
    return mn == "PutOwnGetterSetterByVal" || mn == "DefineOwnGetterSetterByVal";
}

namespace {

bool callsBuiltin(const Instruction& instr, const FormatVersion* format, const std::string& name) {
    if (!format || !startsWith(instr.mnemonic, "CallBuiltin") || instr.operands.size() < 3) return false;
    const char* called = format->builtinName(instr.operands[1].u32);
    return called && name == called;
}

// A store that defines an own property whatever the object already has, and its
// name when it is a constant.
struct OwnStore {
    bool is = false;
    std::optional<std::string> key;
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

bool isRestArgsCopy(const Instruction& instr, const FormatVersion* format) {
    // The "Fast" one (v99) is for typed code: same elements, another array class.
    return callsBuiltin(instr, format, "HermesBuiltin.copyRestArgs") ||
           callsBuiltin(instr, format, "HermesBuiltin.copyRestArgsFast");
}

void annotateAccessors(const CFGData& cfg, const std::vector<InstrValues>& values,
                       const std::vector<std::string>& strings,
                       std::unordered_map<uint32_t, InstrAnnot>& annots) {
    using Kind = AbstractValue::Kind;
    auto hasParent = [](const std::string& mn) {
        return mn == "NewObjectWithParent" || mn == "NewObjectWithBufferAndParent";
    };
    bool any = false;
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) any |= isAccessorDefinition(i.mnemonic) || hasParent(i.mnemonic);
    if (!any) return;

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
        if (mn == "PutOwnByVal" || mn == "DefineOwnByVal") return {true, constantKey(operand(instr, 2))};
        if (startsWith(mn, "PutNewOwn")) return {true, stringAt(ops[2].u32)};
        if (startsWith(mn, "DefineOwnById") && ops.size() >= 4) return {true, stringAt(ops[3].u32)};
        if (startsWith(mn, "PutOwnByIndex") || startsWith(mn, "DefineOwnByIndex"))
            return {true, std::to_string(ops[2].u32)};
        if (startsWith(mn, "PutOwnBySlotIdx")) {
            auto it = annots.find(instr.offset);
            if (it != annots.end() && it->second.slotKey) return {true, stringAt(*it->second.slotKey)};
        }
        return {};
    };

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
        } else if ((mn == "Mov" || mn == "MovLong") && ops.size() >= 2) {
            auto it = st.holds.find(ops[1].u32);
            if (it != st.holds.end()) held = it->second;
        }
        const auto written = writtenRegisters(instr);
        for (uint32_t r : written) st.holds.erase(r);
        if (held && !written.empty()) st.holds[written.front()] = *held;
    };
    const auto in = forwardDataflow(
        cfg, State{},
        [&](const BasicBlock& bb, State& st) { for (const auto& i : bb.instructions) apply(i, st); },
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
    for (const auto& bb : cfg.blocks) {
        if (bb.id >= in.size() || !in[bb.id]) continue;
        State st = *in[bb.id];
        for (const auto& i : bb.instructions) {
            if (isAccessorDefinition(i.mnemonic) && i.operands.size() >= 5) {
                annots[i.offset].hasGetter = present(i, 2);
                annots[i.offset].hasSetter = present(i, 3);
            } else if (const OwnStore store = ownStore(i); store.is) {
                auto obj = st.holds.find(i.operands[0].u32);
                // An object of unknown origin may be a literal started before a
                // `yield`: the generator (v98+) reloads it from its environment.
                bool hit = true;
                if (obj != st.holds.end()) {
                    auto keys = st.accessors.find(obj->second);
                    hit = keys != st.accessors.end() && !keys->second.empty() &&
                          (!store.key || keys->second.count(std::nullopt) || keys->second.count(store.key));
                }
                if (hit) annots[i.offset].defineOwn = true;
            }
            apply(i, st);
        }
    }
}

void annotateBuiltinArgs(const CFGData& cfg, int64_t thisReg, const FormatVersion* format,
                         std::unordered_map<uint32_t, InstrAnnot>& annots) {
    auto wanted = [&](const Instruction& i) {
        return isRestArgsCopy(i, format) || callsBuiltin(i, format, "HermesBuiltin.setFunctionName");
    };
    bool any = false;
    for (const auto& bb : cfg.blocks)
        for (const auto& i : bb.instructions) any |= wanted(i);
    if (!any) return;

    using State = std::map<uint32_t, uint32_t>;  // register -> constant it holds
    auto apply = [](const Instruction& instr, State& st) {
        const auto& ops = instr.operands;
        std::optional<uint32_t> v;
        if (instr.mnemonic == "LoadConstZero") v = 0;
        else if (instr.mnemonic == "LoadConstUInt8" && ops.size() >= 2) v = ops[1].u32;
        else if (instr.mnemonic == "LoadConstInt" && ops.size() >= 2 && ops[1].i32 >= 0)
            v = static_cast<uint32_t>(ops[1].i32);
        else if ((instr.mnemonic == "Mov" || instr.mnemonic == "MovLong") && ops.size() >= 2) {
            auto it = st.find(ops[1].u32);
            if (it != st.end()) v = it->second;
        }
        const auto written = writtenRegisters(instr);
        for (uint32_t r : written) st.erase(r);
        if (v && !written.empty()) st[written.front()] = *v;
    };
    const auto in = forwardDataflow(
        cfg, State{},
        [&](const BasicBlock& bb, State& st) { for (const auto& i : bb.instructions) apply(i, st); },
        [](State& into, const State& from) { return intersectEqual(into, from); });
    for (const auto& bb : cfg.blocks) {
        if (bb.id >= in.size() || !in[bb.id]) continue;
        State st = *in[bb.id];
        for (const auto& i : bb.instructions) {
            const FrameArgs args = frameArgs(i);
            if (wanted(i) && args.count >= 2 && args.count <= thisReg + 1) {
                auto it = st.find(static_cast<uint32_t>(thisReg - (args.count - 1)));
                if (it != st.end()) annots[i.offset].lastArg = it->second;
            }
            apply(i, st);
        }
    }
}

bool canRepeat(const CFGData& cfg, uint32_t block) {
    std::map<uint32_t, const BasicBlock*> blocks;
    for (const auto& bb : cfg.blocks) blocks[bb.id] = &bb;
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
