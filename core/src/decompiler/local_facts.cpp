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
                    if (callee.kind == Value::Prop && callee.base == self && callee.at >= sideEffect)
                        annots[instr.offset].methodId = callee.source->operands[3].u32;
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
                        startsWith(mn, "ResumeGenerator"))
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

} // namespace hbc
