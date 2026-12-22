#include "rsx_spirv.h"

#include <algorithm>
#include <bit>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>

namespace rsx::spirv {
namespace {

typedef uint32_t Id;

enum Op : uint32_t {
    ExtInstImport = 11, ExtInst = 12, MemoryModel = 14, EntryPoint = 15, ExecutionMode = 16, Capability = 17,
    TypeVoid = 19, TypeBool = 20, TypeInt = 21, TypeFloat = 22, TypeVector = 23, TypeImage = 25,
    TypeSampledImage = 27, TypeArray = 28, TypeStruct = 30, TypePointer = 32, TypeFunction = 33,
    ConstantTrue = 41, ConstantFalse = 42, Constant = 43, ConstantComposite = 44,
    Function = 54, FunctionEnd = 56, FunctionCall = 57, Variable = 59, Load = 61, Store = 62, AccessChain = 65,
    Decorate = 71, MemberDecorate = 72, VectorShuffle = 79, CompositeConstruct = 80, CompositeExtract = 81,
    ImageSampleImplicitLod = 87, ImageSampleExplicitLod = 88, ConvertFToS = 110, Bitcast = 124,
    FNegate = 127, IAdd = 128, FAdd = 129, ISub = 130, FSub = 131, FMul = 133, FDiv = 136, Dot = 148,
    Any = 154, All = 155, IsNan = 156, LogicalOr = 166, LogicalAnd = 167, LogicalNot = 168, Select = 169,
    INotEqual = 171, SGreaterThan = 173, SLessThan = 177, FOrdEqual = 180, FOrdNotEqual = 182,
    FUnordNotEqual = 183, FOrdLessThan = 184, FOrdGreaterThan = 186, FOrdLessThanEqual = 188,
    FOrdGreaterThanEqual = 190, ShiftRightLogical = 194, BitwiseAnd = 199, DPdxFine = 210, DPdyFine = 211,
    LoopMerge = 246, SelectionMerge = 247, Label = 248, Branch = 249, BranchConditional = 250, Switch = 251,
    Kill = 252, Return = 253,
};

/* GLSL.std.450 */
enum Ext : uint32_t {
    FAbs = 4, FSign = 6, Floor = 8, Sin = 13, Cos = 14, Exp2 = 29, Log2 = 30, InverseSqrt = 32,
    PackSnorm4x8 = 54, PackUnorm4x8 = 55, PackUnorm2x16 = 57, PackHalf2x16 = 58,
    UnpackUnorm2x16 = 61, UnpackHalf2x16 = 62, UnpackSnorm4x8 = 63, UnpackUnorm4x8 = 64,
    NMin = 79, NMax = 80,
};

enum Storage : uint32_t { UniformConstant = 0, Input = 1, Uniform = 2, Output = 3, Private = 6 };
enum Decoration : uint32_t {
    Block = 2, ArrayStride = 6, BuiltIn = 11, Flat = 14, Location = 30, Binding = 33, DescriptorSet = 34, Offset = 35,
};
enum BuiltInName : uint32_t { Position = 0, FragCoord = 15, FrontFacing = 17, FragDepth = 22 };

inline uint32_t bits(uint32_t word, unsigned shift, unsigned width)
{
    return word >> shift & ((1u << width) - 1);
}

class Module {
public:
    explicit Module(bool fragment) : fragment_(fragment)
    {
        void_ = type(TypeVoid, {});
        boolean = type(TypeBool, {});
        real = type(TypeFloat, {32});
        integer = type(TypeInt, {32, 1});
        natural = type(TypeInt, {32, 0});
        vec2 = type(TypeVector, {real, 2});
        vec3 = type(TypeVector, {real, 3});
        vec4 = type(TypeVector, {real, 4});
        ivec4 = type(TypeVector, {integer, 4});
        bvec2 = type(TypeVector, {boolean, 2});
        bvec4 = type(TypeVector, {boolean, 4});
        procedure_ = type(TypeFunction, {void_});
        always = declare(ConstantTrue, boolean, {});
        never = declare(ConstantFalse, boolean, {});
        zero4 = splat(0);
        one4 = splat(1);
        body_ = id();
    }

    Id id() { return ++last_; }

    Id type(Op op, std::initializer_list<uint32_t> operands) { return type(op, std::vector<uint32_t>(operands)); }
    Id type(Op op, const std::vector<uint32_t> &operands)
    {
        std::vector<uint32_t> key{op};
        key.insert(key.end(), operands.begin(), operands.end());
        Id &known = globals_[key];
        if (!known) {
            known = id();
            emit(declarations_, op, {known}, operands);
        }
        return known;
    }
    Id declare(Op op, Id of, const std::vector<uint32_t> &operands)
    {
        std::vector<uint32_t> key{op, of};
        key.insert(key.end(), operands.begin(), operands.end());
        Id &known = globals_[key];
        if (!known) {
            known = id();
            emit(declarations_, op, {of, known}, operands);
        }
        return known;
    }
    Id number(float v) { return declare(Constant, real, {std::bit_cast<uint32_t>(v)}); }
    Id whole(int32_t v) { return declare(Constant, integer, {static_cast<uint32_t>(v)}); }
    Id bits32(uint32_t v) { return declare(Constant, natural, {v}); }
    Id splat(float v)
    {
        const Id n = number(v);
        return declare(ConstantComposite, vec4, {n, n, n, n});
    }
    Id vector(float x, float y, float z, float w)
    {
        return declare(ConstantComposite, vec4, {number(x), number(y), number(z), number(w)});
    }
    Id variable(Id of, Storage storage, Id initial = 0)
    {
        const Id pointer = type(TypePointer, {storage, of}), result = id();
        if (initial)
            emit(declarations_, Variable, {pointer, result, storage, initial});
        else
            emit(declarations_, Variable, {pointer, result, storage});
        if (storage == Input || storage == Output)
            interface_.push_back(result);
        return result;
    }
    void decorate(Id target, Decoration decoration, std::initializer_list<uint32_t> operands = {})
    {
        emit(decorations_, Decorate, {target, decoration}, operands);
    }
    /* The uniform block at a binding: count vec4s. */
    void uniforms(uint32_t binding, uint32_t count)
    {
        const Id array = type(TypeArray, {vec4, bits32(count)}), block = type(TypeStruct, {array});
        decorate(array, ArrayStride, {16});
        decorate(block, Block);
        emit(decorations_, MemberDecorate, {block, 0, Offset, 0});
        uniforms_ = variable(block, Uniform);
        decorate(uniforms_, DescriptorSet, {0});
        decorate(uniforms_, Binding, {binding});
    }
    Id uniform(uint32_t index) { return uniform_at(whole(static_cast<int32_t>(index))); }
    Id uniform_at(Id index)
    {
        return load(vec4, make(AccessChain, type(TypePointer, {Uniform, vec4}), {uniforms_, whole(0), index}));
    }

    /* Instructions. They go to the function being written. */
    Id make(Op op, Id of, std::initializer_list<uint32_t> operands)
    {
        const Id result = id();
        emit(code_, op, {of, result}, operands);
        return result;
    }
    void run(Op op, std::initializer_list<uint32_t> operands = {}) { emit(code_, op, operands); }
    void run_switch(Id value, Id otherwise, const std::map<uint32_t, Id> &cases)
    {
        std::vector<uint32_t> operands;
        for (const auto &[literal, target] : cases)
            operands.insert(operands.end(), {literal, target});
        emit(code_, Switch, {value, otherwise}, operands);
    }
    void label(Id name) { run(Label, {name}); }
    void jump(Id to) { run(Branch, {to}); }
    Id ext(Ext function, Id of, std::initializer_list<uint32_t> operands)
    {
        const Id result = id();
        emit(code_, ExtInst, {of, result, glsl_, function}, operands);
        return result;
    }
    Id load(Id of, Id pointer) { return make(Load, of, {pointer}); }
    void store(Id pointer, Id value) { run(Store, {pointer, value}); }
    Id part(Id v, uint32_t component, Id of = 0) { return make(CompositeExtract, of ? of : real, {v, component}); }
    Id swizzle(Id v, uint32_t x, uint32_t y, uint32_t z, uint32_t w)
    {
        return x == 0 && y == 1 && z == 2 && w == 3 ? v : make(VectorShuffle, vec4, {v, v, x, y, z, w});
    }
    Id all(Id scalar) { return make(CompositeConstruct, vec4, {scalar, scalar, scalar, scalar}); }
    Id join(Id x, Id y, Id z, Id w) { return make(CompositeConstruct, vec4, {x, y, z, w}); }
    Id add(Id a, Id b, Id of = 0) { return make(FAdd, of ? of : vec4, {a, b}); }
    Id sub(Id a, Id b, Id of = 0) { return make(FSub, of ? of : vec4, {a, b}); }
    Id mul(Id a, Id b, Id of = 0) { return make(FMul, of ? of : vec4, {a, b}); }
    Id choose(Id condition, Id a, Id b, Id of = 0) { return make(Select, of ? of : vec4, {condition, a, b}); }
    Id truth(Id condition) { return choose(condition, one4, zero4); }
    Id dot(Id a, Id b, int count)
    {
        if (count == 4)
            return make(Dot, real, {a, b});
        const Id of = count == 3 ? vec3 : vec2;
        const auto cut = [&](Id v) {
            return count == 3 ? make(VectorShuffle, of, {v, v, 0, 1, 2}) : make(VectorShuffle, of, {v, v, 0, 1});
        };
        const Id x = cut(a), y = cut(b);
        return make(Dot, real, {x, y});
    }
    Id power(Id x, Id y)
    {
        /* Drivers disagree about the logarithm of zero. */
        const Id at_zero = choose(make(FOrdLessThan, boolean, {y, number(0)}),
                                  number(std::numeric_limits<float>::infinity()), number(0), real);
        const Id r = choose(make(FOrdEqual, boolean, {x, number(0)}), at_zero,
                            ext(Exp2, real, {mul(y, ext(Log2, real, {x}), real)}), real);
        return choose(make(FOrdEqual, boolean, {y, number(0)}), number(1), r, real);
    }
    /* Which components of v satisfy a condition code (1 less, 2 equal, 4 greater than zero). */
    Id passes(uint32_t condition, Id v)
    {
        static constexpr Op ops[8] = {FOrdLessThan, FOrdLessThan, FOrdEqual, FOrdLessThanEqual, FOrdGreaterThan,
                                      FOrdNotEqual, FOrdGreaterThanEqual, FOrdEqual};
        if (condition == 0 || condition == 7) {
            const Id v1 = condition ? always : never;
            return declare(ConstantComposite, bvec4, {v1, v1, v1, v1});
        }
        return make(ops[condition], bvec4, {v, zero4});
    }
    /* Components of now where mask has a bit (bit 0 is x), of before elsewhere. */
    Id merge(Id before, Id now, uint32_t mask)
    {
        if (mask == 15)
            return now;
        return make(VectorShuffle, vec4, {before, now, mask & 1 ? 4u : 0u, mask & 2 ? 5u : 1u,
                                          mask & 4 ? 6u : 2u, mask & 8 ? 7u : 3u});
    }

    /* The program runs in its own function, so it can return from anywhere. */
    void begin_body() { begin(body_); }
    void begin_main()
    {
        begin(main_);
        run(FunctionCall, {void_, id(), body_});
    }
    void end_function()
    {
        run(Return);
        run(FunctionEnd);
    }

    std::vector<uint32_t> finish(bool writes_depth)
    {
        std::vector<uint32_t> out{0x07230203, 0x00010300, 0, last_ + 1, 0};
        emit(out, Capability, {1});
        if (fragment_)
            emit(out, Capability, {51}); /* DerivativeControl */
        emit(out, ExtInstImport, {glsl_, 0x4c534c47, 0x6474732e, 0x3035342e, 0});
        emit(out, MemoryModel, {0, 1});
        emit(out, EntryPoint, {fragment_ ? 4u : 0u, main_, 0x6e69616d, 0}, interface_);
        if (fragment_)
            emit(out, ExecutionMode, {main_, 7});
        if (writes_depth)
            emit(out, ExecutionMode, {main_, 12});
        for (const auto *section : {&decorations_, &declarations_, &code_})
            out.insert(out.end(), section->begin(), section->end());
        return out;
    }

    Id boolean, real, integer, natural, vec2, vec3, vec4, ivec4, bvec2, bvec4, always, never, zero4, one4;

private:
    template <typename First, typename Second = std::initializer_list<uint32_t>>
    static void emit(std::vector<uint32_t> &out, Op op, const First &first, const Second &second = {})
    {
        out.push_back(static_cast<uint32_t>(first.size() + second.size() + 1) << 16 | op);
        out.insert(out.end(), first.begin(), first.end());
        out.insert(out.end(), second.begin(), second.end());
    }
    static void emit(std::vector<uint32_t> &out, Op op, std::initializer_list<uint32_t> first)
    {
        emit<std::initializer_list<uint32_t>>(out, op, first);
    }
    static void emit(std::vector<uint32_t> &out, Op op, std::initializer_list<uint32_t> first,
                     const std::vector<uint32_t> &second)
    {
        emit<std::initializer_list<uint32_t>, std::vector<uint32_t>>(out, op, first, second);
    }
    void begin(Id name)
    {
        run(Function, {void_, name, 0, procedure_});
        label(id());
    }

    bool fragment_;
    Id last_{2};
    Id glsl_{1}, main_{2}, void_{}, procedure_{}, body_{}, uniforms_{};
    std::map<std::vector<uint32_t>, Id> globals_;
    std::vector<uint32_t> decorations_, declarations_, code_;
    std::vector<uint32_t> interface_;
};

/* LIT, shared by both program types. */
Id lit(Module &m, Id s)
{
    const Id diffuse = m.ext(NMax, m.real, {m.part(s, 0), m.number(0)});
    const Id power = m.ext(NMin, m.real, {m.ext(NMax, m.real, {m.part(s, 3), m.number(-128)}), m.number(128)});
    const Id base = m.ext(NMax, m.real, {m.part(s, 1), m.number(0)});
    const Id lit = m.make(FOrdGreaterThan, m.boolean, {diffuse, m.number(0)});
    return m.join(m.number(1), diffuse, m.choose(lit, m.power(base, power), m.number(0), m.real), m.number(1));
}

/* Condition codes and write masks put x in the top bit in vertex programs. */
uint32_t reversed(uint32_t mask)
{
    return (mask >> 3 & 1) | (mask >> 1 & 2) | (mask << 1 & 4) | (mask << 3 & 8);
}

struct VertexInstruction {
    explicit VertexInstruction(const uint32_t *words) : w(words)
    {
        vec = bits(w[1], 22, 5);
        sca = bits(w[1], 27, 5);
        branch = sca == 0x08 || sca == 0x09 || sca == 0x11;
        call = sca == 0x0a || sca == 0x0b || sca == 0x12;
        ret = sca == 0x0c;
        end = w[3] & 1;
        target = bits(w[0], 23, 1) << 9 | bits(w[2], 0, 6) << 3 | bits(w[3], 29, 3);
    }
    const uint32_t *w;
    uint32_t vec, sca, target;
    bool branch, call, ret, end;
};

/* Marks the instructions that can run, and those that start a block. */
bool explore(const VertexState &state, std::vector<bool> &reached, std::vector<bool> &leaders)
{
    reached.assign(vertex_instruction_count, false);
    leaders.assign(vertex_instruction_count, false);
    bool jumps = false;
    std::vector<uint32_t> pending{state.start};
    while (!pending.empty()) {
        uint32_t pc = pending.back();
        pending.pop_back();
        if (pc < vertex_instruction_count)
            leaders[pc] = true;
        while (pc < vertex_instruction_count && !reached[pc]) {
            reached[pc] = true;
            const VertexInstruction in(state.program + pc * 4);
            if (in.branch || in.call) {
                jumps = true;
                pending.push_back(in.target);
            }
            if (in.branch || in.call || in.ret) {
                jumps = true;
                if (!in.end)
                    pending.push_back(pc + 1);
                break;
            }
            if (in.end)
                break;
            ++pc;
        }
    }
    return jumps;
}

/* Declare the outputs and copy the result registers to them. */
class VertexOutputs {
public:
    VertexOutputs(Module &m, uint32_t mask) : m_(m)
    {
        position_ = m.variable(m.vec4, Output);
        m.decorate(position_, BuiltIn, {Position});
        for (uint32_t i = 1; i < 16; ++i)
            if (mask >> i & 1) {
                out_[i] = m.variable(m.vec4, Output);
                m.decorate(out_[i], Location, {i});
            }
    }
    void write(const std::function<Id(uint32_t)> &result)
    {
        const Id p = result(0), w = m_.swizzle(p, 3, 3, 3, 3);
        const Id scaled = m_.mul(p, m_.uniform(vertex_uniform::scale));
        m_.store(position_, m_.add(scaled, m_.mul(w, m_.uniform(vertex_uniform::offset))));
        for (uint32_t i = 1; i < 16; ++i)
            if (out_[i])
                m_.store(out_[i], result(i));
    }

private:
    Module &m_;
    Id position_, out_[16]{};
};

}

std::vector<uint32_t> vertex_key(const VertexState &state)
{
    std::vector<bool> reached, leaders;
    explore(state, reached, leaders);
    std::vector<uint32_t> key{state.start};
    for (uint32_t pc = 0; pc < vertex_instruction_count; ++pc)
        if (reached[pc]) {
            key.push_back(pc);
            key.insert(key.end(), state.program + pc * 4, state.program + pc * 4 + 4);
        }
    return key;
}

VertexShader passthrough_vertex(uint32_t outputs)
{
    Module m(false);
    m.uniforms(vertex_binding, vertex_uniform::count);
    VertexShader shader;
    shader.inputs = outputs | 1;
    Id in[16]{};
    for (uint32_t i = 0; i < 16; ++i)
        if (shader.inputs >> i & 1) {
            in[i] = m.variable(m.vec4, Input);
            m.decorate(in[i], Location, {i});
        }
    VertexOutputs result(m, outputs);
    m.begin_body();
    m.end_function();
    m.begin_main();
    result.write([&](uint32_t i) { return m.load(m.vec4, in[i]); });
    m.end_function();
    shader.code = m.finish(false);
    return shader;
}

VertexShader translate_vertex(const VertexState &state, uint32_t outputs)
{
    Module m(false);
    m.uniforms(vertex_binding, vertex_uniform::count);
    VertexShader shader;
    std::vector<bool> reached, leaders;
    const bool jumps = explore(state, reached, leaders);

    Id temp[64]{}, in[16]{}, out[16]{}, cc[2]{}, address[2]{};
    const auto lazily = [&](Id &variable, Id initial) {
        return variable ? variable : variable = m.variable(m.vec4, Private, initial);
    };
    const Id no_address = m.declare(ConstantComposite, m.ivec4, {m.whole(0), m.whole(0), m.whole(0), m.whole(0)});
    const Id unwritten = m.vector(0, 0, 0, 1);
    for (Id &a : address)
        a = m.variable(m.ivec4, Private, no_address);
    for (Id &o : out)
        o = m.variable(m.vec4, Private, unwritten);
    for (Id &c : cc)
        c = m.variable(m.vec4, Private, m.zero4);
    const Id pc_variable = jumps ? m.variable(m.integer, Private, m.whole(static_cast<int32_t>(state.start))) : 0;
    const Id depth_variable = jumps ? m.variable(m.integer, Private, m.whole(0)) : 0;
    const Id stack_type = jumps ? m.type(TypeArray, {m.integer, m.bits32(8)}) : 0;
    const Id stack = jumps ? m.variable(stack_type, Private) : 0;

    VertexOutputs result(m, outputs);

    /* Writes one instruction. Returns the condition of its jump, or 0 without one. */
    const auto translate = [&](const VertexInstruction &i) -> Id {
        const uint32_t *w = i.w;
        const uint32_t condition = bits(w[0], 10, 3);
        const bool conditional = bits(w[0], 13, 1) && condition != 7;
        Id passed = 0;
        const auto condition_mask = [&] {
            if (!passed)
                passed = m.passes(condition, m.swizzle(m.load(m.vec4, cc[bits(w[0], 25, 1)]), bits(w[0], 8, 2),
                                                       bits(w[0], 6, 2), bits(w[0], 4, 2), bits(w[0], 2, 2)));
            return passed;
        };
        const uint32_t encoded[3] = {bits(w[1], 0, 8) << 9 | bits(w[2], 23, 9), bits(w[2], 6, 17),
                                     bits(w[2], 0, 6) << 11 | bits(w[3], 21, 11)};
        Id loaded[3]{};
        const auto source = [&](uint32_t n) {
            if (loaded[n])
                return loaded[n];
            const uint32_t e = encoded[n];
            Id v = m.zero4;
            switch (e & 3) {
            case 1: v = m.load(m.vec4, lazily(temp[bits(e, 2, 6)], m.zero4)); break;
            case 2: {
                const uint32_t index = bits(w[1], 8, 4);
                if (!in[index]) {
                    in[index] = m.variable(m.vec4, Input);
                    m.decorate(in[index], Location, {index});
                    shader.inputs |= 1u << index;
                }
                v = m.load(m.vec4, in[index]);
                break;
            }
            case 3: {
                const uint32_t index = bits(w[1], 12, 10);
                if (bits(w[3], 1, 1)) {
                    const Id offset = m.part(m.load(m.ivec4, address[bits(w[0], 24, 1)]), bits(w[0], 0, 2), m.integer);
                    const Id sum = m.make(IAdd, m.integer, {m.whole(static_cast<int32_t>(index)), offset});
                    const Id wrapped = m.make(BitwiseAnd, m.integer, {sum, m.whole(511)});
                    v = m.uniform_at(m.make(IAdd, m.integer, {wrapped, m.whole(vertex_uniform::constants)}));
                } else if (index < vertex_constant_count) {
                    v = m.uniform(vertex_uniform::constants + index);
                }
                break;
            }
            default: break;
            }
            v = m.swizzle(v, bits(e, 14, 2), bits(e, 12, 2), bits(e, 10, 2), bits(e, 8, 2));
            if (bits(w[0], 21 + n, 1))
                v = m.ext(FAbs, m.vec4, {v});
            if (bits(e, 16, 1))
                v = m.make(FNegate, m.vec4, {v});
            return loaded[n] = v;
        };
        const auto store = [&](Id value, uint32_t mask, bool to_output, uint32_t reg) {
            mask = reversed(mask);
            if (!mask)
                return;
            if (bits(w[0], 26, 1))
                value = m.ext(NMin, m.vec4, {m.ext(NMax, m.vec4, {value, m.zero4}), m.one4});
            const Id allowed = conditional ? condition_mask() : 0;
            const auto put = [&](Id variable) {
                const Id before = mask == 15 && !allowed ? 0 : m.load(m.vec4, variable);
                Id now = allowed ? m.choose(allowed, value, before) : value;
                if (before)
                    now = m.merge(before, now, mask);
                m.store(variable, now);
            };
            if (to_output && bits(w[3], 2, 5) < 16)
                put(out[bits(w[3], 2, 5)]);
            if (reg != 63)
                put(lazily(temp[reg], m.zero4));
            if (bits(w[0], 14, 1) || bits(w[0], 29, 1))
                put(cc[bits(w[0], 25, 1)]);
        };
        const auto compare = [&](Op op) { return m.truth(m.make(op, m.bvec4, {source(0), source(1)})); };

        Id vec = 0;
        switch (i.vec) {
        case 0x01: vec = source(0); break;
        case 0x02: vec = m.mul(source(0), source(1)); break;
        case 0x03: vec = m.add(source(0), source(2)); break;
        case 0x04: vec = m.add(m.mul(source(0), source(1)), source(2)); break;
        case 0x05: vec = m.all(m.dot(source(0), source(1), 3)); break;
        case 0x06: vec = m.all(m.add(m.dot(source(0), source(1), 3), m.part(source(1), 3), m.real)); break;
        case 0x07: vec = m.all(m.dot(source(0), source(1), 4)); break;
        case 0x08:
            vec = m.join(m.number(1), m.mul(m.part(source(0), 1), m.part(source(1), 1), m.real),
                         m.part(source(0), 2), m.part(source(1), 3));
            break;
        case 0x09: vec = m.choose(m.make(FOrdLessThan, m.bvec4, {source(1), source(0)}), source(1), source(0)); break;
        case 0x0a: vec = m.choose(m.make(FOrdLessThan, m.bvec4, {source(0), source(1)}), source(1), source(0)); break;
        case 0x0b: vec = compare(FOrdLessThan); break;
        case 0x0c: vec = compare(FOrdGreaterThanEqual); break;
        case 0x0e: vec = m.sub(source(0), m.ext(Floor, m.vec4, {source(0)})); break;
        case 0x0f: vec = m.ext(Floor, m.vec4, {source(0)}); break;
        case 0x10: vec = compare(FOrdEqual); break;
        case 0x11: vec = m.zero4; break;
        case 0x12: vec = compare(FOrdGreaterThan); break;
        case 0x13: vec = compare(FOrdLessThanEqual); break;
        case 0x14: vec = compare(FUnordNotEqual); break;
        case 0x15: vec = m.one4; break;
        case 0x16: vec = m.ext(FSign, m.vec4, {source(0)}); break;
        default: break; /* TXL: the shell binds no vertex textures */
        }

        Id sca = 0;
        const auto x = [&] { return m.part(source(2), 0); };
        const auto positive = [&](Id v) { return m.ext(NMax, m.real, {v, m.number(1e-30f)}); };
        const auto magnitude = [&](Id v) { return m.ext(FAbs, m.real, {v}); };
        switch (i.sca) {
        case 0x01: sca = source(2); break;
        case 0x02: sca = m.all(m.make(FDiv, m.real, {m.number(1), x()})); break;
        case 0x03: {
            const Id r = m.make(FDiv, m.real, {m.number(1), x()});
            const Id size = m.ext(NMin, m.real, {m.ext(NMax, m.real, {magnitude(r), m.number(5.42101e-20f)}),
                                                 m.number(1.884467e19f)});
            sca = m.all(m.choose(m.make(FOrdLessThan, m.boolean, {r, m.number(0)}),
                                 m.make(FNegate, m.real, {size}), size, m.real));
            break;
        }
        case 0x04: sca = m.all(m.ext(InverseSqrt, m.real, {positive(magnitude(x()))})); break;
        case 0x05: {
            const Id v = x(), floor = m.ext(Floor, m.real, {v});
            sca = m.join(m.ext(Exp2, m.real, {floor}), m.sub(v, floor, m.real), m.ext(Exp2, m.real, {v}), m.number(1));
            break;
        }
        case 0x06: {
            const Id v = magnitude(x()), log = m.ext(Log2, m.real, {positive(v)}), floor = m.ext(Floor, m.real, {log});
            sca = m.join(floor, m.make(FDiv, m.real, {v, m.ext(Exp2, m.real, {floor})}), log, m.number(1));
            break;
        }
        case 0x07: sca = lit(m, source(2)); break;
        case 0x0d: sca = m.all(m.ext(Log2, m.real, {positive(x())})); break;
        case 0x0e: sca = m.all(m.ext(Exp2, m.real, {x()})); break;
        case 0x0f: sca = m.all(m.ext(Sin, m.real, {x()})); break;
        case 0x10: sca = m.all(m.ext(Cos, m.real, {x()})); break;
        default: break;
        }

        Id taken = 0;
        if (i.sca == 0x11 || i.sca == 0x12) {
            const Id word = m.make(Bitcast, m.natural, {m.part(m.uniform(vertex_uniform::branch), 0)});
            const Id bit = m.make(BitwiseAnd, m.natural, {word, m.bits32(1u << bits(w[3], 23, 5))});
            taken = m.make(INotEqual, m.boolean, {bit, m.bits32(0)});
            if (!bits(w[3], 28, 1))
                taken = m.make(LogicalNot, m.boolean, {taken});
        } else if (i.branch || i.call || i.ret) {
            taken = condition == 7 ? m.always : m.make(Any, m.boolean, {condition_mask()});
        }

        if (i.vec == 0x0d && bits(w[3], 13, 4)) {
            const Id low = m.splat(-2048), high = m.splat(2047);
            const Id limited = m.ext(NMin, m.vec4, {m.ext(NMax, m.vec4, {source(0), low}), high});
            const Id now = m.make(ConvertFToS, m.ivec4, {m.ext(Floor, m.vec4, {limited})});
            const Id variable = address[bits(w[0], 15, 6) & 1], before = m.load(m.ivec4, variable);
            const uint32_t mask = reversed(bits(w[3], 13, 4));
            m.store(variable, m.make(VectorShuffle, m.ivec4, {before, now, mask & 1 ? 4u : 0u, mask & 2 ? 5u : 1u,
                                                              mask & 4 ? 6u : 2u, mask & 8 ? 7u : 3u}));
        }
        const bool vec_to_output = bits(w[0], 30, 1);
        if (vec)
            store(vec, bits(w[3], 13, 4), vec_to_output, bits(w[0], 15, 6));
        if (sca)
            store(sca, bits(w[3], 17, 4), !vec_to_output, bits(w[3], 7, 6));
        return taken;
    };

    m.begin_body();
    if (!jumps) {
        for (uint32_t pc = state.start; pc < vertex_instruction_count && reached[pc]; ++pc)
            translate(VertexInstruction(state.program + pc * 4));
    } else {
        /* Jumps can form any graph, so a loop picks the next block from the program counter. */
        const Id header = m.id(), pick = m.id(), merge = m.id(), next = m.id(), done = m.id();
        std::map<uint32_t, Id> blocks;
        for (uint32_t pc = 0; pc < vertex_instruction_count; ++pc)
            if (leaders[pc] && reached[pc])
                blocks[pc] = m.id();
        /* A program that never ends would take the driver down with it. */
        const Id budget = m.variable(m.integer, Private, m.whole(65536));
        m.jump(header);
        m.label(header);
        const Id left = m.load(m.integer, budget);
        m.store(budget, m.make(ISub, m.integer, {left, m.whole(1)}));
        const Id more = m.make(SGreaterThan, m.boolean, {left, m.whole(0)});
        m.run(LoopMerge, {done, next, 0});
        m.run(BranchConditional, {more, pick, done});
        m.label(pick);
        const Id counter = m.load(m.integer, pc_variable);
        const Id finished = m.id();
        m.run(SelectionMerge, {merge, 0});
        m.run_switch(counter, finished, blocks);
        const auto go = [&](uint32_t pc) {
            m.store(pc_variable, m.whole(static_cast<int32_t>(pc)));
            m.jump(merge);
        };
        const auto slot = [&](Id depth) {
            return m.make(AccessChain, m.type(TypePointer, {Private, m.integer}), {stack, depth});
        };
        for (const auto &[first, name] : blocks) {
            m.label(name);
            for (uint32_t pc = first;; ++pc) {
                const VertexInstruction i(state.program + pc * 4);
                const Id taken = translate(i);
                if (taken) {
                    const Id yes = m.id(), no = m.id();
                    m.run(SelectionMerge, {no, 0});
                    m.run(BranchConditional, {taken, yes, no});
                    m.label(yes);
                    if (i.ret) {
                        const Id some = m.id(), empty = m.id();
                        const Id depth = m.load(m.integer, depth_variable);
                        const Id nested = m.make(SGreaterThan, m.boolean, {depth, m.whole(0)});
                        m.run(SelectionMerge, {some, 0});
                        m.run(BranchConditional, {nested, some, empty});
                        m.label(empty);
                        m.run(Return);
                        m.label(some);
                        const Id top = m.make(ISub, m.integer, {depth, m.whole(1)});
                        m.store(depth_variable, top);
                        m.store(pc_variable, m.load(m.integer, slot(top)));
                        m.jump(merge);
                    } else {
                        if (i.call) {
                            const Id depth = m.load(m.integer, depth_variable);
                            m.store(slot(m.make(BitwiseAnd, m.integer, {depth, m.whole(7)})),
                                    m.whole(static_cast<int32_t>(pc + 1)));
                            m.store(depth_variable, m.make(IAdd, m.integer, {depth, m.whole(1)}));
                        }
                        go(i.target);
                    }
                    m.label(no);
                }
                if (i.end) {
                    m.run(Return);
                    break;
                }
                if (taken || pc + 1 >= vertex_instruction_count || leaders[pc + 1]) {
                    go(pc + 1);
                    break;
                }
            }
        }
        m.label(finished);
        m.run(Return);
        m.label(merge);
        m.jump(next);
        m.label(next);
        m.jump(header);
        m.label(done);
    }
    m.end_function();

    m.begin_main();
    result.write([&](uint32_t i) { return m.load(m.vec4, out[i]); });
    m.end_function();
    shader.code = m.finish(false);
    return shader;
}

uint32_t fragment_outputs(const FragmentProgram &program, bool two_sided)
{
    uint32_t outputs = 0;
    for (int i = 0; i < input_count; ++i)
        if (program.inputs >> i & 1 && i != input_position && i != input_facing) {
            outputs |= 1u << input_outputs[i];
            if (two_sided && (i == input_color0 || i == input_color1))
                outputs |= 1u << (input_outputs[i] + 2);
        }
    return outputs;
}

std::vector<uint32_t> translate_fragment(const FragmentProgram &program, const FragmentVariant &variant)
{
    Module m(true);
    uint32_t constants = 0;
    for (const FragmentOp &op : program.ops)
        constants += op.has_constant;
    m.uniforms(fragment_binding, fragment_uniform::constants + std::max(constants, 1u));

    Id varying[16]{}, textures[16]{};
    const uint32_t needed = fragment_outputs(program, variant.two_sided);
    for (uint32_t i = 1; i < 16; ++i)
        if (needed >> i & 1) {
            varying[i] = m.variable(m.vec4, Input);
            m.decorate(varying[i], Location, {i});
            if (variant.flat && i < 5)
                m.decorate(varying[i], Flat);
        }
    const Id coordinate = m.variable(m.vec4, Input);
    m.decorate(coordinate, BuiltIn, {FragCoord});
    const Id facing = m.variable(m.boolean, Input);
    m.decorate(facing, BuiltIn, {FrontFacing});
    const Id image = m.type(TypeSampledImage, {m.type(TypeImage, {m.real, 1, 0, 0, 0, 1, 0})});
    for (uint32_t i = 0; i < 16; ++i)
        if (program.textures >> i & 1) {
            textures[i] = m.variable(image, UniformConstant);
            m.decorate(textures[i], DescriptorSet, {0});
            m.decorate(textures[i], Binding, {texture_binding + i});
        }
    Id colors[4]{}, depth = 0;
    for (uint32_t i = 0; i < 4; ++i)
        if (variant.targets >> i & 1) {
            colors[i] = m.variable(m.vec4, Output);
            m.decorate(colors[i], Location, {i});
        }
    if (variant.depth) {
        depth = m.variable(m.real, Output);
        m.decorate(depth, BuiltIn, {FragDepth});
    }

    Id full[48]{}, half[48]{}, cc[2]{}, input[input_count]{};
    const auto reg = [&](bool is_half, uint32_t index) {
        Id &variable = is_half ? half[index] : full[index];
        return variable ? variable : variable = m.variable(m.vec4, Private, m.zero4);
    };
    for (Id &c : cc)
        c = m.variable(m.vec4, Private, m.zero4);
    const Id alive = m.variable(m.boolean, Private, m.always);

    m.begin_body();
    const auto clamped = [&](Id v, uint32_t precision) {
        const float limit = precision == 1 ? 65504.0f : precision == 2 ? 2.0f : 1.0f;
        const Id low = precision == 4 ? m.zero4 : m.splat(-limit);
        return m.ext(NMin, m.vec4, {m.ext(NMax, m.vec4, {v, low}), m.splat(limit)});
    };
    const Id window = program.inputs ? m.load(m.vec4, coordinate) : 0;
    const Id one_over_w = window ? m.part(window, 3) : 0;
    for (int i = 0; i < input_count; ++i) {
        if (!(program.inputs >> i & 1))
            continue;
        if (i == input_position) {
            const Id u = m.uniform(fragment_uniform::window);
            const Id x = m.mul(m.part(window, 0), m.part(u, 0), m.real);
            const Id y = m.mul(m.part(window, 1), m.part(u, 1), m.real);
            input[i] = m.join(x, m.add(m.part(u, 2), m.mul(m.part(u, 3), y, m.real), m.real), m.part(window, 2), one_over_w);
        } else if (i == input_facing) {
            input[i] = m.all(m.choose(m.load(m.boolean, facing), m.number(1), m.number(-1), m.real));
        } else {
            const int from = input_outputs[i];
            Id v = m.load(m.vec4, varying[from]);
            if (i == input_color0 || i == input_color1) {
                if (variant.two_sided) {
                    const Id front = m.load(m.boolean, facing);
                    const Id mask = m.make(CompositeConstruct, m.bvec4, {front, front, front, front});
                    v = m.choose(mask, v, m.load(m.vec4, varying[from + 2]));
                }
                v = clamped(v, 4);
            } else if (i >= input_texcoord0 && variant.two_components >> (i - input_texcoord0) & 1) {
                v = m.join(m.part(v, 0), m.part(v, 1), m.number(0), m.make(FDiv, m.real, {m.number(1), one_over_w}));
            }
            input[i] = v;
        }
    }

    struct Scope {
        uint32_t middle, end;
        Id other, merge, next, header; /* header is 0 for a branch */
        Id counter;
    };
    std::vector<Scope> scopes;
    uint32_t constant_index = fragment_uniform::constants;
    const auto close = [&](uint32_t pc) {
        while (!scopes.empty()) {
            Scope &scope = scopes.back();
            if (!scope.header && scope.middle == pc && scope.middle != scope.end) {
                m.jump(scope.merge);
                m.label(scope.other);
                scope.other = 0;
                scope.middle = scope.end;
            }
            if (scope.end > pc)
                break;
            if (scope.header) {
                m.jump(scope.next);
                m.label(scope.next);
                m.store(scope.counter, m.make(ISub, m.integer, {m.load(m.integer, scope.counter), m.whole(1)}));
                m.jump(scope.header);
            } else {
                m.jump(scope.merge);
                if (scope.other) {
                    m.label(scope.other);
                    m.jump(scope.merge);
                }
            }
            m.label(scope.merge);
            scopes.pop_back();
        }
    };

    for (uint32_t pc = 0; pc < program.ops.size(); ++pc) {
        close(pc);
        const FragmentOp &op = program.ops[pc];
        const Id constant = op.has_constant ? constant_index++ : 0;
        Id passed = 0;
        const auto condition = [&] {
            if (!passed)
                passed = m.passes(op.condition, op.condition == 7 ? 0
                    : m.swizzle(m.load(m.vec4, cc[op.condition_register]), op.condition_swizzle[0],
                                op.condition_swizzle[1], op.condition_swizzle[2], op.condition_swizzle[3]));
            return passed;
        };
        const auto any = [&] { return op.condition == 7 ? m.always : m.make(Any, m.boolean, {condition()}); };

        if (op.opcode >= op_brk) {
            if (op.opcode == op_ife) {
                const Id yes = m.id(), no = m.id(), merge = m.id(), taken = any();
                m.run(SelectionMerge, {merge, 0});
                m.run(BranchConditional, {taken, yes, no});
                m.label(yes);
                scopes.push_back({op.else_index, std::max(op.end_index, pc + 1), no, merge, 0, 0, 0});
            } else if (op.opcode == op_loop || op.opcode == op_rep) {
                const Id counter = m.variable(m.integer, Private, m.whole(0));
                const Id header = m.id(), test = m.id(), body = m.id(), next = m.id(), merge = m.id();
                m.store(counter, m.choose(any(), m.whole(static_cast<int32_t>(op.repeat)), m.whole(0), m.integer));
                m.jump(header);
                m.label(header);
                m.run(LoopMerge, {merge, next, 0});
                m.jump(test);
                m.label(test);
                m.run(BranchConditional, {m.make(SGreaterThan, m.boolean, {m.load(m.integer, counter), m.whole(0)}),
                                          body, merge});
                m.label(body);
                scopes.push_back({0, std::max(op.end_index, pc + 1), 0, merge, next, header, counter});
            } else if (op.opcode == op_brk || op.opcode == op_ret) {
                const auto loop = std::find_if(scopes.rbegin(), scopes.rend(), [](const Scope &s) { return s.header; });
                const Id leave = m.id(), stay = m.id(), taken = any();
                m.run(SelectionMerge, {stay, 0});
                m.run(BranchConditional, {taken, leave, stay});
                m.label(leave);
                if (op.opcode == op_brk && loop != scopes.rend())
                    m.jump(loop->merge);
                else
                    m.run(Return);
                m.label(stay);
            }
            continue;
        }

        Id loaded[3]{};
        const auto s = [&](int n) {
            if (loaded[n])
                return loaded[n];
            const FragmentSource &src = op.src[n];
            Id v;
            if (src.kind == FragmentSource::temp)
                v = m.load(m.vec4, reg(src.half, src.index));
            else if (src.kind == FragmentSource::constant)
                v = m.uniform(constant);
            else
                v = src.one_over_w && src.index >= input_texcoord0 && src.index < input_facing
                    ? m.mul(input[src.index], m.all(one_over_w)) : input[src.index];
            v = m.swizzle(v, src.swizzle[0], src.swizzle[1], src.swizzle[2], src.swizzle[3]);
            if (src.clamp == 4)
                v = clamped(v, 4);
            if (src.absolute)
                v = m.ext(FAbs, m.vec4, {v});
            if (src.clamp && src.clamp != 4)
                v = clamped(v, src.clamp);
            if (src.negate)
                v = m.make(FNegate, m.vec4, {v});
            return loaded[n] = v;
        };
        const auto compare = [&](Op how) { return m.truth(m.make(how, m.bvec4, {s(0), s(1)})); };
        const auto scalar = [&](Ext function) { return m.all(m.ext(function, m.real, {m.part(s(0), 0)})); };
        const auto pair = [&](Id v) { return m.make(VectorShuffle, m.vec2, {v, v, 0, 1}); };
        const auto pack = [&](Ext function, bool two) {
            return m.all(m.make(Bitcast, m.real, {m.ext(function, m.natural, {two ? pair(s(0)) : s(0)})}));
        };
        const auto unpack = [&](Ext function, bool two) {
            const Id v = m.ext(function, two ? m.vec2 : m.vec4, {m.make(Bitcast, m.natural, {m.part(s(0), 0)})});
            return two ? m.make(VectorShuffle, m.vec4, {v, v, 0, 1, 0, 1}) : v;
        };
        const auto sample = [&](Id coord, Id bias, Id level) {
            const uint32_t unit = op.texture;
            const Id u = m.uniform(fragment_uniform::coord + unit);
            const Id normalized = m.mul(pair(coord), pair(u), m.vec2);
            const Id texels = m.mul(pair(coord), m.make(VectorShuffle, m.vec2, {u, u, 2, 3}), m.vec2);
            const Id limit = m.declare(ConstantComposite, m.vec2, {m.number(1e6f), m.number(1e6f)});
            const Id inside = m.make(All, m.boolean, {m.make(FOrdLessThan, m.bvec2, {m.ext(FAbs, m.vec2, {texels}), limit})});
            const Id source = m.load(image, textures[unit]);
            const Id texel = level ? m.make(ImageSampleExplicitLod, m.vec4, {source, normalized, 2, level})
                : bias ? m.make(ImageSampleImplicitLod, m.vec4, {source, normalized, 1, bias})
                : m.make(ImageSampleImplicitLod, m.vec4, {source, normalized});
            const Id mask = m.make(CompositeConstruct, m.bvec4, {inside, inside, inside, inside});
            return m.choose(mask, texel, m.uniform(fragment_uniform::border + unit));
        };

        Id d = 0;
        switch (op.opcode) {
        case op_kil:
            m.store(alive, m.make(LogicalAnd, m.boolean, {m.load(m.boolean, alive), m.make(LogicalNot, m.boolean, {any()})}));
            continue;
        case op_mov: d = s(0); break;
        case op_mul: d = m.mul(s(0), s(1)); break;
        case op_add: d = m.add(s(0), s(1)); break;
        case op_mad: d = m.add(m.mul(s(0), s(1)), s(2)); break;
        case op_dp2: d = m.all(m.dot(s(0), s(1), 2)); break;
        case op_dp2a: d = m.all(m.add(m.dot(s(0), s(1), 2), m.part(s(2), 0), m.real)); break;
        case op_dp3: d = m.all(m.dot(s(0), s(1), 3)); break;
        case op_dp4: d = m.all(m.dot(s(0), s(1), 4)); break;
        case op_dst:
            d = m.join(m.number(1), m.mul(m.part(s(0), 1), m.part(s(1), 1), m.real), m.part(s(0), 2), m.part(s(1), 3));
            break;
        case op_min: d = m.choose(m.make(FOrdLessThan, m.bvec4, {s(0), s(1)}), s(0), s(1)); break;
        case op_max: d = m.choose(m.make(FOrdGreaterThan, m.bvec4, {s(0), s(1)}), s(0), s(1)); break;
        case op_slt: d = compare(FOrdLessThan); break;
        case op_sge: d = compare(FOrdGreaterThanEqual); break;
        case op_sle: d = compare(FOrdLessThanEqual); break;
        case op_sgt: d = compare(FOrdGreaterThan); break;
        case op_sne: d = compare(FUnordNotEqual); break;
        case op_seq: d = compare(FOrdEqual); break;
        case op_str: d = m.one4; break;
        case op_sfl: d = m.zero4; break;
        case op_frc: d = m.sub(s(0), m.ext(Floor, m.vec4, {s(0)})); break;
        case op_flr: d = m.ext(Floor, m.vec4, {s(0)}); break;
        case op_ddx: d = m.make(DPdxFine, m.vec4, {s(0)}); break;
        case op_ddy: d = m.make(DPdyFine, m.vec4, {s(0)}); break;
        case op_tex: case op_txd: d = sample(s(0), 0, 0); break; /* explicit gradients use the implicit ones */
        case op_txp: d = sample(m.make(FDiv, m.vec4, {s(0), m.swizzle(s(0), 3, 3, 3, 3)}), 0, 0); break;
        case op_txb: d = sample(s(0), m.part(s(0), 3), 0); break;
        case op_txl: d = sample(s(0), 0, m.part(s(1), 0)); break;
        case op_rcp: d = m.all(m.make(FDiv, m.real, {m.number(1), m.part(s(0), 0)})); break;
        case op_rsq: d = m.all(m.ext(InverseSqrt, m.real, {m.ext(FAbs, m.real, {m.part(s(0), 0)})})); break;
        case op_ex2: d = scalar(Exp2); break;
        case op_lg2: d = scalar(Log2); break;
        case op_sin: d = scalar(Sin); break;
        case op_cos: d = scalar(Cos); break;
        case op_pow: d = m.all(m.power(m.part(s(0), 0), m.part(s(1), 0))); break;
        case op_lit: d = lit(m, s(0)); break;
        case op_lif: {
            const Id y = m.part(s(0), 1);
            const Id bright = m.choose(m.make(FOrdGreaterThan, m.boolean, {y, m.number(0)}),
                                       m.ext(Exp2, m.real, {m.part(s(0), 3)}), m.number(0), m.real);
            d = m.join(m.number(1), m.ext(NMax, m.real, {y, m.number(0)}), bright, m.number(1));
            break;
        }
        case op_lrp: d = m.add(m.mul(s(0), m.sub(s(1), s(2))), s(2)); break;
        case op_refl: {
            const Id ratio = m.make(FDiv, m.real, {m.mul(m.number(2), m.dot(s(0), s(1), 3), m.real), m.dot(s(0), s(0), 3)});
            d = m.sub(m.mul(m.all(ratio), s(0)), s(1));
            break;
        }
        case op_nrm: {
            const Id square = m.dot(s(0), s(0), 3);
            const Id inverse = m.choose(m.make(FOrdGreaterThan, m.boolean, {square, m.number(0)}),
                                        m.ext(InverseSqrt, m.real, {square}), m.number(1), m.real);
            d = m.mul(s(0), m.all(inverse));
            break;
        }
        case op_div: d = m.make(FDiv, m.vec4, {s(0), m.swizzle(s(1), 0, 0, 0, 0)}); break;
        case op_divsq: {
            const Id inverse = m.ext(InverseSqrt, m.real, {m.ext(FAbs, m.real, {m.part(s(1), 0)})});
            d = m.choose(m.make(FOrdEqual, m.bvec4, {s(0), m.zero4}), m.zero4, m.mul(s(0), m.all(inverse)));
            break;
        }
        case op_pk2: d = pack(PackHalf2x16, true); break;
        case op_up2: d = unpack(UnpackHalf2x16, true); break;
        case op_pk16: d = pack(PackUnorm2x16, true); break;
        case op_up16: d = unpack(UnpackUnorm2x16, true); break;
        case op_pk4: d = pack(PackSnorm4x8, false); break;
        case op_up4: d = unpack(UnpackSnorm4x8, false); break;
        case op_pkb: case op_pkg: d = pack(PackUnorm4x8, false); break;
        case op_upb: case op_upg: d = unpack(UnpackUnorm4x8, false); break;
        default: continue; /* NOP and fences; the software renderer reports unknown opcodes */
        }

        if (!op.mask)
            continue;
        if (op.expand && program.textures)
            d = m.sub(m.mul(d, m.splat(2)), m.one4);
        if (op.scale != 1.0f)
            d = m.mul(d, m.splat(op.scale));
        if (op.saturate)
            d = clamped(d, 4);
        else if (op.clamp)
            d = clamped(d, op.clamp);
        const Id allowed = op.condition == 7 ? 0 : condition();
        const auto put = [&](Id variable) {
            const Id before = op.mask == 15 && !allowed ? 0 : m.load(m.vec4, variable);
            Id now = allowed ? m.choose(allowed, d, before) : d;
            if (before)
                now = m.merge(before, now, op.mask);
            m.store(variable, now);
        };
        if (!op.no_dst)
            put(reg(op.half, op.dst));
        if (op.set_condition)
            put(cc[op.condition_update]);
    }
    close(UINT32_MAX);
    m.end_function();

    m.begin_main();
    static constexpr uint32_t full_outputs[4] = {0, 2, 3, 4}, half_outputs[4] = {0, 4, 6, 8};
    Id shaded[4];
    for (uint32_t i = 0; i < 4; ++i)
        shaded[i] = i && !colors[i] ? 0
            : m.load(m.vec4, reg(!variant.full_registers, variant.full_registers ? full_outputs[i] : half_outputs[i]));

    /* Alpha function bits: 1 less, 2 equal, 4 greater. */
    const Id test = m.uniform(fragment_uniform::alpha), reference = m.part(test, 0), value = m.part(shaded[0], 3);
    const Id function = m.make(Bitcast, m.natural, {m.part(test, 1)});
    const auto wants = [&](uint32_t bit, Op how) {
        const Id set = m.make(INotEqual, m.boolean, {m.make(BitwiseAnd, m.natural, {function, m.bits32(bit)}), m.bits32(0)});
        return m.make(LogicalAnd, m.boolean, {set, m.make(how, m.boolean, {value, reference})});
    };
    const Id less = wants(1, FOrdLessThan), equal = wants(2, FOrdEqual), greater = wants(4, FOrdGreaterThan);
    const Id unconditional = m.make(INotEqual, m.boolean, {m.make(BitwiseAnd, m.natural, {function, m.bits32(8)}), m.bits32(0)});
    const Id passed = m.make(LogicalOr, m.boolean, {m.make(LogicalOr, m.boolean, {less, equal}),
                                                    m.make(LogicalOr, m.boolean, {greater, unconditional})});
    const Id kept = m.make(LogicalAnd, m.boolean, {m.load(m.boolean, alive), passed});
    const Id drop = m.id(), keep = m.id();
    m.run(SelectionMerge, {keep, 0});
    m.run(BranchConditional, {kept, keep, drop});
    m.label(drop);
    m.run(Kill);
    m.label(keep);

    for (uint32_t i = 0; i < 4; ++i) {
        if (!colors[i])
            continue;
        Id v = shaded[i];
        if (variant.srgb) {
            const Id c = clamped(v, 4);
            const Id low = m.mul(c, m.splat(12.92f));
            const Id curve = m.ext(Exp2, m.vec4, {m.mul(m.ext(Log2, m.vec4, {c}), m.splat(1 / 2.4f))});
            const Id high = m.sub(m.mul(curve, m.splat(1.055f)), m.splat(0.055f));
            v = m.merge(v, m.choose(m.make(FOrdLessThanEqual, m.bvec4, {c, m.splat(0.0031308f)}), low, high), 7);
        }
        if (variant.target == FragmentVariant::unorm)
            v = clamped(v, 4); /* NaN becomes 0 */
        else if (variant.target == FragmentVariant::half) /* and here it saturates */
            v = m.choose(m.make(IsNan, m.bvec4, {v}), m.splat(65504), clamped(v, 1));
        if (variant.swizzle)
            v = variant.swizzle == 1 ? m.swizzle(v, 2, 2, 2, 3) : m.swizzle(v, 1, 2, 2, 3);
        m.store(colors[i], v);
    }
    if (depth) {
        const Id z = m.part(m.load(m.vec4, reg(false, 1)), 2);
        m.store(depth, m.ext(NMin, m.real, {m.ext(NMax, m.real, {z, m.number(0)}), m.number(1)}));
    }
    m.end_function();
    return m.finish(variant.depth);
}

}
