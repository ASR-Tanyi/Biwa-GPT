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
    kMemoryModel = 14, kEntryPoint = 15, kExecutionMode = 16, kCapability = 17,
    kTypeVoid = 19, kTypeBool = 20, kTypeInt = 21, kTypeFloat = 22, kTypeVector = 23,
    kTypeStruct = 30, kTypePointer = 32, kTypeFunction = 33, kConstant = 43, kSpecConstantFalse = 49,
    kFunction = 54, kFunctionEnd = 56, kVariable = 59, kLoad = 61, kStore = 62,
    kAccessChain = 65, kDecorate = 71, kMemberDecorate = 72,
    kCompositeConstruct = 80, kCompositeExtract = 81,
    kConvertSToF = 111, kConvertUToF = 112, kBitcast = 124, kFAdd = 129, kFMul = 133,
    kSelect = 169, kIEqual = 170, kBitwiseAnd = 199, kLabel = 248, kReturn = 253,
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
constexpr unsigned kZeroRegister = 255;

void Emit(Words& section, Op op, std::initializer_list<std::uint32_t> operands) {
    section.push_back(static_cast<std::uint32_t>((operands.size() + 1) << 16) | static_cast<std::uint16_t>(op));
    section.insert(section.end(), operands);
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

class Translator {
   public:
    explicit Translator(ShaderStage stage);
    Result<MaxwellShader> Run(std::span<const std::byte> code);

   private:
    Status Instruction(std::uint64_t word);
    Id NewId() { return next_id_++; }
    Id Constant(std::uint32_t bits);
    Id BaseInstance();
    Id ReadRegister(unsigned reg) { return reg == kZeroRegister ? Constant(0) : registers_[reg]; }
    void WriteRegister(unsigned reg, Id id) {
        if (reg != kZeroRegister) {
            registers_[reg] = id;
        }
    }
    Id Bitcast(Id type, Id value);
    Id FlushDenormals(Id bits);

    const ShaderStage stage_;
    Id next_id_ = 1;
    Words annotations_, declarations_, body_;
    Id main_, void_, uint_, int_, float_, vec4_, fn_;
    Id input_ = 0;
    Id input_value_ = 0;
    Id output_ = 0;
    Id base_instance_ = 0;
    Id bool_ = 0;
    std::map<std::uint32_t, Id> constants_;
    std::array<Id, kZeroRegister> registers_{};
    std::array<Id, 4> position_{};
};

Translator::Translator(ShaderStage stage)
    : stage_(stage), main_(NewId()), void_(NewId()), uint_(NewId()), int_(NewId()),
      float_(NewId()), vec4_(NewId()), fn_(NewId()) {
    Emit(declarations_, Op::kTypeVoid, {void_});
    Emit(declarations_, Op::kTypeInt, {uint_, 32, 0});
    Emit(declarations_, Op::kTypeInt, {int_, 32, 1});
    Emit(declarations_, Op::kTypeFloat, {float_, 32});
    Emit(declarations_, Op::kTypeVector, {vec4_, float_, 4});
    Emit(declarations_, Op::kTypeFunction, {fn_, void_});
    const auto output_ptr = NewId();
    output_ = NewId();
    Emit(declarations_, Op::kTypePointer, {output_ptr, kOutput, vec4_});
    Emit(declarations_, Op::kVariable, {output_ptr, output_, kOutput});
    Emit(body_, Op::kFunction, {void_, main_, 0, fn_});
    Emit(body_, Op::kLabel, {NewId()});
    if (stage_ == ShaderStage::kVertex) {
        const auto vec2 = NewId();
        const auto input_ptr = NewId();
        input_ = NewId();
        input_value_ = NewId();
        Emit(declarations_, Op::kTypeVector, {vec2, float_, 2});
        Emit(declarations_, Op::kTypePointer, {input_ptr, kInput, vec2});
        Emit(declarations_, Op::kVariable, {input_ptr, input_, kInput});
        Emit(annotations_, Op::kDecorate, {input_, kLocation, 0});
        Emit(annotations_, Op::kDecorate, {output_, kBuiltIn, 0});  // Position
        Emit(body_, Op::kLoad, {vec2, input_value_, input_});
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

Id Translator::BaseInstance() {
    if (base_instance_ == 0) {
        const auto block = NewId();
        const auto block_ptr = NewId();
        const auto word_ptr = NewId();
        const auto buffer = NewId();
        const auto word = NewId();
        base_instance_ = NewId();
        // The only reflected cbuf 0 member is packed at byte zero of the host buffer.
        // NVN cbuf offsets and Vulkan buffer offsets have separate layouts.
        Emit(declarations_, Op::kTypeStruct, {block, uint_});
        Emit(declarations_, Op::kTypePointer, {block_ptr, kUniform, block});
        Emit(declarations_, Op::kTypePointer, {word_ptr, kUniform, uint_});
        Emit(declarations_, Op::kVariable, {block_ptr, buffer, kUniform});
        Emit(annotations_, Op::kDecorate, {block, kBlock});
        Emit(annotations_, Op::kMemberDecorate, {block, 0, kOffset, 0});
        Emit(annotations_, Op::kDecorate, {buffer, kDescriptorSet, 0});
        Emit(annotations_, Op::kDecorate, {buffer, kBinding, static_cast<std::uint32_t>(stage_)});
        Emit(body_, Op::kAccessChain, {word_ptr, word, buffer, Constant(0)});
        Emit(body_, Op::kLoad, {uint_, base_instance_, word});
    }
    return base_instance_;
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
    constexpr auto fmul_immediate = Field(20, 19) | Field(56, 1);
    constexpr auto ftz_mode = Field(44, 1);
    if (Matches(word, UINT64_C(0x3868000000070000), dst | Field(8, 8) | fmul_immediate | ftz_mode)) {
        const auto input = ReadRegister((word >> 8) & 255);
        if (input == 0) {
            return Fail(Errc::kCorrupt, "Maxwell FMUL reads an undefined register");
        }
        const auto bits = static_cast<std::uint32_t>(((word >> 20) & 0x7ffff) << 12 | ((word >> 56) & 1) << 31);
        const bool ftz = (word & ftz_mode) != 0;
        const auto rhs = Constant(bits);
        const auto left = Bitcast(float_, ftz ? FlushDenormals(input) : input);
        const auto right = Bitcast(float_, ftz ? FlushDenormals(rhs) : rhs);
        const auto result = NewId();
        Emit(body_, Op::kFMul, {float_, result, left, right});
        const auto result_bits = Bitcast(uint_, result);
        WriteRegister(reg, ftz ? FlushDenormals(result_bits) : result_bits);
        return {};
    }
    const bool convert_reg = Matches(word, UINT64_C(0x5cb8000000070a00), dst | source | signed_source);
    const bool convert_cbuf = Matches(word, UINT64_C(0x4cb8000000070a00), dst | cbuf | signed_source);
    const bool move_cbuf = Matches(word, UINT64_C(0x4c98078000070000), dst | cbuf);
    if (convert_reg || convert_cbuf || move_cbuf || Matches(word, UINT64_C(0x5c98078000070000), dst | source)) {
        Id value;
        if (convert_cbuf || move_cbuf) {
            const auto bank = (word >> 34) & 31;
            const auto offset = ((word >> 20) & 0x3fff) * 4;
            if (bank != 0 || offset != kDriverBaseInstanceOffset) {
                return Failf(Errc::kUnsupported, "unsupported Maxwell constant c[{}][0x{:x}]", bank, offset);
            }
            value = BaseInstance();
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
                position_[component] = ReadRegister(reg + i);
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
        std::copy_n(registers_.begin(), output.size(), output.begin());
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

    Words spirv{0x07230203, 0x00010000, 0, next_id_, 0};
    Emit(spirv, Op::kCapability, {1});  // Shader
    Emit(spirv, Op::kMemoryModel, {0, 1});  // Logical, GLSL450
    constexpr std::uint32_t main_name = 0x6e69616d;
    if (stage_ == ShaderStage::kVertex) {
        Emit(spirv, Op::kEntryPoint, {0, main_, main_name, 0, input_, output_});
    } else {
        Emit(spirv, Op::kEntryPoint, {4, main_, main_name, 0, output_});
        Emit(spirv, Op::kExecutionMode, {main_, 7});  // OriginUpperLeft
    }
    spirv.insert(spirv.end(), annotations_.begin(), annotations_.end());
    spirv.insert(spirv.end(), declarations_.begin(), declarations_.end());
    spirv.insert(spirv.end(), body_.begin(), body_.end());
    return MaxwellShader{stage_, std::move(spirv), base_instance_ != 0};
}

}  // namespace

Result<MaxwellShader> TranslateMaxwell(std::span<const std::byte> image) {
    if (image.size() < kMaxwellHeaderSize + 16 || (image.size() - kMaxwellHeaderSize) % 8 != 0) {
        return Fail(Errc::kCorrupt, "invalid Maxwell header or instruction span");
    }
    const auto header = Read<std::uint32_t>(image, 0);
    const auto type = header & 31;
    const auto stage = (header >> 10) & 15;
    if (type == 1 && stage == 1) {
        return Translator(ShaderStage::kVertex).Run(image.subspan(kMaxwellHeaderSize));
    }
    if (type == 2 && stage == 5 && Read<std::uint32_t>(image, 0x48) == 0xf &&
        Read<std::uint32_t>(image, 0x4c) == 0) {
        return Translator(ShaderStage::kFragment).Run(image.subspan(kMaxwellHeaderSize));
    }
    return Fail(Errc::kUnsupported, "expected a Maxwell vertex shader or one RGBA fragment output");
}

}  // namespace biwa::graphics
