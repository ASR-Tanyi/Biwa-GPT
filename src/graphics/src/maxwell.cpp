// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/maxwell.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <map>

namespace biwa::graphics {
namespace {

// SPIR-V 1.0 core grammar, Khronos registry. The entry point interface lists
// only Input and Output variables in this version.
enum class Op : std::uint16_t {
    kExtInstImport = 11, kExtInst = 12, kMemoryModel = 14, kEntryPoint = 15, kExecutionMode = 16, kCapability = 17,
    kTypeVoid = 19, kTypeBool = 20, kTypeInt = 21, kTypeFloat = 22, kTypeVector = 23,
    kTypeStruct = 30, kTypePointer = 32, kTypeFunction = 33, kConstant = 43, kSpecConstantFalse = 49,
    kFunction = 54, kFunctionEnd = 56, kVariable = 59, kLoad = 61, kStore = 62,
    kAccessChain = 65, kDecorate = 71, kMemberDecorate = 72,
    kCompositeConstruct = 80, kCompositeExtract = 81,
    kConvertSToF = 111, kConvertUToF = 112, kBitcast = 124, kFNegate = 127, kFAdd = 129, kFSub = 131, kFMul = 133, kFDiv = 136,
    kSelect = 169, kIEqual = 170, kShiftLeftLogical = 196, kBitwiseOr = 197, kBitwiseAnd = 199, kLabel = 248, kReturn = 253,
};

enum class Glsl : std::uint32_t {
    kAbs = 4, kExp2 = 29, kLog2 = 30, kSqrt = 31, kFma = 50,
    kPackHalf2 = 58, kUnpackHalf2 = 62, kMinNumber = 79, kMaxNumber = 80,
};

using Id = std::uint32_t;
using Words = std::vector<std::uint32_t>;
constexpr std::uint32_t kInput = 1;
constexpr std::uint32_t kUniform = 2;
constexpr std::uint32_t kOutput = 3;
constexpr std::uint32_t kSpecId = 1;
constexpr std::uint32_t kBlock = 2;
constexpr std::uint32_t kBuiltIn = 11;
constexpr std::uint32_t kLocation = 30;
constexpr std::uint32_t kBinding = 33;
constexpr std::uint32_t kDescriptorSet = 34;
constexpr std::uint32_t kOffset = 35;
constexpr std::uint32_t kNoContraction = 42;
constexpr unsigned kZeroRegister = 255;

void Emit(Words& section, Op op, std::span<const std::uint32_t> operands) {
    section.push_back(static_cast<std::uint32_t>((operands.size() + 1) << 16) | static_cast<std::uint16_t>(op));
    section.insert(section.end(), operands.begin(), operands.end());
}

void Emit(Words& section, Op op, std::initializer_list<std::uint32_t> operands) {
    Emit(section, op, std::span(operands.begin(), operands.size()));
}

template <typename T>
T Read(std::span<const std::byte> image, std::size_t offset) {
    T value;
    std::memcpy(&value, image.data() + offset, sizeof(value));
    return value;
}

constexpr std::uint64_t Field(unsigned shift, unsigned width) {
    return ((UINT64_C(1) << width) - 1) << shift;
}

bool Matches(std::uint64_t word, std::uint64_t encoding, std::uint64_t operands) {
    return (word & ~operands) == encoding;
}

constexpr auto kDestination = Field(0, 8);
constexpr auto kSourceA = Field(8, 8);
constexpr auto kSourceB = Field(20, 8);
constexpr auto kCbufOperand = Field(20, 19);
constexpr auto kImmediate = kCbufOperand | Field(56, 1);

enum class HalfForm { kAddConstant, kAddImmediate, kMulRegister, kMulImmediate, kFmaRegister, kFmaImmediate };
enum class HalfInput : unsigned { kPacked, kFloat, kLow, kHigh };

class Translator {
   public:
    Translator(ShaderStage stage, std::span<const std::byte> constants);
    Result<MaxwellShader> Run(std::span<const std::byte> code);

   private:
    Status Instruction(std::uint64_t word);
    Id NewId() { return next_id_++; }
    Id Constant(std::uint32_t bits);
    Result<Id> ReadConstantBank(std::uint64_t word);
    Id UniformWord(unsigned member);
    void DeclareUniforms();
    Id FragmentCoordinate(unsigned component);
    Id Binary(Op op, Id type, Id left, Id right);
    Id Ext(Glsl op, Id type, std::initializer_list<Id> args);
    Id FloatOperand(Id bits, bool ftz = false, bool negate = false);
    Status HalfArithmetic(std::uint64_t word, HalfForm form);
    Id HalfOperand(Id bits, HalfInput swizzle, unsigned lane);
    Status MultiplyOrAdd(std::uint64_t word, Id rhs, Op op, bool ftz);
    Status SpecialFunction(std::uint64_t word);
    Id MinMax(Id left_bits, Id right_bits, bool minimum);
    Id ReadRegister(unsigned reg, bool allow_reduced = false) {
        return reg == kZeroRegister ? Constant(0) : !allow_reduced && range_reduced_[reg] ? 0 : registers_[reg];
    }
    void WriteRegister(unsigned reg, Id id) {
        if (reg != kZeroRegister) {
            registers_[reg] = id;
            range_reduced_[reg] = false;
        }
    }
    Id Bitcast(Id type, Id value);
    Id FlushDenormals(Id bits);

    const ShaderStage stage_;
    const std::span<const std::byte> bank_one_;
    Id next_id_ = 1;
    Words annotations_, declarations_, body_;
    Id main_, void_, uint_, int_, float_, vec2_, vec4_, fn_;
    Id input_ = 0;
    Id input_value_ = 0;
    Id output_ = 0;
    Id glsl_ = 0;
    Id driver_buffer_ = 0;
    Id driver_word_ptr_ = 0;
    std::vector<Id> uniform_values_{0, 0};
    std::vector<MaxwellUniformWord> uniform_words_;
    std::array<bool, kZeroRegister> range_reduced_{};
    Id bool_ = 0;
    std::map<std::uint32_t, Id> constants_;
    std::array<Id, kZeroRegister> registers_{};
    std::array<Id, 4> position_{};
};

Translator::Translator(ShaderStage stage, std::span<const std::byte> constants)
    : stage_(stage), bank_one_(constants), main_(NewId()), void_(NewId()), uint_(NewId()), int_(NewId()),
      float_(NewId()), vec2_(NewId()), vec4_(NewId()), fn_(NewId()) {
    Emit(declarations_, Op::kTypeVoid, {void_});
    Emit(declarations_, Op::kTypeInt, {uint_, 32, 0});
    Emit(declarations_, Op::kTypeInt, {int_, 32, 1});
    Emit(declarations_, Op::kTypeFloat, {float_, 32});
    Emit(declarations_, Op::kTypeVector, {vec2_, float_, 2});
    Emit(declarations_, Op::kTypeVector, {vec4_, float_, 4});
    Emit(declarations_, Op::kTypeFunction, {fn_, void_});
    const auto output_ptr = NewId();
    output_ = NewId();
    Emit(declarations_, Op::kTypePointer, {output_ptr, kOutput, vec4_});
    Emit(declarations_, Op::kVariable, {output_ptr, output_, kOutput});
    Emit(body_, Op::kFunction, {void_, main_, 0, fn_});
    Emit(body_, Op::kLabel, {NewId()});
    if (stage_ == ShaderStage::kVertex) {
        const auto input_ptr = NewId();
        input_ = NewId();
        input_value_ = NewId();
        Emit(declarations_, Op::kTypePointer, {input_ptr, kInput, vec2_});
        Emit(declarations_, Op::kVariable, {input_ptr, input_, kInput});
        Emit(annotations_, Op::kDecorate, {input_, kLocation, 0});
        Emit(annotations_, Op::kDecorate, {output_, kBuiltIn, 0});  // Position
        Emit(body_, Op::kLoad, {vec2_, input_value_, input_});
    } else {
        Emit(annotations_, Op::kDecorate, {output_, kLocation, 0});
    }
}

Id Translator::Constant(std::uint32_t bits) {
    const auto [it, inserted] = constants_.try_emplace(bits, next_id_);
    if (inserted) {
        Emit(declarations_, Op::kConstant, {uint_, NewId(), bits});
    }
    return it->second;
}

Id Translator::UniformWord(unsigned member) {
    if (driver_buffer_ == 0) {
        driver_word_ptr_ = NewId();
        driver_buffer_ = NewId();
    }
    auto& value = uniform_values_[member];
    if (value == 0) {
        const auto word = NewId();
        value = NewId();
        Emit(body_, Op::kAccessChain, {driver_word_ptr_, word, driver_buffer_, Constant(member)});
        Emit(body_, Op::kLoad, {uint_, value, word});
    }
    return value;
}

void Translator::DeclareUniforms() {
    if (driver_buffer_ == 0) {
        return;
    }
    const auto block = NewId();
    const auto block_ptr = NewId();
    Words members(1 + uniform_values_.size(), uint_);
    members.front() = block;
    Emit(declarations_, Op::kTypeStruct, members);
    Emit(declarations_, Op::kTypePointer, {block_ptr, kUniform, block});
    Emit(declarations_, Op::kTypePointer, {driver_word_ptr_, kUniform, uint_});
    Emit(declarations_, Op::kVariable, {block_ptr, driver_buffer_, kUniform});
    Emit(annotations_, Op::kDecorate, {block, kBlock});
    for (unsigned i = 0; i < uniform_values_.size(); ++i) {
        Emit(annotations_, Op::kMemberDecorate, {block, i, kOffset, i * 4});
    }
    Emit(annotations_, Op::kDecorate, {driver_buffer_, kDescriptorSet, 0});
    Emit(annotations_, Op::kDecorate, {driver_buffer_, kBinding, static_cast<std::uint32_t>(stage_)});
}

Result<Id> Translator::ReadConstantBank(std::uint64_t word) {
    const auto bank = static_cast<std::uint32_t>((word >> 34) & 31);
    const auto offset = static_cast<std::uint32_t>((word >> 20) & 0x3fff) * 4;
    if (bank == 0 && offset == kDriverBaseInstanceOffset) {
        return UniformWord(0);
    }
    if (bank == 1 && offset + sizeof(std::uint32_t) <= bank_one_.size()) {
        return Constant(Read<std::uint32_t>(bank_one_, offset));
    }
    constexpr unsigned first_application_bank = 3;
    if (bank >= first_application_bank && bank < first_application_bank + kMaxwellUniformSlots) {
        const MaxwellUniformWord location{bank - first_application_bank, offset};
        const auto existing = std::ranges::find(uniform_words_, location);
        const auto member = 2 + static_cast<unsigned>(existing - uniform_words_.begin());
        if (existing == uniform_words_.end()) {
            uniform_words_.push_back(location);
            uniform_values_.push_back(0);
        }
        return UniformWord(member);
    }
    return Failf(Errc::kUnsupported, "unsupported Maxwell constant c[{}][0x{:x}]", bank, offset);
}

Id Translator::FragmentCoordinate(unsigned component) {
    if (input_ == 0) {
        const auto pointer = NewId();
        input_ = NewId();
        input_value_ = NewId();
        Emit(declarations_, Op::kTypePointer, {pointer, kInput, vec4_});
        Emit(declarations_, Op::kVariable, {pointer, input_, kInput});
        Emit(annotations_, Op::kDecorate, {input_, kBuiltIn, 15});  // FragCoord
        Emit(body_, Op::kLoad, {vec4_, input_value_, input_});
    }
    const auto physical = NewId();
    Emit(body_, Op::kCompositeExtract, {float_, physical, input_value_, component});
    if (component != 1) {
        return physical;
    }
    const auto height = NewId();
    Emit(body_, Op::kConvertUToF, {float_, height, UniformWord(1)});
    return Binary(Op::kFSub, float_, height, physical);
}

Id Translator::Binary(Op op, Id type, Id left, Id right) {
    const auto id = NewId();
    Emit(body_, op, {type, id, left, right});
    if (op == Op::kFAdd || op == Op::kFSub || op == Op::kFMul) {
        Emit(annotations_, Op::kDecorate, {id, kNoContraction});
    }
    return id;
}

Id Translator::Ext(Glsl op, Id type, std::initializer_list<Id> args) {
    if (!glsl_) {
        glsl_ = NewId();
    }
    const auto id = NewId();
    body_.insert(body_.end(), {
        static_cast<std::uint32_t>(((args.size() + 5) << 16) | static_cast<std::uint16_t>(Op::kExtInst)),
        type, id, glsl_, static_cast<std::uint32_t>(op),
    });
    body_.insert(body_.end(), args);
    return id;
}

Id Translator::Bitcast(Id type, Id value) {
    const auto id = NewId();
    Emit(body_, Op::kBitcast, {type, id, value});
    return id;
}

Id Translator::FlushDenormals(Id bits) {
    if (bool_ == 0) {
        bool_ = NewId();
        Emit(declarations_, Op::kTypeBool, {bool_});
    }
    const auto exponent = NewId();
    const auto sign = NewId();
    const auto zero_exponent = NewId();
    const auto flushed = NewId();
    Emit(body_, Op::kBitwiseAnd, {uint_, exponent, bits, Constant(0x7f800000)});
    Emit(body_, Op::kBitwiseAnd, {uint_, sign, bits, Constant(0x80000000)});
    Emit(body_, Op::kIEqual, {bool_, zero_exponent, exponent, Constant(0)});
    Emit(body_, Op::kSelect, {uint_, flushed, zero_exponent, sign, bits});
    return flushed;
}

Id Translator::FloatOperand(Id bits, bool ftz, bool negate) {
    const auto value = Bitcast(float_, ftz ? FlushDenormals(bits) : bits);
    if (!negate) {
        return value;
    }
    const auto negated = NewId();
    Emit(body_, Op::kFNegate, {float_, negated, value});
    return negated;
}

Status Translator::MultiplyOrAdd(std::uint64_t word, Id rhs, Op op, bool ftz) {
    const auto lhs = ReadRegister((word >> 8) & 255);
    if (!lhs || !rhs) {
        return Fail(Errc::kCorrupt, "Maxwell FP arithmetic reads an undefined register");
    }
    const auto a = FloatOperand(lhs, ftz);
    const auto b = FloatOperand(rhs, ftz);
    const auto result = Bitcast(uint_, Binary(op, float_, a, b));
    WriteRegister(word & 255, ftz ? FlushDenormals(result) : result);
    return {};
}

Id Translator::HalfOperand(Id bits, HalfInput swizzle, unsigned lane) {
    if (swizzle == HalfInput::kFloat) {
        return FloatOperand(bits);
    }
    const auto unpacked = Ext(Glsl::kUnpackHalf2, vec2_, {bits});
    const auto component = swizzle == HalfInput::kLow ? 0u : swizzle == HalfInput::kHigh ? 1u : lane;
    const auto value = NewId();
    Emit(body_, Op::kCompositeExtract, {float_, value, unpacked, component});
    return value;
}

Status Translator::HalfArithmetic(std::uint64_t word, HalfForm form) {
    const auto destination = static_cast<unsigned>(word & 255);
    const auto output = (word >> 49) & 3;
    if (output == 3) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell half arithmetic destination merge");
    }
    const auto a_bits = ReadRegister((word >> 8) & 255);
    const auto a_swizzle = static_cast<HalfInput>((word >> 47) & 3);
    const auto a_negate = (form == HalfForm::kAddConstant || form == HalfForm::kAddImmediate) &&
                          (word & Field(43, 1));
    Id b_bits = 0, c_bits = 0;
    auto b_swizzle = HalfInput::kPacked;
    auto c_swizzle = HalfInput::kPacked;
    const bool fma = form == HalfForm::kFmaRegister || form == HalfForm::kFmaImmediate;
    const bool add = form == HalfForm::kAddConstant || form == HalfForm::kAddImmediate;
    if (form == HalfForm::kAddConstant) {
        auto bits = ReadConstantBank(word);
        if (!bits) {
            return std::unexpected(std::move(bits.error()));
        }
        b_bits = *bits;
        b_swizzle = HalfInput::kFloat;
    } else if (form == HalfForm::kMulRegister || form == HalfForm::kFmaRegister) {
        b_bits = ReadRegister((word >> 20) & 255);
        b_swizzle = static_cast<HalfInput>((word >> 28) & 3);
    } else {
        const auto low = static_cast<std::uint32_t>((word >> 20) & 0x3ff) << 6;
        const auto high = static_cast<std::uint32_t>(((word >> 30) & 0x1ff) | ((word >> 56) & 1) << 9) << 6;
        b_bits = Constant(low | (high << 16));
    }
    if (fma) {
        c_bits = ReadRegister((word >> 39) & 255);
        c_swizzle = static_cast<HalfInput>((word >> (form == HalfForm::kFmaRegister ? 35 : 53)) & 3);
    }
    if (!a_bits || !b_bits || (fma && !c_bits)) {
        return Fail(Errc::kCorrupt, "Maxwell half arithmetic reads an undefined register");
    }
    const auto lane_result = [&](unsigned lane) {
        auto a = HalfOperand(a_bits, a_swizzle, lane);
        const auto b = HalfOperand(b_bits, b_swizzle, lane);
        if (a_negate) {
            const auto negated = NewId();
            Emit(body_, Op::kFNegate, {float_, negated, a});
            a = negated;
        }
        if (fma) {
            const auto c = HalfOperand(c_bits, c_swizzle, lane);
            return Ext(Glsl::kFma, float_, {a, b, c});
        }
        return Binary(add ? Op::kFAdd : Op::kFMul, float_, a, b);
    };
    const auto low = lane_result(0);
    if (output == 1) {
        WriteRegister(destination, Bitcast(uint_, low));
        return {};
    }
    const auto high = output == 2 ? FloatOperand(Constant(0)) : lane_result(1);
    const auto pair = NewId();
    Emit(body_, Op::kCompositeConstruct, {vec2_, pair, low, high});
    auto bits = Ext(Glsl::kPackHalf2, uint_, {pair});
    if (output == 2) {
        // The upper half of a previously unwritten register is undefined on the guest.
        if (const auto previous = ReadRegister(destination)) {
            bits = Binary(Op::kBitwiseOr, uint_, Binary(Op::kBitwiseAnd, uint_, previous, Constant(0xffff0000)), bits);
        }
    }
    WriteRegister(destination, bits);
    return {};
}

Status Translator::SpecialFunction(std::uint64_t word) {
    const auto op = (word >> 20) & 15;
    const auto bits = ReadRegister((word >> 8) & 255, op == 2);
    if (!bits) {
        return Fail(Errc::kCorrupt, "Maxwell MUFU reads an undefined register");
    }
    auto input = FloatOperand(bits);
    if (word & Field(46, 1)) {
        input = Ext(Glsl::kAbs, float_, {input});
    }
    Id value;
    switch (op) {
        case 2: value = Ext(Glsl::kExp2, float_, {input}); break;
        case 3: value = Ext(Glsl::kLog2, float_, {input}); break;
        case 4: value = Binary(Op::kFDiv, float_, FloatOperand(Constant(0x3f800000)), input); break;
        case 8: value = Ext(Glsl::kSqrt, float_, {input}); break;
        default: return Failf(Errc::kUnsupported, "unsupported Maxwell MUFU function {}", op);
    }
    WriteRegister(word & 255, Bitcast(uint_, value));
    return {};
}

Id Translator::MinMax(Id left_bits, Id right_bits, bool minimum) {
    const auto left = FloatOperand(left_bits);
    const auto right = FloatOperand(right_bits);
    const auto result = Bitcast(uint_, Ext(minimum ? Glsl::kMinNumber : Glsl::kMaxNumber, float_, {left, right}));
    if (!bool_) {
        bool_ = NewId();
        Emit(declarations_, Op::kTypeBool, {bool_});
    }
    const auto either = Binary(Op::kBitwiseOr, uint_, left_bits, right_bits);
    const auto magnitudes = Binary(Op::kShiftLeftLogical, uint_, either, Constant(1));
    const auto both_zero = Binary(Op::kIEqual, bool_, magnitudes, Constant(0));
    const auto zero = minimum ? either : Binary(Op::kBitwiseAnd, uint_, left_bits, right_bits);
    const auto selected = NewId();
    Emit(body_, Op::kSelect, {uint_, selected, both_zero, zero, result});
    return selected;
}

Status Translator::Instruction(std::uint64_t word) {
    constexpr auto dst = Field(0, 8);
    constexpr auto source = Field(20, 8);
    constexpr auto cbuf = Field(20, 19);
    constexpr auto signed_source = Field(13, 1);
    constexpr auto attribute = Field(20, 10);
    constexpr auto width = Field(47, 2);
    const auto reg = static_cast<unsigned>(word & dst);
    if (Matches(word, UINT64_C(0x010000000007f000), dst | Field(20, 32))) {  // MOV32I
        WriteRegister(reg, Constant(static_cast<std::uint32_t>(word >> 20)));
        return {};
    }
    constexpr auto ftz_mode = Field(44, 1);
    constexpr auto arithmetic_registers = kDestination | kSourceA;
    const bool ftz = (word & ftz_mode) != 0;
    const bool mul_immediate = Matches(word, UINT64_C(0x3868000000070000), arithmetic_registers | kImmediate | ftz_mode);
    const bool add_immediate = Matches(word, UINT64_C(0x3858000000070000), arithmetic_registers | kImmediate | ftz_mode);
    if (mul_immediate || add_immediate) {
        const auto bits = static_cast<std::uint32_t>(((word >> 20) & 0x7ffff) << 12 | ((word >> 56) & 1) << 31);
        return MultiplyOrAdd(word, Constant(bits), mul_immediate ? Op::kFMul : Op::kFAdd, ftz);
    }
    const bool multiply = Matches(word, UINT64_C(0x5c68000000070000), arithmetic_registers | kSourceB | ftz_mode);
    const bool add = Matches(word, UINT64_C(0x5c58000000070000), arithmetic_registers | kSourceB | ftz_mode);
    if (multiply || add) {
        return MultiplyOrAdd(word, ReadRegister((word >> 20) & 255), multiply ? Op::kFMul : Op::kFAdd, ftz);
    }
    const auto constant_arithmetic = arithmetic_registers | kCbufOperand | ftz_mode;
    const bool mul_constant = Matches(word, UINT64_C(0x4c68000000070000), constant_arithmetic);
    const bool add_constant = Matches(word, UINT64_C(0x4c58000000070000), constant_arithmetic);
    if (mul_constant || add_constant) {
        auto operand = ReadConstantBank(word);
        if (!operand) {
            return std::unexpected(std::move(operand.error()));
        }
        return MultiplyOrAdd(word, *operand, mul_constant ? Op::kFMul : Op::kFAdd, ftz);
    }
    if (Matches(word, UINT64_C(0x1e00000000070000), arithmetic_registers | Field(20, 32) | Field(53, 1))) {
        return MultiplyOrAdd(word, Constant(static_cast<std::uint32_t>(word >> 20)), Op::kFMul, (word >> 53) & 1);
    }
    constexpr auto fma_operands = arithmetic_registers | kSourceB | Field(39, 8) | Field(48, 2) | Field(53, 1);
    if (Matches(word, UINT64_C(0x5980000000070000), fma_operands)) {
        const auto a_bits = ReadRegister((word >> 8) & 255);
        const auto b_bits = ReadRegister((word >> 20) & 255);
        const auto c_bits = ReadRegister((word >> 39) & 255);
        if (!a_bits || !b_bits || !c_bits) {
            return Fail(Errc::kCorrupt, "Maxwell FFMA reads an undefined register");
        }
        const bool fma_ftz = (word >> 53) & 1;
        const auto a = FloatOperand(a_bits, fma_ftz);
        const auto b = FloatOperand(b_bits, fma_ftz, (word >> 48) & 1);
        const auto c = FloatOperand(c_bits, fma_ftz, (word >> 49) & 1);
        const auto result = Bitcast(uint_, Ext(Glsl::kFma, float_, {a, b, c}));
        WriteRegister(reg, fma_ftz ? FlushDenormals(result) : result);
        return {};
    }
    if (Matches(word, UINT64_C(0x4c60038000070000), arithmetic_registers | kCbufOperand | Field(42, 1) | ftz_mode)) {
        const auto lhs = ReadRegister((word >> 8) & 255);
        auto rhs = ReadConstantBank(word);
        if (!rhs) {
            return std::unexpected(std::move(rhs.error()));
        }
        if (!lhs) {
            return Fail(Errc::kCorrupt, "Maxwell FMNMX reads an undefined register");
        }
        const auto result = MinMax(ftz ? FlushDenormals(lhs) : lhs, ftz ? FlushDenormals(*rhs) : *rhs, !(word & Field(42, 1)));
        WriteRegister(reg, result);
        return {};
    }
    if (Matches(word, UINT64_C(0x5080000000070000), arithmetic_registers | Field(20, 4) | Field(46, 1))) {
        return SpecialFunction(word);
    }
    if (Matches(word, UINT64_C(0x5c90008000070000), kDestination | kSourceB)) {  // RRO.EX2
        // Preserve the exponent for host Exp2. Other consumers of the GPU's intermediate range encoding are unsupported.
        const auto input = ReadRegister((word >> 20) & 255);
        if (!input) {
            return Fail(Errc::kCorrupt, "Maxwell RRO reads an undefined register");
        }
        WriteRegister(reg, input);
        if (reg != kZeroRegister) {
            range_reduced_[reg] = true;
        }
        return {};
    }
    constexpr auto half_operands = arithmetic_registers | Field(47, 4);
    if (Matches(word, UINT64_C(0x7a80000000070000), half_operands | kCbufOperand | Field(43, 1))) {
        return HalfArithmetic(word, HalfForm::kAddConstant);
    }
    if (Matches(word, UINT64_C(0x7a00000000070000), half_operands | kImmediate | Field(43, 1))) {
        return HalfArithmetic(word, HalfForm::kAddImmediate);
    }
    if (Matches(word, UINT64_C(0x5d08000000070000), half_operands | kSourceB | Field(28, 2))) {
        return HalfArithmetic(word, HalfForm::kMulRegister);
    }
    if (Matches(word, UINT64_C(0x7800000000070000), half_operands | kImmediate)) {
        return HalfArithmetic(word, HalfForm::kMulImmediate);
    }
    if (Matches(word, UINT64_C(0x5d00000000070000), half_operands | kSourceB | Field(28, 2) | Field(35, 2) | Field(39, 8))) {
        return HalfArithmetic(word, HalfForm::kFmaRegister);
    }
    if (Matches(word, UINT64_C(0x7000000000070000), half_operands | kImmediate | Field(39, 8) | Field(53, 2))) {
        return HalfArithmetic(word, HalfForm::kFmaImmediate);
    }
    if (stage_ == ShaderStage::kFragment &&
        Matches(word, UINT64_C(0xe003ff800ff7ff00), kDestination | Field(28, 10))) {
        const auto offset = (word >> 28) & 1023;
        if (offset < 0x70 || offset > 0x74 || offset % 4) {
            return Failf(Errc::kUnsupported, "unsupported fragment coordinate a[0x{:x}]", offset);
        }
        WriteRegister(reg, Bitcast(uint_, FragmentCoordinate(static_cast<unsigned>((offset - 0x70) / 4))));
        return {};
    }
    const bool convert_reg = Matches(word, UINT64_C(0x5cb8000000070a00), dst | source | signed_source);
    const bool convert_cbuf = Matches(word, UINT64_C(0x4cb8000000070a00), dst | cbuf | signed_source);
    const bool move_cbuf = Matches(word, UINT64_C(0x4c98078000070000), dst | cbuf);
    if (convert_reg || convert_cbuf || move_cbuf || Matches(word, UINT64_C(0x5c98078000070000), dst | source)) {
        Id value;
        if (convert_cbuf || move_cbuf) {
            auto operand = ReadConstantBank(word);
            if (!operand) {
                return std::unexpected(std::move(operand.error()));
            }
            value = *operand;
        } else {
            value = ReadRegister((word >> 20) & 255);
        }
        if (value == 0) {
            return Fail(Errc::kCorrupt, "Maxwell read of an undefined register");
        }
        if (convert_cbuf || convert_reg) {
            const bool is_signed = (word & signed_source) != 0;
            const auto input = is_signed ? Bitcast(int_, value) : value;
            const auto converted = NewId();
            Emit(body_, is_signed ? Op::kConvertSToF : Op::kConvertUToF, {float_, converted, input});
            value = Bitcast(uint_, converted);
        }
        WriteRegister(reg, value);
        return {};
    }

    const bool load = Matches(word, UINT64_C(0xefd87f800007ff00), dst | attribute | width);
    const bool store = Matches(word, UINT64_C(0xeff07f800007ff00), dst | attribute | width);
    if (stage_ == ShaderStage::kVertex && (load || store)) {
        // ALD/AST with constant attribute offset, no per-vertex index or relative address.
        const auto address = (word >> 20) & 0x3ff;
        const auto count = 1 + ((word >> 47) & 3);
        const auto start = load ? 0x80u : 0x70u;
        const auto end = load ? 0x88u : 0x80u;
        if (address < start || address % 4 || address + count * 4 > end || reg + count - 1 > kZeroRegister) {
            return Failf(Errc::kUnsupported, "unsupported Maxwell vertex attribute range at 0x{:x}", address);
        }
        for (unsigned i = 0; i < count; ++i) {
            const auto component = static_cast<std::uint32_t>((address - start) / 4 + i);
            if (load) {
                const auto value = NewId();
                Emit(body_, Op::kCompositeExtract, {float_, value, input_value_, component});
                WriteRegister(reg + i, Bitcast(uint_, value));
            } else {
                const auto value = ReadRegister(reg + i);
                if (value == 0) {
                    return Fail(Errc::kCorrupt, "Maxwell AST reads an undefined register");
                }
                position_[component] = value;
            }
        }
        return {};
    }
    return Fail(Errc::kUnsupported, "unsupported Maxwell opcode or modifiers");
}

Result<MaxwellShader> Translator::Run(std::span<const std::byte> code) {
    bool exited = false;
    for (std::size_t offset = 0; offset + sizeof(std::uint64_t) <= code.size(); offset += sizeof(std::uint64_t)) {
        if (offset % 32 == 0) {
            continue;  // Each GM20B bundle starts with its scheduling control word.
        }
        const auto word = Read<std::uint64_t>(code, offset);
        if (word == UINT64_C(0xe30000000007000f)) {  // EXIT, unconditional
            exited = true;
            break;
        }
        if (const auto status = Instruction(word); !status) {
            return Failf(status.error().code(), "Maxwell {} +0x{:x} (0x{:016x}): {}",
                         stage_ == ShaderStage::kVertex ? "vertex" : "fragment", offset, word, status.error().message());
        }
    }
    if (!exited) {
        return Fail(Errc::kCorrupt, "Maxwell shader has no unconditional EXIT in its code range");
    }
    auto output = position_;
    if (stage_ == ShaderStage::kFragment) {
        for (std::size_t i = 0; i < output.size(); ++i) {
            output[i] = ReadRegister(static_cast<unsigned>(i));
        }
    } else {
        // Maxwell supplies (0, 0, 0, 1) for components the vertex stage leaves unwritten.
        for (std::size_t i = 0; i < output.size(); ++i) {
            if (output[i] == 0) {
                output[i] = Constant(i == 3 ? 0x3f800000 : 0);
            }
        }
    }
    for (auto& component : output) {
        if (component == 0) {
            return Fail(Errc::kCorrupt, "Maxwell shader does not define all four output components");
        }
        component = Bitcast(float_, component);
    }
    if (stage_ == ShaderStage::kVertex) {
        // NVN's default [-w, w] clip depth needs conversion to Vulkan's [0, w].
        // Specialize the depth mode per draw so changing it does not retranslate the shader.
        if (bool_ == 0) {
            bool_ = NewId();
            Emit(declarations_, Op::kTypeBool, {bool_});
        }
        const auto zero_to_one = NewId();
        Emit(declarations_, Op::kSpecConstantFalse, {bool_, zero_to_one});
        Emit(annotations_, Op::kDecorate, {zero_to_one, kSpecId, kMaxwellZeroToOneDepthSpecId});
        const auto half = Bitcast(float_, Constant(0x3f000000));
        const auto z = NewId();
        const auto w = NewId();
        const auto depth = NewId();
        const auto selected = NewId();
        Emit(body_, Op::kFMul, {float_, z, output[2], half});
        Emit(body_, Op::kFMul, {float_, w, output[3], half});
        Emit(body_, Op::kFAdd, {float_, depth, z, w});
        Emit(body_, Op::kSelect, {float_, selected, zero_to_one, output[2], depth});
        output[2] = selected;
    }
    const auto vector = NewId();
    Emit(body_, Op::kCompositeConstruct, {vec4_, vector, output[0], output[1], output[2], output[3]});
    Emit(body_, Op::kStore, {output_, vector});
    Emit(body_, Op::kReturn, {});
    Emit(body_, Op::kFunctionEnd, {});

    DeclareUniforms();
    Words spirv{0x07230203, 0x00010000, 0, next_id_, 0};
    Emit(spirv, Op::kCapability, {1});  // Shader
    if (glsl_) {
        Emit(spirv, Op::kExtInstImport, {glsl_, 0x4c534c47, 0x6474732e, 0x3035342e, 0});  // GLSL.std.450
    }
    Emit(spirv, Op::kMemoryModel, {0, 1});  // Logical, GLSL450
    constexpr std::uint32_t main_name = 0x6e69616d;
    if (stage_ == ShaderStage::kVertex) {
        Emit(spirv, Op::kEntryPoint, {0, main_, main_name, 0, input_, output_});
    } else {
        if (input_) {
            Emit(spirv, Op::kEntryPoint, {4, main_, main_name, 0, input_, output_});
        } else {
            Emit(spirv, Op::kEntryPoint, {4, main_, main_name, 0, output_});
        }
        Emit(spirv, Op::kExecutionMode, {main_, 7});  // OriginUpperLeft
    }
    spirv.insert(spirv.end(), annotations_.begin(), annotations_.end());
    spirv.insert(spirv.end(), declarations_.begin(), declarations_.end());
    spirv.insert(spirv.end(), body_.begin(), body_.end());
    return MaxwellShader{stage_, std::move(spirv), uniform_values_[0] != 0, uniform_values_[1] != 0,
                         std::move(uniform_words_)};
}

}  // namespace

Result<ShaderStage> ReadMaxwellStage(std::span<const std::byte> image) {
    if (image.size() < kMaxwellHeaderSize + 16 || (image.size() - kMaxwellHeaderSize) % 8 != 0) {
        return Fail(Errc::kCorrupt, "invalid Maxwell header or instruction span");
    }
    const auto header = Read<std::uint32_t>(image, 0);
    const auto type = header & 31;
    const auto stage = (header >> 10) & 15;
    if (type == 1 && stage == 1) {
        return ShaderStage::kVertex;
    }
    if (type == 2 && stage == 5) {
        return ShaderStage::kFragment;
    }
    return Failf(Errc::kUnsupported, "unsupported Maxwell header type {} for stage {}", type, stage);
}

Result<MaxwellShader> TranslateMaxwell(std::span<const std::byte> image, std::span<const std::byte> constants) {
    auto stage = ReadMaxwellStage(image);
    if (!stage) {
        return std::unexpected(std::move(stage.error()));
    }
    if (*stage == ShaderStage::kFragment &&
        (Read<std::uint32_t>(image, 0x48) != 0xf || Read<std::uint32_t>(image, 0x4c) != 0)) {
        return Fail(Errc::kUnsupported, "expected a single RGBA Maxwell fragment output");
    }
    return Translator(*stage, constants).Run(image.subspan(kMaxwellHeaderSize));
}

}  // namespace biwa::graphics
