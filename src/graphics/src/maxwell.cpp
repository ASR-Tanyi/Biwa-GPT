// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/maxwell.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string_view>

#include "maxwell_flow.h"

namespace biwa::graphics {
namespace {

using namespace maxwell;

// SPIR-V 1.0 core grammar, Khronos registry. The entry point interface lists
// only Input and Output variables in this version.
enum class Op : std::uint16_t {
    kExtInstImport = 11, kExtInst = 12, kMemoryModel = 14, kEntryPoint = 15, kExecutionMode = 16, kCapability = 17,
    kTypeVoid = 19, kTypeBool = 20, kTypeInt = 21, kTypeFloat = 22, kTypeVector = 23,
    kTypeArray = 28, kTypeStruct = 30, kTypePointer = 32, kTypeFunction = 33,
    kConstant = 43, kConstantComposite = 44, kSpecConstantFalse = 49,
    kFunction = 54, kFunctionEnd = 56, kVariable = 59, kLoad = 61, kStore = 62,
    kAccessChain = 65, kDecorate = 71, kMemberDecorate = 72,
    kCompositeConstruct = 80, kCompositeExtract = 81,
    kConvertFToS = 110, kConvertSToF = 111, kConvertUToF = 112, kBitcast = 124, kFNegate = 127,
    kIAdd = 128, kFAdd = 129, kFSub = 131, kFMul = 133, kFDiv = 136, kIsNan = 156,
    kSelect = 169, kIEqual = 170, kINotEqual = 171, kULessThan = 176,
    kFOrdLessThan = 184, kFOrdGreaterThanEqual = 190, kShiftRightLogical = 194,
    kShiftLeftLogical = 196, kBitwiseOr = 197, kBitwiseAnd = 199, kBitFieldUExtract = 203,
    kLoopMerge = 246, kSelectionMerge = 247, kLabel = 248, kBranch = 249, kBranchConditional = 250,
    kSwitch = 251, kReturn = 253,
};

enum class Glsl : std::uint32_t {
    kAbs = 4, kExp2 = 29, kLog2 = 30, kSqrt = 31, kUMin = 38, kFma = 50,
    kPackHalf2 = 58, kUnpackHalf2 = 62, kMinNumber = 79, kMaxNumber = 80,
};

using Id = std::uint32_t;
using Words = std::vector<std::uint32_t>;
constexpr std::uint32_t kInput = 1;
constexpr std::uint32_t kUniform = 2;
constexpr std::uint32_t kOutput = 3;
constexpr std::uint32_t kFunction = 7;
constexpr std::uint32_t kSpecId = 1;
constexpr std::uint32_t kBlock = 2;
constexpr std::uint32_t kArrayStride = 6;
constexpr std::uint32_t kBuiltIn = 11;
constexpr std::uint32_t kLocation = 30;
constexpr std::uint32_t kComponent = 31;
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
constexpr unsigned kFirstApplicationBank = 3;

struct TextureOpcode {
    std::uint64_t mask;
    std::uint64_t encoding;
    std::string_view name;
};

constexpr TextureOpcode kTextureOpcodes[]{
    {0xfc38000000000000, 0xc038000000000000, "TEX"},
    {0xfff8000000000000, 0xdeb8000000000000, "TEX.B"},
    {0xf600000000000000, 0xd000000000000000, "TEXS"},
    {0xff38000000000000, 0xdc38000000000000, "TLD"},
    {0xff38000000000000, 0xdd38000000000000, "TLD.B"},
    {0xf600000000000000, 0xd200000000000000, "TLDS"},
    {0xfc38000000000000, 0xc838000000000000, "TLD4"},
    {0xfff8000000000000, 0xdef8000000000000, "TLD4.B"},
    {0xff40000000000000, 0xdf00000000000000, "TLD4S"},
    {0xfff8000000000000, 0xdf48000000000000, "TXQ"},
    {0xfff8000000000000, 0xdf50000000000000, "TXQ.B"},
};

enum class HalfForm { kAddConstant, kAddImmediate, kMulRegister, kMulImmediate, kFmaRegister, kFmaImmediate };
enum class HalfInput : unsigned { kPacked, kFloat, kLow, kHigh };

class Translator {
   public:
    Translator(ShaderStage stage, std::span<const std::byte> constants);
    Result<MaxwellShader> Run(std::span<const std::byte> code);

   private:
    Status LowerInstruction(std::uint64_t word);
    Status LowerAt(Pc pc, std::uint64_t word);
    Status LowerBlock(const Graph& graph, Pc pc, Id dispatch_pc);
    Status LowerFlow(const Graph& graph);
    Id NewId() { return next_id_++; }
    Id Constant(std::uint32_t bits);
    Result<Id> ReadConstantBank(std::uint64_t word);
    Result<Id> ReadIndexedConstant(unsigned bank, Id offset);
    Id UniformWord(unsigned member);
    void DeclareUniforms();
    Id Varying(unsigned component);
    Id FragmentCoordinate(unsigned component);
    Id BoolType();
    Id Load(Id type, Id pointer);
    Id Select(Id type, Id condition, Id pass, Id fail);
    Id PredicateValue(unsigned predicate);
    void WritePredicate(unsigned predicate, Id condition);
    Id FunctionWordPointer();
    Id FunctionWord(Id initial);
    Id BeginIf(Id condition);
    void EndIf(Id merge);
    Id Binary(Op op, Id type, Id left, Id right);
    Id Ext(Glsl op, Id type, std::initializer_list<Id> args);
    Id FloatOperand(Id bits, bool ftz = false, bool negate = false, bool absolute = false);
    Id Saturate(Id value);
    Status HalfArithmetic(std::uint64_t word, HalfForm form);
    Id HalfOperand(Id bits, HalfInput swizzle, unsigned lane);
    Status MultiplyOrAdd(std::uint64_t word, Id rhs, Op op, bool ftz);
    Status SpecialFunction(std::uint64_t word);
    Id MinMax(Id left_bits, Id right_bits, bool minimum);
    Id RegisterVariable(unsigned reg);
    Id ReadRegister(unsigned reg, bool allow_reduced = false);
    void WriteRegister(unsigned reg, Id id);
    Id Bitcast(Id type, Id value);
    Id FlushDenormals(Id bits);

    const ShaderStage stage_;
    const std::span<const std::byte> bank_one_;
    Id next_id_ = 1;
    Words annotations_, declarations_, variables_, entry_, body_;
    Id main_, void_, uint_, int_, float_, vec2_, vec4_, fn_;
    Id input_ = 0;
    Id input_value_ = 0;
    Id output_ = 0;
    Id glsl_ = 0;
    Id driver_buffer_ = 0;
    Id driver_word_ptr_ = 0;
    Id function_word_ptr_ = 0;
    Id embedded_constants_ = 0;
    Id indexed_buffer_ = 0;
    Id indexed_word_ptr_ = 0;
    std::optional<unsigned> indexed_slot_;
    std::vector<Id> uniform_values_{0, 0};
    std::vector<MaxwellUniformWord> uniform_words_;
    std::array<bool, kZeroRegister> range_reduced_{};
    Id bool_ = 0;
    std::map<std::uint32_t, Id> constants_;
    std::array<Id, kZeroRegister> registers_{};
    std::array<Id, 4> position_{};
    std::array<Id, 7> predicate_registers_{};
    std::array<Id, kMaxwellVaryingComponents> varying_ids_{};
    std::bitset<kMaxwellVaryingComponents> varyings_;
    bool mutable_registers_ = false;
};

Translator::Translator(ShaderStage stage, std::span<const std::byte> constants)
    : stage_(stage), bank_one_(constants.first(std::min<std::size_t>(constants.size(), kMaxwellUniformBytes))),
      main_(NewId()), void_(NewId()), uint_(NewId()), int_(NewId()),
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
    if (stage_ == ShaderStage::kVertex) {
        const auto input_ptr = NewId();
        input_ = NewId();
        input_value_ = NewId();
        Emit(declarations_, Op::kTypePointer, {input_ptr, kInput, vec2_});
        Emit(declarations_, Op::kVariable, {input_ptr, input_, kInput});
        Emit(annotations_, Op::kDecorate, {input_, kLocation, 0});
        Emit(annotations_, Op::kDecorate, {output_, kBuiltIn, 0});  // Position
        Emit(entry_, Op::kLoad, {vec2_, input_value_, input_});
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

Id Translator::BoolType() {
    if (!bool_) {
        bool_ = NewId();
        Emit(declarations_, Op::kTypeBool, {bool_});
    }
    return bool_;
}

Id Translator::Load(Id type, Id pointer) {
    const auto value = NewId();
    Emit(body_, Op::kLoad, {type, value, pointer});
    return value;
}

Id Translator::Select(Id type, Id condition, Id pass, Id fail) {
    const auto value = NewId();
    Emit(body_, Op::kSelect, {type, value, condition, pass, fail});
    return value;
}

Id Translator::FunctionWordPointer() {
    if (!function_word_ptr_) {
        function_word_ptr_ = NewId();
        Emit(declarations_, Op::kTypePointer, {function_word_ptr_, kFunction, uint_});
    }
    return function_word_ptr_;
}

Id Translator::FunctionWord(Id initial) {
    const auto pointer = NewId();
    Emit(variables_, Op::kVariable, {FunctionWordPointer(), pointer, kFunction, initial});
    return pointer;
}

Id Translator::RegisterVariable(unsigned reg) {
    auto& variable = registers_[reg];
    if (!variable) {
        // Maxwell leaves registers undefined before their first write.
        variable = FunctionWord(Constant(0));
    }
    return variable;
}

Id Translator::ReadRegister(unsigned reg, bool allow_reduced) {
    if (reg == kZeroRegister) {
        return Constant(0);
    }
    if (mutable_registers_) {
        return Load(uint_, RegisterVariable(reg));
    }
    return !allow_reduced && range_reduced_[reg] ? 0 : registers_[reg];
}

void Translator::WriteRegister(unsigned reg, Id value) {
    if (reg != kZeroRegister) {
        if (mutable_registers_) {
            Emit(body_, Op::kStore, {RegisterVariable(reg), value});
        } else {
            registers_[reg] = value;
            range_reduced_[reg] = false;
        }
    }
}

Id Translator::PredicateValue(unsigned predicate) {
    auto& variable = predicate_registers_[predicate & 7];
    if (!variable) {
        variable = FunctionWord(Constant(0));
    }
    return Binary(predicate & 8 ? Op::kIEqual : Op::kINotEqual, BoolType(), Load(uint_, variable), Constant(0));
}

void Translator::WritePredicate(unsigned predicate, Id condition) {
    if (predicate != kAlways) {
        auto& variable = predicate_registers_[predicate];
        if (!variable) {
            variable = FunctionWord(Constant(0));
        }
        Emit(body_, Op::kStore, {variable, Select(uint_, condition, Constant(1), Constant(0))});
    }
}

Id Translator::BeginIf(Id condition) {
    const auto taken = NewId();
    const auto merge = NewId();
    Emit(body_, Op::kSelectionMerge, {merge, 0});
    Emit(body_, Op::kBranchConditional, {condition, taken, merge});
    Emit(body_, Op::kLabel, {taken});
    return merge;
}

void Translator::EndIf(Id merge) {
    Emit(body_, Op::kBranch, {merge});
    Emit(body_, Op::kLabel, {merge});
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
        Emit(entry_, Op::kAccessChain, {driver_word_ptr_, word, driver_buffer_, Constant(member)});
        Emit(entry_, Op::kLoad, {uint_, value, word});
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
    if (bank >= kFirstApplicationBank && bank < kFirstApplicationBank + kMaxwellUniformSlots) {
        const MaxwellUniformWord location{bank - kFirstApplicationBank, offset};
        const auto existing = std::ranges::find(uniform_words_, location);
        const auto member = 2 + static_cast<unsigned>(existing - uniform_words_.begin());
        if (existing == uniform_words_.end()) {
            if (uniform_values_.size() == kMaxwellUniformBytes / 4) {
                return Fail(Errc::kUnsupported, "reflected Maxwell constants exceed the compact uniform block");
            }
            uniform_words_.push_back(location);
            uniform_values_.push_back(0);
        }
        return UniformWord(member);
    }
    return Failf(Errc::kUnsupported, "unsupported Maxwell constant c[{}][0x{:x}]", bank, offset);
}

Result<Id> Translator::ReadIndexedConstant(unsigned bank, Id offset) {
    if (bank == 1 && !bank_one_.empty()) {
        const auto length = static_cast<unsigned>(bank_one_.size() / 4);
        if (length == 0) {
            return Constant(0);
        }
        if (!embedded_constants_) {
            const auto type = NewId();
            Emit(declarations_, Op::kTypeArray, {type, uint_, Constant(length)});
            Words elements{type, NewId()};
            const auto initializer = elements.back();
            for (unsigned i = 0; i < length; ++i) {
                elements.push_back(Constant(Read<std::uint32_t>(bank_one_, i * 4)));
            }
            Emit(declarations_, Op::kConstantComposite, elements);
            const auto pointer = NewId();
            embedded_constants_ = NewId();
            Emit(declarations_, Op::kTypePointer, {pointer, kFunction, type});
            Emit(variables_, Op::kVariable, {pointer, embedded_constants_, kFunction, initializer});
        }
        const auto valid = Binary(Op::kULessThan, BoolType(), offset, Constant(length * 4));
        const auto safe = Select(uint_, valid, offset, Constant(0));
        const auto pointer = NewId();
        Emit(body_, Op::kAccessChain, {FunctionWordPointer(), pointer, embedded_constants_,
                                     Binary(Op::kShiftRightLogical, uint_, safe, Constant(2))});
        return Select(uint_, valid, Load(uint_, pointer), Constant(0));
    }
    if (bank < kFirstApplicationBank || bank >= kFirstApplicationBank + kMaxwellUniformSlots) {
        return Failf(Errc::kUnsupported, "unsupported indexed Maxwell constant bank {}", bank);
    }
    const auto slot = bank - kFirstApplicationBank;
    if (indexed_slot_ && *indexed_slot_ != slot) {
        return Failf(Errc::kUnsupported, "indexed Maxwell application uniform bank c[{}] conflicts with c[{}]",
                     bank, kFirstApplicationBank + *indexed_slot_);
    }
    if (!indexed_slot_) {
        indexed_slot_ = slot;
        const auto uvec4 = NewId();
        const auto vectors = NewId();
        const auto block = NewId();
        const auto block_ptr = NewId();
        indexed_word_ptr_ = NewId();
        indexed_buffer_ = NewId();
        Emit(declarations_, Op::kTypeVector, {uvec4, uint_, 4});
        Emit(declarations_, Op::kTypeArray, {vectors, uvec4, Constant(kMaxwellUniformBytes / 16)});
        Emit(declarations_, Op::kTypeStruct, {block, vectors});
        Emit(declarations_, Op::kTypePointer, {block_ptr, kUniform, block});
        Emit(declarations_, Op::kTypePointer, {indexed_word_ptr_, kUniform, uint_});
        Emit(declarations_, Op::kVariable, {block_ptr, indexed_buffer_, kUniform});
        Emit(annotations_, Op::kDecorate, {vectors, kArrayStride, 16});
        Emit(annotations_, Op::kDecorate, {block, kBlock});
        Emit(annotations_, Op::kMemberDecorate, {block, 0, kOffset, 0});
        Emit(annotations_, Op::kDecorate, {indexed_buffer_, kDescriptorSet, 0});
        Emit(annotations_, Op::kDecorate, {indexed_buffer_, kBinding, 2 + static_cast<std::uint32_t>(stage_)});
    }
    const auto valid = Binary(Op::kULessThan, BoolType(), offset, Constant(kMaxwellUniformBytes));
    const auto safe = Select(uint_, valid, offset, Constant(0));
    const auto vector = Binary(Op::kShiftRightLogical, uint_, safe, Constant(4));
    const auto lane = Binary(Op::kBitwiseAnd, uint_, Binary(Op::kShiftRightLogical, uint_, safe, Constant(2)),
                             Constant(3));
    const auto pointer = NewId();
    Emit(body_, Op::kAccessChain, {indexed_word_ptr_, pointer, indexed_buffer_, Constant(0), vector, lane});
    return Select(uint_, valid, Load(uint_, pointer), Constant(0));
}

Id Translator::Varying(unsigned component) {
    auto& variable = varying_ids_[component];
    if (!variable) {
        varyings_.set(component);
        const auto pointer = NewId();
        variable = NewId();
        const auto storage = stage_ == ShaderStage::kVertex ? kOutput : kInput;
        Emit(declarations_, Op::kTypePointer, {pointer, storage, float_});
        Emit(declarations_, Op::kVariable, {pointer, variable, storage});
        Emit(annotations_, Op::kDecorate, {variable, kLocation, component / 4});
        Emit(annotations_, Op::kDecorate, {variable, kComponent, component % 4});
    }
    return variable;
}

Id Translator::FragmentCoordinate(unsigned component) {
    if (input_ == 0) {
        const auto pointer = NewId();
        input_ = NewId();
        input_value_ = NewId();
        Emit(declarations_, Op::kTypePointer, {pointer, kInput, vec4_});
        Emit(declarations_, Op::kVariable, {pointer, input_, kInput});
        Emit(annotations_, Op::kDecorate, {input_, kBuiltIn, 15});  // FragCoord
        Emit(entry_, Op::kLoad, {vec4_, input_value_, input_});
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

Id Translator::FloatOperand(Id bits, bool ftz, bool negate, bool absolute) {
    auto value = Bitcast(float_, ftz ? FlushDenormals(bits) : bits);
    if (absolute) {
        value = Ext(Glsl::kAbs, float_, {value});
    }
    if (!negate) {
        return value;
    }
    const auto negated = NewId();
    Emit(body_, Op::kFNegate, {float_, negated, value});
    return negated;
}

Id Translator::Saturate(Id value) {
    const auto zero = FloatOperand(Constant(0));
    const auto one = FloatOperand(Constant(0x3f800000));
    return Ext(Glsl::kMinNumber, float_, {Ext(Glsl::kMaxNumber, float_, {value, zero}), one});
}

Status Translator::MultiplyOrAdd(std::uint64_t word, Id rhs, Op op, bool ftz) {
    const auto lhs = ReadRegister((word >> 8) & 255);
    if (!lhs || !rhs) {
        return Fail(Errc::kCorrupt, "Maxwell FP arithmetic reads an undefined register");
    }
    const bool add = op == Op::kFAdd;
    const auto a = FloatOperand(lhs, ftz, add && (word & Field(48, 1)), add && (word & Field(46, 1)));
    const auto b = FloatOperand(rhs, ftz, word & Field(add ? 45 : 48, 1), add && (word & Field(49, 1)));
    auto result = Binary(op, float_, a, b);
    if (word & Field(50, 1)) {
        result = Saturate(result);
    }
    result = Bitcast(uint_, result);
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

Status Translator::LowerInstruction(std::uint64_t word) {
    constexpr auto dst = Field(0, 8);
    constexpr auto source = Field(20, 8);
    constexpr auto cbuf = Field(20, 19);
    constexpr auto signed_source = Field(13, 1);
    constexpr auto attribute = Field(20, 10);
    constexpr auto width = Field(47, 2);
    const auto reg = static_cast<unsigned>(word & dst);
    const auto src = SourceA(word);
    constexpr auto immediate_integer = kCbufOperand | Field(56, 1);
    const auto imm = static_cast<std::uint32_t>((word >> 20) & 0x7ffff) |
                     ((word & Field(56, 1)) ? 0xfff80000u : 0);
    if (Matches(word, UINT64_C(0x50b0000000070f00), Field(20, 16))) {  // NOP
        return {};
    }
    if (Matches(word, UINT64_C(0x010000000007f000), dst | Field(20, 32))) {  // MOV32I
        WriteRegister(reg, Constant(static_cast<std::uint32_t>(word >> 20)));
        return {};
    }
    constexpr auto ftz_mode = Field(44, 1);
    constexpr auto arithmetic_registers = kDestination | kSourceA;
    constexpr auto add_modes = ftz_mode | Field(45, 2) | Field(48, 3);
    constexpr auto mul_modes = ftz_mode | Field(48, 1) | Field(50, 1);
    const bool ftz = (word & ftz_mode) != 0;
    const bool mul_immediate = Matches(word, UINT64_C(0x3868000000070000), arithmetic_registers | kImmediate | mul_modes);
    const bool add_immediate = Matches(word, UINT64_C(0x3858000000070000), arithmetic_registers | kImmediate | add_modes);
    if (mul_immediate || add_immediate) {
        const auto bits = static_cast<std::uint32_t>(((word >> 20) & 0x7ffff) << 12 | ((word >> 56) & 1) << 31);
        return MultiplyOrAdd(word, Constant(bits), mul_immediate ? Op::kFMul : Op::kFAdd, ftz);
    }
    const bool multiply = Matches(word, UINT64_C(0x5c68000000070000), arithmetic_registers | kSourceB | mul_modes);
    const bool add = Matches(word, UINT64_C(0x5c58000000070000), arithmetic_registers | kSourceB | add_modes);
    if (multiply || add) {
        return MultiplyOrAdd(word, ReadRegister((word >> 20) & 255), multiply ? Op::kFMul : Op::kFAdd, ftz);
    }
    const auto constant_arithmetic = arithmetic_registers | kCbufOperand;
    const bool mul_constant = Matches(word, UINT64_C(0x4c68000000070000), constant_arithmetic | mul_modes);
    const bool add_constant = Matches(word, UINT64_C(0x4c58000000070000), constant_arithmetic | add_modes);
    if (mul_constant || add_constant) {
        auto operand = ReadConstantBank(word);
        if (!operand) {
            return std::unexpected(std::move(operand.error()));
        }
        return MultiplyOrAdd(word, *operand, mul_constant ? Op::kFMul : Op::kFAdd, ftz);
    }
    if (Matches(word, UINT64_C(0x1e00000000070000), arithmetic_registers | Field(20, 32) | Field(53, 1))) {
        const auto immediate = Constant(static_cast<std::uint32_t>(word >> 20));
        return MultiplyOrAdd(word & ~Field(20, 32), immediate, Op::kFMul, (word >> 53) & 1);
    }
    constexpr auto fma_operands = arithmetic_registers | Field(39, 8) | Field(48, 3) | Field(53, 1);
    const bool fma_reg = Matches(word, UINT64_C(0x5980000000070000), fma_operands | kSourceB);
    const bool fma_const_b = Matches(word, UINT64_C(0x4980000000070000), fma_operands | kCbufOperand);
    const bool fma_const_c = Matches(word, UINT64_C(0x5180000000070000), fma_operands | kCbufOperand);
    if (fma_reg || fma_const_b || fma_const_c) {
        const auto a_bits = ReadRegister(src);
        const auto last = ReadRegister((word >> 39) & 255);
        auto middle = fma_reg ? Result<Id>{ReadRegister((word >> 20) & 255)} : ReadConstantBank(word);
        if (!middle) {
            return std::unexpected(std::move(middle.error()));
        }
        const auto b_bits = fma_const_c ? last : *middle;
        const auto c_bits = fma_const_c ? *middle : last;
        if (!a_bits || !b_bits || !c_bits) {
            return Fail(Errc::kCorrupt, "Maxwell FFMA reads an undefined register");
        }
        const bool fma_ftz = (word >> 53) & 1;
        const auto a = FloatOperand(a_bits, fma_ftz);
        const auto b = FloatOperand(b_bits, fma_ftz, (word >> 48) & 1);
        const auto c = FloatOperand(c_bits, fma_ftz, (word >> 49) & 1);
        auto result = Ext(Glsl::kFma, float_, {a, b, c});
        result = Bitcast(uint_, word & Field(50, 1) ? Saturate(result) : result);
        WriteRegister(reg, fma_ftz ? FlushDenormals(result) : result);
        return {};
    }
    const bool and_constant =
        Matches(word, UINT64_C(0x4c40300000070000), constant_arithmetic | Field(48, 3));
    const bool and_immediate =
        Matches(word, UINT64_C(0x3840300000070000), arithmetic_registers | immediate_integer | Field(48, 3));
    if (and_constant || and_immediate) {  // LOP.AND.NZ
        auto rhs = and_constant ? ReadConstantBank(word) : Result<Id>{Constant(imm)};
        if (!rhs) {
            return std::unexpected(std::move(rhs.error()));
        }
        const auto lhs = ReadRegister(src);
        if (!lhs) {
            return Fail(Errc::kCorrupt, "Maxwell LOP reads an undefined register");
        }
        const auto value = Binary(Op::kBitwiseAnd, uint_, lhs, *rhs);
        WriteRegister(reg, value);
        WritePredicate((word >> 48) & 7, Binary(Op::kINotEqual, BoolType(), value, Constant(0)));
        return {};
    }
    const bool isetp_reg = Matches(word, UINT64_C(0x5b64038000070007), kSourceA | kSourceB | Field(3, 3) | Field(48, 1));
    const bool isetp_imm =
        Matches(word, UINT64_C(0x3664038000070007), kSourceA | immediate_integer | Field(3, 3) | Field(48, 1));
    if (isetp_reg || isetp_imm) {  // ISETP.EQ.AND, second destination and input predicate PT
        const auto lhs = ReadRegister(src);
        const auto rhs = isetp_reg ? ReadRegister((word >> 20) & 255) : Constant(imm);
        if (!lhs || !rhs) {
            return Fail(Errc::kCorrupt, "Maxwell ISETP reads an undefined register");
        }
        WritePredicate((word >> 3) & 7, Binary(Op::kIEqual, BoolType(), lhs, rhs));
        return {};
    }
    if (IsUnsignedImmediateMin(word) || IsImmediateShiftLeft(word) ||
        Matches(word, UINT64_C(0x3800000000070000), arithmetic_registers | kCbufOperand) ||
        Matches(word, UINT64_C(0x1c00000000070000), arithmetic_registers | Field(20, 32)) ||
        Matches(word, UINT64_C(0x5c18000000070000), arithmetic_registers | kSourceB | Field(39, 5))) {
        const auto lhs = ReadRegister(src);
        if (!lhs) {
            return Fail(Errc::kCorrupt, "Maxwell integer instruction reads an undefined register");
        }
        Id result;
        if (IsUnsignedImmediateMin(word)) {
            result = Ext(Glsl::kUMin, uint_, {lhs, Constant(imm)});
        } else if (IsImmediateShiftLeft(word)) {
            result = imm < 32 ? Binary(Op::kShiftLeftLogical, uint_, lhs, Constant(imm)) : Constant(0);
        } else if ((word >> 56) == 0x38) {  // BFE.U32
            const auto offset = imm & 255;
            const auto count = std::min((imm >> 8) & 255, offset < 32 ? 32 - offset : 0);
            result = Constant(0);
            if (count != 0) {
                result = NewId();
                Emit(body_, Op::kBitFieldUExtract, {uint_, result, lhs, Constant(offset), Constant(count)});
            }
        } else if ((word >> 56) == 0x5c) {  // ISCADD
            const auto rhs = ReadRegister((word >> 20) & 255);
            if (!rhs) {
                return Fail(Errc::kCorrupt, "Maxwell ISCADD reads an undefined register");
            }
            result = Binary(Op::kIAdd, uint_, Binary(Op::kShiftLeftLogical, uint_, lhs, Constant((word >> 39) & 31)), rhs);
        } else {
            result = Binary(Op::kIAdd, uint_, lhs, Constant(static_cast<std::uint32_t>(word >> 20)));
        }
        WriteRegister(reg, result);
        return {};
    }
    if (Matches(word, UINT64_C(0x5cb0018000071a00), dst | kSourceB | ftz_mode)) {  // F2I.S32.F32.TRUNC
        const auto bits = ReadRegister((word >> 20) & 255);
        if (!bits) {
            return Fail(Errc::kCorrupt, "Maxwell F2I reads an undefined register");
        }
        const auto input = FloatOperand(bits, ftz);
        const auto low = Binary(Op::kFOrdLessThan, BoolType(), input, FloatOperand(Constant(0xcf000000)));
        const auto high = Binary(Op::kFOrdGreaterThanEqual, BoolType(), input, FloatOperand(Constant(0x4f000000)));
        const auto nan = NewId();
        Emit(body_, Op::kIsNan, {BoolType(), nan, input});
        auto safe = Select(float_, nan, FloatOperand(Constant(0)), input);
        safe = Select(float_, low, FloatOperand(Constant(0xcf000000)), safe);
        safe = Select(float_, high, FloatOperand(Constant(0x4effffff)), safe);
        const auto converted = NewId();
        Emit(body_, Op::kConvertFToS, {int_, converted, safe});
        WriteRegister(reg, Select(uint_, high, Constant(INT32_MAX), Bitcast(uint_, converted)));
        return {};
    }
    if (const auto load = DecodeConstantLoad(word)) {
        const auto base = ReadRegister(src);
        if (!base || (load->words == 2 && reg % 2)) {
            return Fail(Errc::kCorrupt, "invalid Maxwell LDC register range");
        }
        const auto address = Binary(Op::kIAdd, uint_, base, Constant(static_cast<std::uint32_t>(load->offset)));
        for (unsigned i = 0; i < load->words; ++i) {
            const auto offset = i == 0 ? address : Binary(Op::kIAdd, uint_, address, Constant(i * 4));
            auto value = ReadIndexedConstant(load->bank, offset);
            if (!value) {
                return std::unexpected(std::move(value.error()));
            }
            WriteRegister(reg + i, *value);
        }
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
    if (!mutable_registers_ && Matches(word, UINT64_C(0x5c90008000070000), kDestination | kSourceB)) {  // RRO.EX2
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
        if (offset < 0x70 || offset > 0x7c || offset % 4) {
            return Failf(Errc::kUnsupported, "unsupported fragment coordinate a[0x{:x}]", offset);
        }
        WriteRegister(reg, Bitcast(uint_, FragmentCoordinate(static_cast<unsigned>((offset - 0x70) / 4))));
        return {};
    }
    if (stage_ == ShaderStage::kFragment &&
        Matches(word, UINT64_C(0xe043ff800007ff00), dst | kSourceB | Field(28, 10))) {
        const auto offset = static_cast<unsigned>((word >> 28) & 1023);
        const auto scale = ReadRegister((word >> 20) & 255);
        if (offset < 0x80 || offset % 4 || offset >= 0x80 + 4 * kMaxwellVaryingComponents || !scale) {
            return Failf(Errc::kUnsupported, "unsupported Maxwell perspective interpolation at a[0x{:x}]", offset);
        }
        // Vulkan smooth input has already been divided by the interpolated reciprocal W.
        // Recover the numerator before applying the explicit Maxwell correction operand.
        const auto varying = Load(float_, Varying((offset - 0x80) / 4));
        const auto numerator = Binary(Op::kFMul, float_, varying, FragmentCoordinate(3));
        WriteRegister(reg, Bitcast(uint_, Binary(Op::kFMul, float_, numerator, FloatOperand(scale))));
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
        const auto end = load ? 0x88u : 0x80u + 4 * kMaxwellVaryingComponents;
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
                if (component >= 4) {
                    Emit(body_, Op::kStore, {Varying(component - 4), Bitcast(float_, value)});
                } else if (mutable_registers_) {
                    auto& position = position_[component];
                    if (!position) {
                        position = FunctionWord(Constant(component == 3 ? 0x3f800000 : 0));
                    }
                    Emit(body_, Op::kStore, {position, value});
                } else {
                    position_[component] = value;
                }
            }
        }
        return {};
    }
    for (const auto& opcode : kTextureOpcodes) {
        if ((word & opcode.mask) == opcode.encoding) {
            return Failf(Errc::kUnsupported, "Maxwell texture instruction {} is not implemented", opcode.name);
        }
    }
    return Fail(Errc::kUnsupported, "unsupported Maxwell opcode or modifiers");
}

Status Translator::LowerAt(Pc pc, std::uint64_t word) {
    const auto pred = Predicate(word);
    if (pred == kNever) {
        return {};
    }
    const auto merge = pred != kAlways ? BeginIf(PredicateValue(pred)) : 0;
    if (const auto status = LowerInstruction((word & ~kPredicate) | (kAlways << 16)); !status) {
        return Failf(status.error().code(), "Maxwell {} +0x{:x} (0x{:016x}): {}",
                     stage_ == ShaderStage::kVertex ? "vertex" : "fragment", pc, word, status.error().message());
    }
    if (merge) {
        EndIf(merge);
    }
    return {};
}

Status Translator::LowerBlock(const Graph& graph, Pc pc, Id dispatch_pc) {
    for (;;) {
        const auto& node = graph.instructions.at(pc);
        if (node.flow == Flow::kInstruction || node.flow == Flow::kSsy) {
            if (node.flow == Flow::kInstruction) {
                BIWA_RETURN_IF_ERROR(LowerAt(pc, node.word));
            }
            pc = node.next;
            if (!graph.leaders.contains(pc)) {
                continue;
            }
            Emit(body_, Op::kStore, {dispatch_pc, Constant(pc)});
            return {};
        }
        const auto pred = Predicate(node.word);
        Id target = Constant(node.taken);
        if (node.flow == Flow::kIndirect) {
            const auto displacement = ReadRegister(SourceA(node.word));
            const auto raw = Binary(Op::kIAdd, uint_, target, displacement);
            const auto bundle_slot = Binary(Op::kBitwiseAnd, uint_, raw, Constant(31));
            const auto at_schedule = Binary(Op::kIEqual, BoolType(), bundle_slot, Constant(0));
            target = Select(uint_, at_schedule, Binary(Op::kIAdd, uint_, raw, Constant(8)), raw);
        }
        if (pred != kAlways) {
            target = Select(uint_, PredicateValue(pred), target, Constant(node.next));
        }
        Emit(body_, Op::kStore, {dispatch_pc, target});
        return {};
    }
}

Status Translator::LowerFlow(const Graph& graph) {
    mutable_registers_ = graph.dispatch || graph.leaders.size() > 1 ||
        std::ranges::any_of(graph.instructions, [](const auto& entry) {
            const auto pred = Predicate(entry.second.word);
            return pred != kAlways && pred != kNever;
        });
    if (!graph.dispatch && graph.leaders.size() == 1) {
        for (const auto& [pc, node] : graph.instructions) {
            if (node.flow == Flow::kInstruction) {
                BIWA_RETURN_IF_ERROR(LowerAt(pc, node.word));
            }
        }
        return {};
    }

    const auto dispatch_pc = FunctionWord(Constant(kEntry));
    if (!graph.dispatch) {
        for (auto pc : graph.leaders) {
            const auto merge = BeginIf(Binary(Op::kIEqual, BoolType(), Load(uint_, dispatch_pc), Constant(pc)));
            BIWA_RETURN_IF_ERROR(LowerBlock(graph, pc, dispatch_pc));
            EndIf(merge);
        }
        return {};
    }

    const auto header = NewId();
    const auto select = NewId();
    const auto merge = NewId();
    const auto next_iteration = NewId();
    const auto invalid = NewId();
    Emit(body_, Op::kBranch, {header});
    Emit(body_, Op::kLabel, {header});
    const auto state = Load(uint_, dispatch_pc);
    const auto running = Binary(Op::kINotEqual, BoolType(), state, Constant(kExit));
    Emit(body_, Op::kLoopMerge, {merge, next_iteration, 0});
    Emit(body_, Op::kBranchConditional, {running, select, merge});
    Emit(body_, Op::kLabel, {select});
    Words cases{state, invalid};
    for (auto pc : graph.leaders) {
        cases.push_back(pc);
        cases.push_back(NewId());
    }
    const auto switch_merge = NewId();
    Emit(body_, Op::kSelectionMerge, {switch_merge, 0});
    Emit(body_, Op::kSwitch, cases);
    Emit(body_, Op::kLabel, {invalid});
    // Analysis proves all selected targets are cases. Terminate if an invalid state reaches the switch.
    Emit(body_, Op::kStore, {dispatch_pc, Constant(kExit)});
    Emit(body_, Op::kBranch, {switch_merge});
    for (std::size_t i = 2; i < cases.size(); i += 2) {
        Emit(body_, Op::kLabel, {cases[i + 1]});
        BIWA_RETURN_IF_ERROR(LowerBlock(graph, cases[i], dispatch_pc));
        Emit(body_, Op::kBranch, {switch_merge});
    }
    Emit(body_, Op::kLabel, {switch_merge});
    Emit(body_, Op::kBranch, {next_iteration});
    Emit(body_, Op::kLabel, {next_iteration});
    Emit(body_, Op::kBranch, {header});
    Emit(body_, Op::kLabel, {merge});
    return {};
}

Result<MaxwellShader> Translator::Run(std::span<const std::byte> code) {
    if (code.size() > UINT32_MAX - 32) {
        return Fail(Errc::kCorrupt, "Maxwell code span exceeds 32-bit addressing");
    }
    auto graph = BuildGraph(code, bank_one_);
    if (!graph) {
        return std::unexpected(std::move(graph.error()).WithContext(
            stage_ == ShaderStage::kVertex ? "Maxwell vertex CFG" : "Maxwell fragment CFG"));
    }
    BIWA_RETURN_IF_ERROR(LowerFlow(*graph));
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
            } else if (mutable_registers_) {
                output[i] = Load(uint_, output[i]);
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
    const auto entry_label = NewId();
    Words spirv{0x07230203, 0x00010000, 0, next_id_, 0};
    Emit(spirv, Op::kCapability, {1});  // Shader
    if (glsl_) {
        Emit(spirv, Op::kExtInstImport, {glsl_, 0x4c534c47, 0x6474732e, 0x3035342e, 0});  // GLSL.std.450
    }
    Emit(spirv, Op::kMemoryModel, {0, 1});  // Logical, GLSL450
    constexpr std::uint32_t main_name = 0x6e69616d;
    Words interfaces{stage_ == ShaderStage::kVertex ? 0u : 4u, main_, main_name, 0, output_};
    if (input_) {
        interfaces.push_back(input_);
    }
    for (auto varying : varying_ids_) {
        if (varying) {
            interfaces.push_back(varying);
        }
    }
    Emit(spirv, Op::kEntryPoint, interfaces);
    if (stage_ == ShaderStage::kFragment) {
        Emit(spirv, Op::kExecutionMode, {main_, 7});  // OriginUpperLeft
    }
    spirv.insert(spirv.end(), annotations_.begin(), annotations_.end());
    spirv.insert(spirv.end(), declarations_.begin(), declarations_.end());
    Emit(spirv, Op::kFunction, {void_, main_, 0, fn_});
    Emit(spirv, Op::kLabel, {entry_label});
    spirv.insert(spirv.end(), variables_.begin(), variables_.end());
    spirv.insert(spirv.end(), entry_.begin(), entry_.end());
    spirv.insert(spirv.end(), body_.begin(), body_.end());
    return MaxwellShader{stage_, std::move(spirv), uniform_values_[0] != 0, uniform_values_[1] != 0,
                         std::move(uniform_words_), indexed_slot_, varyings_};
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
