// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/graphics/maxwell.h"

#include <algorithm>
#include <array>
#include <bit>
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
    kTypeImage = 25, kTypeSampledImage = 27, kTypeArray = 28, kTypeRuntimeArray = 29, kTypeStruct = 30, kTypePointer = 32, kTypeFunction = 33,
    kConstant = 43, kConstantComposite = 44, kSpecConstantFalse = 49,
    kFunction = 54, kFunctionEnd = 56, kVariable = 59, kLoad = 61, kStore = 62,
    kAccessChain = 65, kDecorate = 71, kMemberDecorate = 72,
    kCompositeConstruct = 80, kCompositeExtract = 81, kImageSampleImplicitLod = 87, kImageSampleExplicitLod = 88, kImageSampleDrefImplicitLod = 89,
    kImageFetch = 95, kImageGather = 96, kImageRead = 98, kImageWrite = 99, kImage = 100, kImageQuerySizeLod = 103,
    kImageQuerySize = 104, kImageQueryLod = 105, kImageQueryLevels = 106,
    kConvertFToU = 109, kConvertFToS = 110, kConvertSToF = 111, kConvertUToF = 112, kBitcast = 124, kFNegate = 127,
    kIAdd = 128, kFAdd = 129, kISub = 130, kFSub = 131, kIMul = 132, kFMul = 133, kFDiv = 136,
    kUMulExtended = 151, kIsNan = 156,
    kLogicalEqual = 164, kLogicalNotEqual = 165, kLogicalOr = 166, kLogicalAnd = 167,
    kLogicalNot = 168, kSelect = 169, kIEqual = 170, kINotEqual = 171, kULessThan = 176, kSLessThan = 177, kULessThanEqual = 178, kSLessThanEqual = 179,
    kFOrdEqual = 180, kFOrdLessThan = 184, kFOrdGreaterThan = 186, kFOrdLessThanEqual = 188, kFUnordLessThanEqual = 189, kFOrdGreaterThanEqual = 190, kFUnordGreaterThanEqual = 191, kShiftRightLogical = 194, kShiftRightArithmetic = 195,
    kShiftLeftLogical = 196, kBitwiseOr = 197, kBitwiseXor = 198, kBitwiseAnd = 199,
    kBitFieldInsert = 201, kBitFieldSExtract = 202, kBitFieldUExtract = 203, kBitReverse = 204, kBitCount = 205,
    kControlBarrier = 224, kAtomicIAdd = 234, kAtomicSMin = 236, kAtomicSMax = 238, kAtomicAnd = 240, kAtomicOr = 241, kPhi = 245, kLoopMerge = 246, kSelectionMerge = 247, kLabel = 248,
    kBranch = 249, kBranchConditional = 250,
    kSwitch = 251, kKill = 252, kReturn = 253, kBallot = 339, kShuffle = 345,
};

enum class Glsl : std::uint32_t {
    kRoundEven = 2, kAbs = 4, kFloor = 8, kCeil = 9, kSin = 13, kCos = 14, kInverseSqrt = 32, kExp2 = 29, kLog2 = 30, kSqrt = 31, kUMin = 38, kSMax = 42, kFma = 50,
    kPackHalf2 = 58, kUnpackHalf2 = 62, kFindUMsb = 75, kMinNumber = 79, kMaxNumber = 80,
};

using Id = std::uint32_t;
using Words = std::vector<std::uint32_t>;
constexpr std::uint32_t kInput = 1;
constexpr std::uint32_t kUniformConstant = 0;
constexpr std::uint32_t kUniform = 2;
constexpr std::uint32_t kOutput = 3;
constexpr std::uint32_t kWorkgroup = 4;
constexpr std::uint32_t kFunction = 7;
constexpr std::uint32_t kStorageBuffer = 12;
constexpr std::uint32_t kSpecId = 1;
constexpr std::uint32_t kBlock = 2;
constexpr std::uint32_t kArrayStride = 6;
constexpr std::uint32_t kBuiltIn = 11;
constexpr std::uint32_t kNoPerspective = 13;
constexpr std::uint32_t kFlat = 14;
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
constexpr unsigned kFirstApplicationBank = 3;
// Selector definitions are local to one basic block. Only an integer
// comparison or a small, statically bounded table may consume a selector.
struct SelectorEdge {
    Pc pc;
    MaxwellUniformWord word;
    std::optional<MaxwellUniformWord> zero_test;
    unsigned literal;
    bool table;
};

std::optional<SelectorEdge> SelectorAt(const Graph& graph, Pc pc, const Instruction& node) {
    auto cursor = pc;
    const auto previous = [&]() -> std::uint64_t {
        if (graph.leaders.contains(cursor)) return 0;
        cursor = Previous(cursor);
        return graph.instructions.at(cursor).word;
    };
    const auto location = [](std::uint64_t w) -> std::optional<MaxwellUniformWord> {
        const auto slot = unsigned((w >> 34) & 31) - kFirstApplicationBank;
        if (slot >= kMaxwellUniformSlots) return {};
        return MaxwellUniformWord{slot, unsigned(w >> 20 & 0x3fff) * 4};
    };
    const auto move = [&](unsigned reg) -> std::optional<MaxwellUniformWord> {
        const auto w = previous();
        if (reg == 255 || !Matches(w, 0x4c98078000070000ull | reg, kCbufOperand)) return {};
        return location(w);
    };
    const auto pred = Predicate(node.word);
    if (node.flow == Flow::kIndirect && pred == kAlways) {
        const auto& targets = graph.indirect_targets.at(pc);
        if (targets.size() < 2 || targets.size() > 16) return {};
        // MOV cN; [IADD32I -1]; IMNMX.U32; SHL 2; LDC c1; BRX
        const auto w = previous();
        const auto load = DecodeConstantLoad(w);
        if (!load || load->bank != 1 || load->words != 1 || Destination(w) != SourceA(node.word)) return {};
        const auto shl = previous();
        const auto clamp = previous();
        if (!IsImmediateShiftLeft(shl) || Destination(shl) != SourceA(w) || SourceA(w) == 255 ||
            ((shl >> 20) & 0x7ffff) != 2 || !IsUnsignedImmediateMin(clamp) ||
            Destination(clamp) != SourceA(shl) || SourceA(shl) == 255 ||
            ((clamp >> 20) & 0x7ffff) != targets.size() - 1 || SourceA(clamp) == 255) return {};
        const auto start = cursor;
        const auto add = previous();
        const bool decrement = Matches(add, 0x1c0ffffffff70000ull | SourceA(clamp), kSourceA);
        if (!decrement) cursor = start;
        if (auto key = move(decrement ? SourceA(add) : SourceA(clamp))) {
            return SelectorEdge{pc, *key, {}, unsigned(decrement), true};
        }
    } else if (node.flow == Flow::kJump && pred != kAlways && node.word >> 48 == 0xe240 && (node.word & 31) == 15) {
        auto flag = pred & 7;
        auto cmp = previous();
        std::optional<MaxwellUniformWord> zero;
        // Optional ISETP.EQ.OR PT-destination, RZ, cN, Pn.
        if (Matches(cmp, 0x4b6420000007ff07ull | (flag << 3), kCbufOperand | Field(39, 3) | Field(48, 1))) {
            zero = location(cmp);
            flag = (cmp >> 39) & 7;
            if (!zero || flag == 7) return {};
            cmp = previous();
        }
        if (Matches(cmp, 0x3664038000070007ull | (flag << 3), kSourceA | Field(20, 4) | Field(48, 1))) {
            if (auto key = move(SourceA(cmp))) return SelectorEdge{pc, *key, zero, unsigned(cmp >> 20 & 15), false};
        }
    }
    return {};
}

std::set<Pc> Reachable(const Graph& graph, Pc start) {
    std::set<Pc> seen;
    std::vector<Pc> pending{start};
    while (!pending.empty()) {
        auto pc = pending.back();
        pending.pop_back();
        if (pc == kExit || !seen.insert(pc).second) continue;
        const auto& node = graph.instructions.at(pc);
        if (node.flow == Flow::kIndirect) {
            const auto& targets = graph.indirect_targets.at(pc);
            pending.insert(pending.end(), targets.begin(), targets.end());
        } else if (node.flow == Flow::kJump) {
            pending.push_back(node.taken);
        }
        if (node.flow == Flow::kInstruction || node.flow == Flow::kSsy || Predicate(node.word) != kAlways) {
            pending.push_back(node.next);
        }
    }
    return seen;
}

// An entry predicate can be reused after reconvergence, e.g. to gate an
// instance transform SSBO. Carry the comparison only across instructions
// proven to preserve its predicate. Stop at unknown writers and loop headers.
std::map<Pc, SelectorEdge> SelectorEdges(const Graph& graph) {
    std::map<Pc, SelectorEdge> edges;
    Pc loop = kExit;
    for (const auto& [pc, node] : graph.instructions) {
        if (auto edge = SelectorAt(graph, pc, node)) edges.emplace(pc, *edge);
        if (node.flow == Flow::kJump && node.taken <= pc) loop = std::min(loop, node.taken);
        if (node.flow == Flow::kIndirect) {
            for (auto target : graph.indirect_targets.at(pc)) {
                if (target <= pc) loop = std::min(loop, target);
            }
        }
    }
    constexpr Pc entry_branch = Next(Next(Next(kEntry)));
    auto start = edges.find(entry_branch);
    if (start == edges.end() || !start->second.zero_test) return edges;
    const unsigned flag = (graph.instructions.at(Previous(entry_branch)).word >> 39) & 7;
    if ((Predicate(graph.instructions.at(entry_branch).word) & 7) == flag) return edges;
    for (const auto& [pc, node] : graph.instructions) {
        if (pc <= entry_branch) continue;
        if (pc >= loop) break;
        auto w = node.word;
        // Instance reads may be individually predicated before a later
        // branch on the same selector. Keep both uses in the same proof.
        if ((Predicate(w) & 7) == flag && (node.flow == Flow::kInstruction ||
            (node.flow == Flow::kJump && w >> 48 == 0xe240 && (w & 31) == 15))) {
            edges.emplace(pc, SelectorEdge{pc, start->second.word, {}, start->second.literal, false});
        }
        if (node.flow != Flow::kInstruction) continue;
        switch (w >> 48) {
        case 0x010b: case 0x1c00: case 0x1c0f: case 0x3600: case 0x3620:
        case 0x3820: case 0x3848: case 0x3859: case 0x489e: case 0x49a0:
        case 0x4c10: case 0x4c58: case 0x4c68: case 0x4c98: case 0x5080:
        case 0x50b0: case 0x59a0: case 0x59a2: case 0x5c58: case 0x5c68:
        case 0x5c98: case 0x7a02: case 0xeed4: case 0xeed6: case 0xef94: case 0xef95:
        case 0xefd8: case 0xefd9: case 0xeff0: case 0xf0f0:
            break;
        case 0x4b65: // ISETP.EQ with a constant bank operand
        case 0x4bb1: // FSETP
            if ((w & 7) == flag || ((w >> 3) & 7) == flag) return edges;
            break;
        default: return edges;
        }
    }
    return edges;
}

void PruneUnreachable(Graph& graph) {
    const auto live = Reachable(graph, kEntry);
    std::erase_if(graph.instructions, [&](const auto& x) { return !live.contains(x.first); });
    std::erase_if(graph.leaders, [&](Pc pc) { return !live.contains(pc); });
    std::erase_if(graph.indirect_targets, [&](const auto& x) {
        return !live.contains(x.first) || graph.instructions.at(x.first).flow != Flow::kIndirect;
    });
}

void Specialize(Graph& graph, std::span<const MaxwellSelector> selectors) {
    const auto read = [&](MaxwellUniformWord word) -> std::optional<unsigned> {
        const auto it = std::ranges::find(selectors, word, &MaxwellSelector::word);
        if (it == selectors.end() || it->value > 15) return {};
        return it->value;
    };
    for (const auto& [pc, edge] : SelectorEdges(graph)) {
        auto& node = graph.instructions.at(pc);
        auto value = read(edge.word);
        if (!value) continue;
        if (edge.table) {
            const auto& targets = graph.indirect_targets.at(pc);
            node.taken = targets[std::min<std::size_t>(*value - edge.literal, targets.size() - 1)];
        } else {
            bool match = *value == edge.literal;
            if (edge.zero_test) {
                auto second = read(*edge.zero_test);
                if (!second) continue;
                match |= *second == 0;
            }
            const bool skip = match == bool(Predicate(node.word) & 8);
            if (node.flow == Flow::kInstruction) {
                node.word = (node.word & ~kPredicate) | ((skip ? kNever : kAlways) << 16);
                continue;
            }
            if (skip) node.taken = node.next;
        }
        node.flow = Flow::kJump;
        node.word = (node.word & ~kPredicate) | (kAlways << 16);
        graph.dispatch = true;
    }
    PruneUnreachable(graph);
}

constexpr unsigned kImageHandleBase = 0x120;

constexpr std::string_view StageName(ShaderStage stage) {
    switch (stage) {
        case ShaderStage::kVertex: return "vertex";
        case ShaderStage::kFragment: return "fragment";
        case ShaderStage::kCompute: return "compute";
    }
    return "unknown stage";
}

std::optional<unsigned> ImageHandleSlot(std::uint64_t word) {
    const auto offset = ((word >> 20) & 0x3fff) * 4;
    if (((word >> 34) & 31) == 2 && offset >= kImageHandleBase &&
        offset < kImageHandleBase + 8 * kMaxwellImageSlots && offset % 8 == 0) {
        return (offset - kImageHandleBase) / 8;
    }
    return std::nullopt;
}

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

constexpr unsigned kComputeBufferTable = 0x210;
constexpr unsigned kSampledHandleBase = 0x20;

std::optional<unsigned> BufferDriverWord(std::uint64_t word, ShaderStage stage) {
    const auto offset = ((word >> 20) & 0x3fff) * 4;
    const bool compute = stage == ShaderStage::kCompute;
    const auto base = compute ? kComputeBufferTable : stage == ShaderStage::kVertex ? 0x110u : 0x510u;
    const auto slots = compute ? kMaxwellBufferSlots : kMaxwellStorageSlots;
    if (((word >> 34) & 31) == 0 && offset >= base && offset < base + 16 * slots && offset % 16 != 12) {
        return (offset - base) / 4;
    }
    return std::nullopt;
}

bool IsAtomicExtremum(std::uint64_t word) {
    const auto operands = kDestination | kSourceA | kPredicate | Field(28, 20);
    return Matches(word, 0xebf9000000900000ull, operands) || Matches(word, 0xebf9000001100000ull, operands);
}

// Fewer than 32 threads cannot produce an all-ones active mask. Only fold
// a local comparison when its ballot is dead before control leaves the block.
void SpecializePartialWarp(Graph& graph) {
    bool changed = false;
    for (auto& [pc, vote] : graph.instructions) {
        if (!Matches(vote.word, 0x50d8e38000070000ull, kDestination)) continue;
        const auto mask = Destination(vote.word);
        if (mask == kZeroRegister) continue;
        bool overwritten = false;
        Instruction* comparison = nullptr;
        for (auto next = vote.next; !graph.leaders.contains(next) && graph.instructions.contains(next);) {
            auto& node = graph.instructions.at(next);
            const auto w = node.word;
            if (node.flow != Flow::kInstruction) {
                if (!comparison || (node.flow != Flow::kJump && node.flow != Flow::kExit) ||
                    Predicate(w) != (8 | ((comparison->word >> 3) & 7)) ||
                    (!overwritten && node.flow != Flow::kExit)) break;
                vote.word = 0x50b0000000070f00ull; // NOP
                comparison->word = 0x366403800017ff07ull | (comparison->word & Field(3, 3)); // RZ == 1
                node.word = (w & ~kPredicate) | (kAlways << 16);
                changed = true;
                break;
            }
            if (!comparison && Matches(w, 0x376403fffff70007ull | (std::uint64_t(mask) << 8), Field(3, 3))) {
                if (((w >> 3) & 7) == kAlways) break;
                comparison = &node;
            } else if (IsAtomicExtremum(w)) {
                if (!overwritten && (Destination(w) == mask || SourceA(w) == mask || SourceA(w) + 1 == mask)) break;
            } else {
                // Cross only known scalar operations without predicate outputs.
                const bool pair = Matches(w, 0x5c58100000070000ull, kDestination | kSourceA | kSourceB) ||
                                  Matches(w, 0x5c68100000070000ull, kDestination | kSourceA | kSourceB);
                const bool a = Matches(w, 0x5080000000470000ull, kDestination | kSourceA) ||
                               Matches(w, 0x3868100000070000ull, kDestination | kSourceA | kImmediate);
                const bool b = Matches(w, 0x5cb0118000071a00ull, kDestination | kSourceB);
                if (!pair && !a && !b) break;
                if (!overwritten && (((pair || a) && SourceA(w) == mask) ||
                                     ((pair || b) && ((w >> 20) & 255) == mask))) break;
                if (Destination(w) == mask) {
                    if (!comparison) break;
                    overwritten = true;
                }
            }
            next = node.next;
        }
    }
    if (changed) PruneUnreachable(graph);
}

bool IsAtomicOr(std::uint64_t word) {
    return Matches(word, 0xebf9000003000000ull, kDestination | kSourceA | kPredicate | Field(28, 20));
}

bool IsAtomicAdd(std::uint64_t word) {
    constexpr auto operands = kDestination | kSourceA | kPredicate | Field(28, 20);
    return Matches(word, 0xed03000000000000ull, operands | kSourceB) || // ATOM.E.ADD.S32
           Matches(word, 0xebf9000000100000ull, operands);              // RED.E.ADD.S32
}

bool IsGlobalAccess(std::uint64_t word) {
    if (IsAtomicExtremum(word) || IsAtomicOr(word) || IsAtomicAdd(word)) return true;
    const auto op = word & UINT64_C(0xfff8000000000000);
    return op == UINT64_C(0xeed0000000000000) || op == UINT64_C(0xeed8000000000000);
}

bool IsReduction(std::uint64_t word) {
    constexpr auto flags = kPredicate | kDestination | Field(39, 1) | Field(45, 1);
    return Matches(word, 0x5c90000000000000ull, flags | kSourceB) ||
           Matches(word, 0x4c90000000000000ull, flags | kCbufOperand);
}

bool IsMufu(std::uint64_t word, unsigned op) {
    return Matches(word, 0x5080000000000000ull | (std::uint64_t(op) << 20),
                   kPredicate | kDestination | kSourceA | Field(46, 1) | Field(48, 1) | Field(50, 1));
}

bool IsCubeSample(std::uint64_t word) {
    return (word & 0xf7e0000000000000ull) == 0xd1a0000000000000ull;
}

// ISETP.LT.AND Pn, PT, RZ, c[bank][offset], PT
std::optional<MaxwellUniformWord> PositiveUniform(std::uint64_t word) {
    if (!Matches(word, 0x4b6303800007ff07ull, kCbufOperand | Field(3, 3)) ||
        ((word >> 3) & 7) == kAlways) return {};
    const auto slot = unsigned((word >> 34) & 31) - kFirstApplicationBank;
    if (slot >= kMaxwellUniformSlots) return {};
    return MaxwellUniformWord{slot, unsigned(word >> 20 & 0x3fff) * 4};
}

enum class HalfForm {
    kAddConstant, kAddImmediate, kAddRegister, kMulRegister, kMulImmediate,
    kFmaRegister, kFmaImmediate, kFmaConstantAddend, kFmaConstantFactor, kMulConstant
};
enum class HalfInput : unsigned { kPacked, kFloat, kLow, kHigh };
enum class Interpolation : unsigned { kUnused, kFlat, kPerspective, kScreenLinear };

class Translator {
   public:
    Translator(ShaderStage stage, std::span<const std::byte> constants,
               std::optional<MaxwellComputeLayout> compute = {},
               std::array<MaxwellImageFormat, kMaxwellImageSlots> formats = {},
               VertexClasses inputs = {}, std::uint16_t enabled_attrib_mask = 0, bool export_color = true,
               unsigned alpha_test = 8, std::uint32_t stencil_slots = 0);
    Result<MaxwellShader> Run(std::span<const std::byte> code, std::span<const std::byte> header = {},
                              std::span<const MaxwellSelector> selectors = {},
                              std::uint32_t vertex_output_slots = UINT32_MAX);

   private:
    Status LowerInstruction(std::uint64_t word);
    Status LowerAt(Pc pc, std::uint64_t word);
    Status LowerBlock(const Graph& graph, Pc pc, Id dispatch_pc);
    Status LowerFlow(const Graph& graph);
    std::optional<Status> LowerComputeInstruction(std::uint64_t word);
    Status SurfaceAccess(std::uint64_t word, bool write);
    Status QuerySurface(std::uint64_t word);
    Status SharedAccess(std::uint64_t word, bool write);
    Status GlobalAccess(std::uint64_t word, bool write);
    Status AnalyzeRegisterFlow(const Graph& graph);
    Status GatherOrLod(std::uint64_t word, bool scalar, bool query);
    Status SampleThreeCoordinates(std::uint64_t word, bool scalar);
    Status SampleShadow(std::uint64_t word);
    Status Sample2D(std::uint64_t word, bool scalar);
    Status Compare(std::uint64_t word, bool floating);
    Id ColorSampler(unsigned slot, bool arrayed = false, bool volume = false);
    Id CubeSampler(unsigned slot);
    Status IntegerAdd(std::uint64_t word);
    Status ShiftFunnelLeft(std::uint64_t word);
    Status MultiplyHalfWords(std::uint64_t word);
    Id BufferVariable(unsigned slot);
    Id LaneId();
    Id ComputeBuiltin(unsigned index, unsigned component);
    Result<Id> StorageImage(unsigned slot);
    Id ImageSize(Id image);
    Status StoreGraphicsOutput();
    Id NewId() { return next_id_++; }
    Id Constant(std::uint32_t bits);
    Result<Id> ReadConstantBank(std::uint64_t word);
    Result<Id> ReadIndexedConstant(unsigned bank, Id offset);
    Id UniformWord(unsigned member);
    void DeclareUniforms();
    Id Varying(unsigned component, Interpolation interpolation = Interpolation::kUnused);
    Id FragmentCoordinate(unsigned component);
    Result<Id> Interpolant(unsigned offset);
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
    Id MultiplyFtzTowardZero(Id a, Id b);
    Status SpecialFunction(std::uint64_t word);
    Id RegisterVariable(unsigned reg);
    Id ReadRegister(unsigned reg, bool allow_reduced = false);
    void WriteRegister(unsigned reg, Id id);
    Id Bitcast(Id type, Id value);
    Id FlushDenormals(Id bits);

    const ShaderStage stage_;
    const std::span<const std::byte> bank_one_;
    const std::optional<MaxwellComputeLayout> compute_;
    const std::array<MaxwellImageFormat, kMaxwellImageSlots> image_formats_;
    std::span<const std::byte> fragment_input_map_;
    Id next_id_ = 1;
    Words annotations_, declarations_, variables_, entry_, body_;
    Id main_, void_, uint_, int_, float_, vec2_, vec4_, fn_;
    VertexClasses vertex_classes_{};
    VertexClasses used_inputs_{};
    std::uint16_t enabled_attrib_mask_ = 0;
    std::uint16_t defaulted_attrib_mask_ = 0;
    std::array<Id, 16> vertex_inputs_{}, vertex_values_{};
    bool subgroup_ = false;
    Id lane_input_ = 0;
    Id uint4_ = 0;
    Id int4_ = 0;
    Id front_face_ = 0;
    Id clip_distance_ = 0;
    Id clip_element_ = 0;
    Id input_ = 0, vertex_index_ = 0;
    Id input_value_ = 0;
    Id output_ = 0, second_color_ = 0, fragment_depth_ = 0;
    unsigned color_words_ = 4;
    std::map<unsigned, Id> local_words_;
    unsigned alpha_test_ = 8;
    Id glsl_ = 0;
    Id driver_buffer_ = 0;
    Id driver_word_ptr_ = 0;
    Id extended_product_type_ = 0;
    Id function_word_ptr_ = 0;
    Id embedded_constants_ = 0;
    std::array<Id, kGraphicsIndexedBanks> indexed_buffers_{};
    Id indexed_block_ptr_ = 0;
    Id indexed_word_ptr_ = 0;
    std::vector<unsigned> indexed_slots_;
    std::vector<Id> uniform_values_{0, 0};
    std::array<Id, 3> compute_inputs_{};
    Id uint3_ = 0;
    Id uint2_ = 0, int2_ = 0;
    Id shared_ = 0;
    Id shared_word_ptr_ = 0;
    struct ImageVariable { Id type = 0; Id pointer_type = 0; Id variable = 0; };
    std::array<ImageVariable, kMaxwellImageSlots> image_vars_{};
    std::array<MaxwellImageAccess, kMaxwellImageSlots> image_access_{};
    std::array<std::optional<unsigned>, kZeroRegister> image_handles_{};
    // Only unconditional MOVs in the current basic block can prove a TEX offset.
    std::array<std::optional<std::uint32_t>, kZeroRegister> literals_{};
    bool extended_image_formats_ = false;
    bool provenance_probe_ = false;
    Pc current_pc_ = 0;
    std::map<Pc, std::vector<unsigned>> register_writes_;
    std::map<Pc, std::bitset<7>> predicate_writes_;
    std::map<Pc, unsigned> buffer_addresses_;
    std::array<MaxwellImageAccess, kMaxwellBufferSlots> buffer_access_{};
    std::array<Id, kMaxwellBufferSlots> buffer_vars_{};
    Id buffer_block_ptr_ = 0;
    Id buffer_word_ptr_ = 0;
    std::bitset<kMaxwellStorageSlots> graphics_storage_;
    Id carry_ = 0;
    Id nonzero_cc_ = 0;
    Id float3_ = 0;
    Id depth_sampled_type_ = 0, depth_pointer_ = 0;
    std::array<Id, kMaxwellSampledSlots> depth_vars_{};
    std::bitset<kMaxwellSampledSlots> depth_slots_;
    Id cube_type_ = 0;
    Id cube_sampled_type_ = 0;
    Id cube_pointer_ = 0;
    std::array<Id, kMaxwellSampledSlots> cube_vars_{};
    std::bitset<kMaxwellSampledSlots> cubes_;
    struct SampledType {
        Id image = 0, sampled = 0, pointer = 0;
        std::array<Id, kMaxwellSampledSlots> variables{};
    };
    SampledType color_2d_, color_array_, color_volume_, stencil_2d_;
    std::bitset<kMaxwellSampledSlots> stencil_slots_;
    std::bitset<kMaxwellSampledSlots> volumes_;
    std::bitset<kMaxwellSampledSlots> sampled_arrays_;
    std::bitset<kMaxwellSampledSlots> cube_hints_, fetch_hints_;
    bool image_query_ = false;
    std::bitset<kMaxwellSampledSlots> sampled_2d_;
    bool straight_line_ = false;
    bool predicated_ = false;
    std::vector<MaxwellUniformWord> uniform_words_;
    std::array<bool, kZeroRegister> range_reduced_{};
    using Registers = std::bitset<kZeroRegister>;
    std::map<Pc, Registers> ordinary_reads_;
    std::array<std::map<Pc, Registers>, 2> half_reads_;
    std::map<Pc, unsigned> half_writes_;
    Id bool_ = 0;
    std::map<std::uint32_t, Id> constants_;
    std::array<Id, kZeroRegister> registers_{};
    std::array<Id, 4> position_{};
    std::array<Id, 7> predicate_registers_{};
    std::span<const MaxwellSelector> fragment_selectors_;
    std::array<std::optional<bool>, 7> known_predicates_{};
    std::array<Id, kMaxwellVaryingComponents / 4> varying_ids_{};
    std::array<Interpolation, kMaxwellVaryingComponents / 4> interpolation_{};
    VaryingMask varyings_, flat_inputs_, folded_inputs_;
    std::map<Pc, VaryingMask> stores_;
    std::uint32_t vertex_output_slots_ = UINT32_MAX;
    std::uint32_t varying_slots_ = 0;
    Id varying_ptr_ = 0, varying_element_ = 0, varying_default_ = 0;
    bool mutable_registers_ = false;
};

Translator::Translator(ShaderStage stage, std::span<const std::byte> constants,
                       std::optional<MaxwellComputeLayout> compute,
                       std::array<MaxwellImageFormat, kMaxwellImageSlots> formats, VertexClasses inputs,
                       std::uint16_t enabled_attrib_mask, bool export_color, unsigned alpha_test, std::uint32_t stencil_slots)
    : stage_(stage), bank_one_(constants.first(std::min<std::size_t>(constants.size(), kMaxwellUniformBytes))),
      compute_(compute), image_formats_(formats),
      main_(NewId()), void_(NewId()), uint_(NewId()), int_(NewId()),
      float_(NewId()), vec2_(NewId()), vec4_(NewId()), fn_(NewId()), stencil_slots_(stencil_slots) {
    Emit(declarations_, Op::kTypeVoid, {void_});
    Emit(declarations_, Op::kTypeInt, {uint_, 32, 0});
    Emit(declarations_, Op::kTypeInt, {int_, 32, 1});
    Emit(declarations_, Op::kTypeFloat, {float_, 32});
    Emit(declarations_, Op::kTypeVector, {vec2_, float_, 2});
    Emit(declarations_, Op::kTypeVector, {vec4_, float_, 4});
    Emit(declarations_, Op::kTypeFunction, {fn_, void_});
    if (compute_) {
        uniform_values_.resize(kMaxwellComputeDriverWords);
        return;
    }
    uniform_values_.resize(kGraphicsDriverWords);
    alpha_test_ = alpha_test;
    // A depth-only draw still needs fragment discard and memory effects.
    // Omit only the color interface and final store, keeping output checks.
    if (stage_ == ShaderStage::kFragment && !export_color) return;
    const auto output_ptr = NewId();
    output_ = NewId();
    Emit(declarations_, Op::kTypePointer, {output_ptr, kOutput, vec4_});
    Emit(declarations_, Op::kVariable, {output_ptr, output_, kOutput});
    if (stage_ == ShaderStage::kVertex) {
        vertex_classes_ = inputs;
        enabled_attrib_mask_ = enabled_attrib_mask;
        Emit(annotations_, Op::kDecorate, {output_, kBuiltIn, 0});  // Position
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
        if (provenance_probe_ && !allow_reduced) ordinary_reads_[current_pc_].set(reg);
        return Load(uint_, RegisterVariable(reg));
    }
    return !allow_reduced && range_reduced_[reg] ? 0 : registers_[reg];
}

void Translator::WriteRegister(unsigned reg, Id value) {
    if (reg != kZeroRegister) {
        if (provenance_probe_) {
            register_writes_[current_pc_].push_back(reg);
        }
        image_handles_[reg].reset();
        literals_[reg].reset();
        if (mutable_registers_) {
            Emit(body_, Op::kStore, {RegisterVariable(reg), value});
        } else {
            registers_[reg] = value;
            range_reduced_[reg] = false;
        }
    }
}

Id Translator::PredicateValue(unsigned predicate) {
    if ((predicate & 7) == kAlways) {
        return Binary(Op::kIEqual, BoolType(), Constant(0), Constant(predicate == kNever));
    }
    auto& variable = predicate_registers_[predicate & 7];
    if (!variable) {
        variable = FunctionWord(Constant(0));
    }
    return Binary(predicate & 8 ? Op::kIEqual : Op::kINotEqual, BoolType(), Load(uint_, variable), Constant(0));
}

void Translator::WritePredicate(unsigned predicate, Id condition) {
    if (predicate != kAlways) {
        if (provenance_probe_) {
            predicate_writes_[current_pc_].set(predicate);
        }
        known_predicates_[predicate].reset();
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
    Emit(annotations_, Op::kDecorate,
         {driver_buffer_, kBinding, compute_ ? kMaxwellComputeConstantsBinding : static_cast<std::uint32_t>(stage_)});
}

Result<Id> Translator::ReadConstantBank(std::uint64_t word) {
    const auto bank = static_cast<std::uint32_t>((word >> 34) & 31);
    const auto offset = static_cast<std::uint32_t>((word >> 20) & 0x3fff) * 4;
    if (compute_ && bank == 0 && offset >= 0x200 && offset < 0x20c) {
        return ComputeBuiltin(2, (offset - 0x200) / 4);
    }
    if (const auto member = BufferDriverWord(word, stage_)) {
        if (!compute_) graphics_storage_.set(*member / 4);
        return UniformWord((compute_ ? kMaxwellBufferBase : kGraphicsBufferBase) + *member);
    }
    if (compute_) {
        if (const auto slot = ImageHandleSlot(word)) {
            return UniformWord(2 + *slot);
        }
    }
    if (!compute_ && bank == 0 && offset == kDriverBaseInstanceOffset) {
        return UniformWord(0);
    }
    if (bank == 1 && offset + sizeof(std::uint32_t) <= bank_one_.size()) {
        return Constant(Read<std::uint32_t>(bank_one_, offset));
    }
    if (bank >= kFirstApplicationBank && bank < kFirstApplicationBank + kMaxwellUniformSlots) {
        const MaxwellUniformWord location{bank - kFirstApplicationBank, offset};
        const auto existing = std::ranges::find(uniform_words_, location);
        const auto member = (compute_ ? kMaxwellComputeDriverWords : kGraphicsDriverWords) +
                            static_cast<unsigned>(existing - uniform_words_.begin());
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
    const auto index = static_cast<unsigned>(std::ranges::find(indexed_slots_, slot) - indexed_slots_.begin());
    if (index >= (compute_ ? 1u : kGraphicsIndexedBanks)) {
        return Failf(Errc::kUnsupported, "too many indexed Maxwell uniform banks at c[{}]", bank);
    }
    if (!indexed_block_ptr_) {
        const auto vectors = NewId();
        const auto block = NewId();
        indexed_block_ptr_ = NewId();
        indexed_word_ptr_ = NewId();
        if (!uint4_) {
            uint4_ = NewId();
            Emit(declarations_, Op::kTypeVector, {uint4_, uint_, 4});
        }
        Emit(declarations_, Op::kTypeArray, {vectors, uint4_, Constant(kMaxwellUniformBytes / 16)});
        Emit(declarations_, Op::kTypeStruct, {block, vectors});
        Emit(declarations_, Op::kTypePointer, {indexed_block_ptr_, kUniform, block});
        Emit(declarations_, Op::kTypePointer, {indexed_word_ptr_, kUniform, uint_});
        Emit(annotations_, Op::kDecorate, {vectors, kArrayStride, 16});
        Emit(annotations_, Op::kDecorate, {block, kBlock});
        Emit(annotations_, Op::kMemberDecorate, {block, 0, kOffset, 0});
    }
    auto& buffer = indexed_buffers_[index];
    if (!buffer) {
        indexed_slots_.push_back(slot);
        buffer = NewId();
        Emit(declarations_, Op::kVariable, {indexed_block_ptr_, buffer, kUniform});
        Emit(annotations_, Op::kDecorate, {buffer, kDescriptorSet, 0});
        Emit(annotations_, Op::kDecorate, {buffer, kBinding,
             compute_ ? kMaxwellComputeIndexedBinding : 2 + 2 * index + static_cast<std::uint32_t>(stage_)});
    }
    const auto valid = Binary(Op::kULessThan, BoolType(), offset, Constant(kMaxwellUniformBytes));
    const auto safe = Select(uint_, valid, offset, Constant(0));
    const auto vector = Binary(Op::kShiftRightLogical, uint_, safe, Constant(4));
    const auto lane = Binary(Op::kBitwiseAnd, uint_, Binary(Op::kShiftRightLogical, uint_, safe, Constant(2)),
                             Constant(3));
    const auto pointer = NewId();
    Emit(body_, Op::kAccessChain, {indexed_word_ptr_, pointer, buffer, Constant(0), vector, lane});
    return Select(uint_, valid, Load(uint_, pointer), Constant(0));
}

Id Translator::Varying(unsigned component, Interpolation interpolation) {
    const auto slot = component / 4;
    auto& variable = varying_ids_[slot];
    if (variable) return variable;
    const bool vertex = stage_ == ShaderStage::kVertex;
    const auto storage = vertex ? kOutput : kInput;
    if (!varying_ptr_) {
        varying_ptr_ = NewId();
        Emit(declarations_, Op::kTypePointer, {varying_ptr_, storage, vec4_});
        if (vertex) {
            varying_element_ = NewId();
            Emit(declarations_, Op::kTypePointer, {varying_element_, kOutput, float_});
            const auto zero = NewId(), one = NewId();
            varying_default_ = NewId();
            Emit(declarations_, Op::kConstant, {float_, zero, 0});
            Emit(declarations_, Op::kConstant, {float_, one, 0x3f800000});
            Emit(declarations_, Op::kConstantComposite, {vec4_, varying_default_, zero, zero, zero, one});
        }
    }
    variable = NewId();
    varying_slots_ |= 1u << slot;
    interpolation_[slot] = interpolation;
    Emit(declarations_, Op::kVariable, {varying_ptr_, variable, storage});
    Emit(annotations_, Op::kDecorate, {variable, kLocation, slot});
    if (vertex) {
        // Even a predicated first AST must leave defined values on the untaken path.
        Emit(entry_, Op::kStore, {variable, varying_default_});
    } else if (interpolation == Interpolation::kFlat) {
        Emit(annotations_, Op::kDecorate, {variable, kFlat});
    } else if (interpolation == Interpolation::kScreenLinear) {
        Emit(annotations_, Op::kDecorate, {variable, kNoPerspective});
    }
    return variable;
}

Result<Id> Translator::Interpolant(unsigned offset) {
    if (offset % 4 || offset < 0x80 || offset >= 0x80 + 4 * kMaxwellVaryingComponents) {
        return Failf(Errc::kUnsupported, "unsupported Maxwell varying a[0x{:x}]", offset);
    }
    const auto component = (offset - 0x80) / 4;
    const auto modes = std::to_integer<unsigned>(fragment_input_map_[component / 4]);
    const auto mode = static_cast<Interpolation>((modes >> (2 * (component % 4))) & 3);
    if (mode == Interpolation::kUnused) {
        return Failf(Errc::kCorrupt, "Maxwell fragment reads undeclared varying a[0x{:x}]", offset);
    }
    const auto slot = component / 4;
    varyings_.set(component);
    Id value;
    if (mode != Interpolation::kFlat && !(vertex_output_slots_ & (1u << slot))) {
        // Fold the interpolated value, preserving the IPA numerator and multiplier below.
        folded_inputs_.set(component);
        value = Bitcast(float_, Constant(component % 4 == 3 ? 0x3f800000u : 0u));
    } else {
        if (mode == Interpolation::kFlat) flat_inputs_.set(component);
        if (varying_ids_[slot] && interpolation_[slot] != mode) {
            return Failf(Errc::kUnsupported, "mixed Maxwell interpolation modes at location {}", slot);
        }
        const auto vector = Load(vec4_, Varying(component, mode));
        value = NewId();
        Emit(body_, Op::kCompositeExtract, {float_, value, vector, component % 4});
    }
    // IPA reads the perspective numerator before optional correction by the instruction's multiplier.
    return mode == Interpolation::kPerspective ? Binary(Op::kFMul, float_, value, FragmentCoordinate(3)) : value;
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
    return physical;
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
    auto a = FloatOperand(lhs, ftz, add && (word & Field(48, 1)), add && (word & Field(46, 1)));
    const auto b = FloatOperand(rhs, ftz, word & Field(add ? 45 : 48, 1), add && (word & Field(49, 1)));
    const auto scale = (word >> 41) & 7;
    if (!add && scale) {
        // FMUL prescales A by D2, D4, D8, M8, M4 or M2.
        constexpr std::array factors{1.f, .5f, .25f, .125f, 8.f, 4.f, 2.f};
        if (scale >= factors.size()) return Fail(Errc::kUnsupported, "reserved Maxwell FMUL scale");
        const auto factor = FloatOperand(Constant(std::bit_cast<std::uint32_t>(factors[scale])));
        a = Binary(Op::kFMul, float_, a, factor);
    }
    auto result = !add && ((word >> 39) & 3) == 3 ? MultiplyFtzTowardZero(a, b) : Binary(op, float_, a, b);
    if (word & Field(50, 1)) {
        result = Saturate(result);
    }
    result = Bitcast(uint_, result);
    WriteRegister(word & 255, ftz ? FlushDenormals(result) : result);
    return {};
}

Id Translator::MultiplyFtzTowardZero(Id a, Id b) {
    // FMUL.FTZ.RZ needs a truncated 24-bit significand without changing the rounding mode of nearby FP ops.
    // FloatOperand already flushed input subnormals. Multiply the two implicit-one significands exactly.
    if (!extended_product_type_) {
        extended_product_type_ = NewId();
        Emit(declarations_, Op::kTypeStruct, {extended_product_type_, uint_, uint_});
    }
    const auto a_bits = Bitcast(uint_, a);
    const auto b_bits = Bitcast(uint_, b);
    const auto bit_op = [&](Op op, Id value, std::uint32_t literal) {
        return Binary(op, uint_, value, Constant(literal));
    };
    const auto mantissa = [&](Id bits) { return bit_op(Op::kBitwiseOr, bit_op(Op::kBitwiseAnd, bits, 0x7fffff), 0x800000); };
    const auto exponent = [&](Id bits) { return bit_op(Op::kBitwiseAnd, bit_op(Op::kShiftRightLogical, bits, 23), 255); };
    const auto a_exp = exponent(a_bits);
    const auto b_exp = exponent(b_bits);
    const auto product = NewId();
    const auto low = NewId();
    const auto high = NewId();
    const auto a_mantissa = mantissa(a_bits);
    const auto b_mantissa = mantissa(b_bits);
    Emit(body_, Op::kUMulExtended, {extended_product_type_, product, a_mantissa, b_mantissa});
    Emit(body_, Op::kCompositeExtract, {uint_, low, product, 0});
    Emit(body_, Op::kCompositeExtract, {uint_, high, product, 1});
    const auto extra = bit_op(Op::kShiftRightLogical, high, 15);
    const auto shift = bit_op(Op::kIAdd, extra, 23);
    const auto left = Binary(Op::kISub, uint_, Constant(32), shift);
    const auto fraction = Binary(Op::kBitwiseOr, uint_, Binary(Op::kShiftRightLogical, uint_, low, shift),
                                Binary(Op::kShiftLeftLogical, uint_, high, left));
    const auto biased_sum = Binary(Op::kIAdd, uint_, Binary(Op::kIAdd, uint_, a_exp, b_exp), extra);
    const auto packed = Binary(Op::kBitwiseOr, uint_, bit_op(Op::kBitwiseAnd, fraction, 0x7fffff),
                              bit_op(Op::kShiftLeftLogical, bit_op(Op::kISub, biased_sum, 127), 23));
    const auto equal = [&](Id value, std::uint32_t literal) { return Binary(Op::kIEqual, BoolType(), value, Constant(literal)); };
    const auto either = [&](Id a_test, Id b_test) { return Binary(Op::kLogicalOr, BoolType(), a_test, b_test); };
    const auto underflow = Binary(Op::kULessThanEqual, BoolType(), biased_sum, Constant(127));
    const auto overflow = Binary(Op::kULessThanEqual, BoolType(), Constant(382), biased_sum);
    const auto zero = either(underflow, either(equal(a_exp, 0), equal(b_exp, 0)));
    const auto magnitude = Select(uint_, zero, Constant(0), Select(uint_, overflow, Constant(0x7f7fffff), packed));
    const auto sign = bit_op(Op::kBitwiseAnd, Binary(Op::kBitwiseXor, uint_, a_bits, b_bits), 0x80000000);
    const auto finite = Bitcast(float_, Binary(Op::kBitwiseOr, uint_, magnitude, sign));
    // The existing float operation handles infinities and NaNs, for which RZ has no effect.
    return Select(float_, either(equal(a_exp, 255), equal(b_exp, 255)), Binary(Op::kFMul, float_, a, b), finite);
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
    const auto half_register = [&](unsigned reg, HalfInput swizzle) {
        const bool single = swizzle == HalfInput::kLow || swizzle == HalfInput::kHigh;
        if (provenance_probe_ && single && reg != kZeroRegister) {
            half_reads_[swizzle == HalfInput::kHigh][current_pc_].set(reg);
        }
        return ReadRegister(reg, single);
    };
    const auto a_swizzle = static_cast<HalfInput>((word >> 47) & 3);
    const auto a_bits = half_register(SourceA(word), a_swizzle);
    const bool rc = form == HalfForm::kFmaConstantAddend;
    const bool cr = form == HalfForm::kFmaConstantFactor;
    const bool register_form = form == HalfForm::kAddRegister || form == HalfForm::kMulRegister ||
                               form == HalfForm::kFmaRegister;
    const bool add = form == HalfForm::kAddConstant || form == HalfForm::kAddImmediate ||
                     form == HalfForm::kAddRegister;
    const bool negate_a = (add || form == HalfForm::kMulConstant) && (word & Field(43, 1));
    const bool negate_b = (register_form && (word & Field(31, 1))) || ((rc || cr || form == HalfForm::kAddConstant) && (word & Field(56, 1)));
    const bool saturate = (register_form && (word & Field(32, 1))) || ((rc || cr) && (word & Field(52, 1)));
    Id b_bits = 0, c_bits = 0;
    auto b_swizzle = HalfInput::kPacked;
    auto c_swizzle = HalfInput::kPacked;
    const bool fma = rc || cr || form == HalfForm::kFmaRegister || form == HalfForm::kFmaImmediate;
    if (rc) {
        auto bits = ReadConstantBank(word);
        if (!bits) return std::unexpected(bits.error());
        c_bits = *bits;
        c_swizzle = HalfInput::kFloat;
        b_swizzle = static_cast<HalfInput>((word >> 53) & 3);
        b_bits = half_register((word >> 39) & 255, b_swizzle);
    } else if (cr || form == HalfForm::kAddConstant || form == HalfForm::kMulConstant) {
        auto bits = ReadConstantBank(word);
        if (!bits) {
            return std::unexpected(std::move(bits.error()));
        }
        b_bits = *bits;
        b_swizzle = HalfInput::kFloat;
    } else if (register_form) {
        b_swizzle = static_cast<HalfInput>((word >> 28) & 3);
        b_bits = half_register((word >> 20) & 255, b_swizzle);
    } else {
        const auto low = static_cast<std::uint32_t>((word >> 20) & 0x3ff) << 6;
        const auto high = static_cast<std::uint32_t>(((word >> 30) & 0x1ff) | ((word >> 56) & 1) << 9) << 6;
        b_bits = Constant(low | (high << 16));
    }
    if (fma && !rc) {
        c_swizzle = static_cast<HalfInput>((word >> (form == HalfForm::kFmaRegister ? 35 : 53)) & 3);
        const unsigned reg = (word >> 39) & 255;
        c_bits = half_register(reg, c_swizzle);
    }
    if (!a_bits || !b_bits || (fma && !c_bits)) {
        return Fail(Errc::kCorrupt, "Maxwell half arithmetic reads an undefined register");
    }
    const auto lane_result = [&](unsigned lane) {
        const auto operand = [&](Id bits, HalfInput input, bool negate) {
            const auto value = HalfOperand(bits, input, lane);
            if (!negate) return value;
            const auto result = NewId();
            Emit(body_, Op::kFNegate, {float_, result, value});
            return result;
        };
        const auto a = operand(a_bits, a_swizzle, negate_a);
        const auto b = operand(b_bits, b_swizzle, negate_b);
        const auto value = fma ? Ext(Glsl::kFma, float_, {a, b, operand(c_bits, c_swizzle, (cr || form == HalfForm::kFmaImmediate) && (word & Field(51, 1)))}) :
                                Binary(add ? Op::kFAdd : Op::kFMul, float_, a, b);
        return saturate ? Saturate(value) : value;
    };
    if (output == 1) {
        WriteRegister(destination, Bitcast(uint_, lane_result(0)));
        return {};
    }
    const auto zero = FloatOperand(Constant(0));
    const auto low = output == 3 ? zero : lane_result(0);
    const auto high = output == 2 ? zero : lane_result(1);
    const auto pair = NewId();
    Emit(body_, Op::kCompositeConstruct, {vec2_, pair, low, high});
    auto bits = Ext(Glsl::kPackHalf2, uint_, {pair});
    if (output >= 2) {
        if (provenance_probe_) half_writes_[current_pc_] = output - 2;
        if (const auto previous = ReadRegister(destination, true)) {
            const auto preserve = Constant(output == 2 ? 0xffff0000 : 0xffff);
            bits = Binary(Op::kBitwiseOr, uint_, Binary(Op::kBitwiseAnd, uint_, previous, preserve), bits);
        }
    }
    WriteRegister(destination, bits);
    return {};
}

Status Translator::SpecialFunction(std::uint64_t word) {
    const auto op = (word >> 20) & 15;
    const auto bits = ReadRegister((word >> 8) & 255, op <= 2);
    if (!bits) {
        return Fail(Errc::kCorrupt, "Maxwell MUFU reads an undefined register");
    }
    const auto input = FloatOperand(bits, false, word & Field(48, 1), word & Field(46, 1));
    Id value;
    switch (op) {
        case 0: value = Ext(Glsl::kCos, float_, {input}); break;
        case 1: value = Ext(Glsl::kSin, float_, {input}); break;
        case 2: value = Ext(Glsl::kExp2, float_, {input}); break;
        case 3: value = Ext(Glsl::kLog2, float_, {input}); break;
        case 4: value = Binary(Op::kFDiv, float_, FloatOperand(Constant(0x3f800000)), input); break;
        case 5: value = Ext(Glsl::kInverseSqrt, float_, {input}); break;
        case 8: value = Ext(Glsl::kSqrt, float_, {input}); break;
        default: return Failf(Errc::kUnsupported, "unsupported Maxwell MUFU function {}", op);
    }
    WriteRegister(word & 255, Bitcast(uint_, word & Field(50, 1) ? Saturate(value) : value));
    return {};
}

Id Translator::LaneId() {
    if (!lane_input_) {
        const auto ptr = NewId();
        lane_input_ = NewId();
        Emit(declarations_, Op::kTypePointer, {ptr, kInput, uint_});
        Emit(declarations_, Op::kVariable, {ptr, lane_input_, kInput});
        Emit(annotations_, Op::kDecorate, {lane_input_, kBuiltIn, 41});  // SubgroupLocalInvocationId
        Emit(annotations_, Op::kDecorate, {lane_input_, kFlat});
    }
    return Load(uint_, lane_input_);
}

Id Translator::ComputeBuiltin(unsigned index, unsigned component) {
    constexpr std::array builtins{27u, 26u, 24u};  // LocalInvocationId, WorkgroupId, NumWorkgroups
    if (!uint3_) {
        uint3_ = NewId();
        Emit(declarations_, Op::kTypeVector, {uint3_, uint_, 3});
    }
    auto& input = compute_inputs_[index];
    if (!input) {
        const auto ptr = NewId();
        input = NewId();
        Emit(declarations_, Op::kTypePointer, {ptr, kInput, uint3_});
        Emit(declarations_, Op::kVariable, {ptr, input, kInput});
        Emit(annotations_, Op::kDecorate, {input, kBuiltIn, builtins[index]});
    }
    const auto value = Load(uint3_, input);
    const auto result = NewId();
    Emit(body_, Op::kCompositeExtract, {uint_, result, value, component});
    return result;
}

Result<Id> Translator::StorageImage(unsigned slot) {
    unsigned format;
    switch (image_formats_[slot]) {
        case MaxwellImageFormat::kRgba32Float: format = 1; break;
        case MaxwellImageFormat::kR32Float: format = 3; break;
        case MaxwellImageFormat::kRgba8Unorm: format = 4; break;
        case MaxwellImageFormat::kR8Unorm: format = 15; extended_image_formats_ = true; break;
        default: return Failf(Errc::kUnsupported, "Maxwell storage image slot {} has no supported binding", slot);
    }
    auto& variable = image_vars_[slot];
    if (!variable.variable) {
        for (unsigned i = 0; i < image_vars_.size(); ++i) {
            if (i != slot && image_formats_[i] == image_formats_[slot] && image_vars_[i].type) {
                variable.type = image_vars_[i].type;
                variable.pointer_type = image_vars_[i].pointer_type;
                break;
            }
        }
        if (!variable.type) {
            variable.type = NewId();
            variable.pointer_type = NewId();
            Emit(declarations_, Op::kTypeImage, {variable.type, float_, 1, 0, 0, 0, 2, format});
            Emit(declarations_, Op::kTypePointer, {variable.pointer_type, kUniformConstant, variable.type});
        }
        variable.variable = NewId();
        Emit(declarations_, Op::kVariable, {variable.pointer_type, variable.variable, kUniformConstant});
        Emit(annotations_, Op::kDecorate, {variable.variable, kDescriptorSet, 0});
        Emit(annotations_, Op::kDecorate, {variable.variable, kBinding, kMaxwellStorageImageBinding + slot});
    }
    return Load(variable.type, variable.variable);
}

Id Translator::ImageSize(Id image) {
    if (!uint2_) {
        uint2_ = NewId();
        Emit(declarations_, Op::kTypeVector, {uint2_, uint_, 2});
    }
    const auto size = NewId();
    Emit(body_, Op::kImageQuerySize, {uint2_, size, image});
    return size;
}

Id Translator::CubeSampler(unsigned slot) {
    if (!cube_pointer_) {
        cube_type_ = NewId();
        cube_sampled_type_ = NewId();
        cube_pointer_ = NewId();
        Emit(declarations_, Op::kTypeImage, {cube_type_, float_, 3, 0, 0, 0, 1, 0});
        Emit(declarations_, Op::kTypeSampledImage, {cube_sampled_type_, cube_type_});
        Emit(declarations_, Op::kTypePointer, {cube_pointer_, kUniformConstant, cube_sampled_type_});
    }
    auto& variable = cube_vars_[slot];
    if (!variable) {
        variable = NewId();
        Emit(declarations_, Op::kVariable, {cube_pointer_, variable, kUniformConstant});
        Emit(annotations_, Op::kDecorate, {variable, kDescriptorSet, compute_ ? 0u : 1u});
        const unsigned base = compute_ ? kMaxwellSampledImageBinding : static_cast<unsigned>(stage_) * kMaxwellSampledSlots;
        Emit(annotations_, Op::kDecorate, {variable, kBinding, base + slot});
    }
    cubes_.set(slot);
    return Load(cube_sampled_type_, variable);
}

Status Translator::SampleShadow(std::uint64_t word) {
    const auto handle = static_cast<unsigned>((word >> 36) & 0x1fff) * 4;
    const auto src = SourceA(word);
    if (src >= 253 || handle < kSampledHandleBase || handle >= kSampledHandleBase + 8 * kMaxwellSampledSlots ||
        handle % 8) {
        return Fail(Errc::kUnsupported, "invalid Maxwell array shadow operands");
    }
    const auto slot = (handle - kSampledHandleBase) / 8;
    const auto index = ReadRegister(src);
    const auto x = ReadRegister(src + 1);
    const auto y = ReadRegister(src + 2);
    const auto reference = ReadRegister((word >> 20) & 255);
    if (!index || !x || !y || !reference) {
        return Fail(Errc::kCorrupt, "Maxwell array shadow sample reads undefined operands");
    }
    if (!depth_pointer_) {
        const auto image = NewId();
        depth_sampled_type_ = NewId();
        depth_pointer_ = NewId();
        Emit(declarations_, Op::kTypeImage, {image, float_, 1, 1, 1, 0, 1, 0});
        Emit(declarations_, Op::kTypeSampledImage, {depth_sampled_type_, image});
        Emit(declarations_, Op::kTypePointer, {depth_pointer_, kUniformConstant, depth_sampled_type_});
    }
    auto& variable = depth_vars_[slot];
    if (!variable) {
        variable = NewId();
        Emit(declarations_, Op::kVariable, {depth_pointer_, variable, kUniformConstant});
        Emit(annotations_, Op::kDecorate, {variable, kDescriptorSet, 1});
        Emit(annotations_, Op::kDecorate, {variable, kBinding, static_cast<unsigned>(kMaxwellSampledSlots + slot)});
    }
    depth_slots_.set(slot);
    if (!float3_) {
        float3_ = NewId();
        Emit(declarations_, Op::kTypeVector, {float3_, float_, 3});
    }
    const auto layer = Binary(Op::kBitwiseAnd, uint_, index, Constant(65535));
    const auto z = NewId(), coord = NewId(), result = NewId();
    Emit(body_, Op::kConvertUToF, {float_, z, layer});
    Emit(body_, Op::kCompositeConstruct, {float3_, coord, FloatOperand(x), FloatOperand(y), z});
    Emit(body_, Op::kImageSampleDrefImplicitLod,
         {float_, result, Load(depth_sampled_type_, variable), coord, FloatOperand(reference)});
    WriteRegister(Destination(word), Bitcast(uint_, result));
    return {};
}

Id Translator::ColorSampler(unsigned slot, bool arrayed, bool volume) {
    const bool stencil = stencil_slots_[slot];
    auto& type = volume ? color_volume_ : arrayed ? color_array_ : stencil ? stencil_2d_ : color_2d_;
    if (stencil && !uint4_) {
        uint4_ = NewId();
        Emit(declarations_, Op::kTypeVector, {uint4_, uint_, 4});
    }
    if (!type.pointer) {
        const auto image = type.image = NewId();
        type.sampled = NewId();
        type.pointer = NewId();
        Emit(declarations_, Op::kTypeImage, {image, stencil ? uint_ : float_, volume ? 2u : 1u, 0, arrayed ? 1u : 0u, 0, 1, 0});
        Emit(declarations_, Op::kTypeSampledImage, {type.sampled, image});
        Emit(declarations_, Op::kTypePointer, {type.pointer, kUniformConstant, type.sampled});
    }
    auto& variable = type.variables[slot];
    if (!variable) {
        variable = NewId();
        Emit(declarations_, Op::kVariable, {type.pointer, variable, kUniformConstant});
        Emit(annotations_, Op::kDecorate, {variable, kDescriptorSet, compute_ ? 0u : 1u});
        const unsigned base = compute_ ? kMaxwellSampledImageBinding : static_cast<unsigned>(stage_) * kMaxwellSampledSlots;
        Emit(annotations_, Op::kDecorate, {variable, kBinding, base + slot});
    }
    (volume ? volumes_ : arrayed ? sampled_arrays_ : sampled_2d_).set(slot);
    return Load(type.sampled, variable);
}

Status Translator::GatherOrLod(std::uint64_t word, bool scalar, bool query) {
    const auto handle = static_cast<unsigned>((word >> 36) & 0x1fff) * 4;
    const auto a = SourceA(word);
    const auto first = Destination(word);
    const auto second = static_cast<unsigned>((word >> 28) & 255);
    const unsigned mask = scalar ? 15 : (word >> 31) & 15;
    if (stage_ != ShaderStage::kFragment || handle < kSampledHandleBase ||
        handle >= kSampledHandleBase + 8 * kMaxwellSampledSlots || handle % 8 ||
        !mask || (scalar ? (first >= 254 || second >= 254) : (a >= 254 || first + std::popcount(mask) > 256))) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell gather or LOD query");
    }
    const auto x = ReadRegister(a);
    const auto y = ReadRegister(scalar ? (word >> 20) & 255 : a + 1);
    if (!x || !y) return Fail(Errc::kCorrupt, "undefined Maxwell gather or LOD coordinate");
    const auto slot = (handle - kSampledHandleBase) / 8;
    const bool integer = !query && stencil_slots_[slot];
    const auto sampler = ColorSampler(slot);
    const auto coord = NewId(), result = NewId();
    Emit(body_, Op::kCompositeConstruct, {vec2_, coord, FloatOperand(x), FloatOperand(y)});
    if (query) {
        image_query_ = true;
        Emit(body_, Op::kImageQueryLod, {vec2_, result, sampler, coord});
    } else {
        const auto component = (word >> (scalar ? 52 : 56)) & 3;
        Emit(body_, Op::kImageGather, {integer ? uint4_ : vec4_, result, sampler, coord, Constant(component)});
    }
    unsigned next = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(mask & (1u << i))) continue;
        const auto value = NewId();
        Emit(body_, Op::kCompositeExtract, {integer ? uint_ : float_, value, result, i});
        Id bits;
        if (query) {
            // TMML.LOD returns a signed fixed point value with eight fractional bits.
            const auto scaled = Binary(Op::kFMul, float_, value, FloatOperand(Constant(0x43800000)));
            const auto fixed = NewId();
            Emit(body_, Op::kConvertFToS, {int_, fixed, scaled});
            bits = Bitcast(uint_, fixed);
        } else {
            bits = integer ? value : Bitcast(uint_, value);
        }
        WriteRegister(scalar && next >= 2 ? second + next - 2 : first + next, bits);
        ++next;
    }
    return {};
}

Status Translator::Sample2D(std::uint64_t word, bool scalar) {
    const auto handle = static_cast<unsigned>((word >> 36) & 0x1fff) * 4;
    const auto mode = static_cast<unsigned>((word >> (scalar ? 53 : 55)) & (scalar ? 15 : 7));
    const auto dst = Destination(word);
    const auto src = SourceA(word);
    const auto second = static_cast<unsigned>((word >> 28) & 255);
    const auto b = static_cast<unsigned>((word >> 20) & 255);
    unsigned mask = (word >> 31) & 15;
    const bool fetch = scalar && (word & Field(57, 1));
    const bool scalar_lod = scalar && !fetch && mode == 3;
    const bool arrayed = scalar && mode == 7 && stage_ == ShaderStage::kFragment && !compute_;
    const bool bias = !scalar && mode == 2 && stage_ == ShaderStage::kFragment;
    if (scalar) {
        constexpr std::array single{1u, 2u, 4u, 8u, 3u, 9u, 10u, 12u};
        constexpr std::array dual{7u, 11u, 13u, 14u, 15u, 0u, 0u, 0u};
        const auto channels = (word >> 50) & 7;
        mask = (second == 255 ? single : dual)[channels];
        if ((fetch ? mode != 2 : (mode != 1 && mode != 2 && !scalar_lod && !arrayed)) || ((arrayed || scalar_lod) && src >= 254) || !(word & Field(59, 1)) || !mask ||
            (std::popcount(mask) >= 2 && dst >= 254) || (mask == 15 && second >= 254)) {
            return Fail(Errc::kUnsupported, "Maxwell texture instruction TEXS has unsupported 2D modifiers");
        }
    } else if (((word >> 28) & 7) != 2 || (!bias && mode != 0 && mode != 1 && mode != 3) ||
               (word & Field(50, 1)) || !mask || src >= 254 ||
               dst + std::popcount(mask) > 256) {
        return Fail(Errc::kUnsupported, "Maxwell texture instruction TEX has unsupported 2D modifiers");
    }
    if (handle < kSampledHandleBase || handle >= kSampledHandleBase + 8 * kMaxwellSampledSlots || handle % 8) {
        return Fail(Errc::kUnsupported, "Maxwell texture instruction has unsupported sampled handle");
    }
    const auto slot = (handle - kSampledHandleBase) / 8;
    // TEXS.2D_ARRAY takes the layer in A.lo16, U in A+1 and V in B.
    const auto index = arrayed ? ReadRegister(src) : Constant(0);
    const auto x = ReadRegister(src + unsigned(arrayed));
    const auto y = ReadRegister(scalar && !scalar_lod ? b : src + 1);
    const auto lod = scalar_lod || (!scalar && (mode == 3 || bias)) ? ReadRegister(b) : Constant(0);
    if (!index || !x || !y || !lod) {
        return Fail(Errc::kCorrupt, "Maxwell TEX reads an undefined coordinate or level");
    }
    Id offset = 0, dynamic_offset = 0;
    if (!scalar && (word & Field(54, 1))) {
        // TEX.AOFFI packs signed four-bit X and Y offsets in the low byte.
        // SPIR-V sampling requires ConstOffset, so reject dynamic sources.
        if (mode == 3 || bias) return Fail(Errc::kUnsupported, "Maxwell TEX with level or bias and AOFFI is unsupported");
        const auto packed = b == kZeroRegister ? std::optional<std::uint32_t>{0} : literals_[b];
        if (!packed && mode != 1) return Fail(Errc::kUnsupported, "dynamic Maxwell TEX.AOFFI needs level zero");
        if (!int2_) {
            int2_ = NewId();
            Emit(declarations_, Op::kTypeVector, {int2_, int_, 2});
        }
        if (packed) {
            const auto component = [&](unsigned shift) {
                const auto id = NewId();
                Emit(declarations_, Op::kConstant, {int_, id, static_cast<unsigned>(SignedField(*packed, shift, 4))});
                return id;
            };
            offset = NewId();
            Emit(declarations_, Op::kConstantComposite, {int2_, offset, component(0), component(4)});
        } else {
            dynamic_offset = ReadRegister(b);
            if (!dynamic_offset) return Fail(Errc::kCorrupt, "undefined Maxwell TEX offset");
        }
    }
    const bool stencil = stencil_slots_[slot];
    if (stencil && arrayed) return Fail(Errc::kUnsupported, "arrayed stencil sampler");
    const auto sampled = ColorSampler(slot, arrayed);
    const auto image_type = stencil ? stencil_2d_.image : color_2d_.image;
    const auto result_type = stencil ? uint4_ : vec4_;
    auto coord = NewId();
    if (fetch) {
        if (!uint2_) {
            uint2_ = NewId();
            Emit(declarations_, Op::kTypeVector, {uint2_, uint_, 2});
        }
        Emit(body_, Op::kCompositeConstruct, {uint2_, coord, x, y});
    } else if (arrayed) {
        if (!float3_) {
            float3_ = NewId();
            Emit(declarations_, Op::kTypeVector, {float3_, float_, 3});
        }
        const auto layer = Binary(Op::kBitwiseAnd, uint_, index, Constant(65535));
        const auto z = NewId();
        Emit(body_, Op::kConvertUToF, {float_, z, layer});
        Emit(body_, Op::kCompositeConstruct, {float3_, coord, FloatOperand(x), FloatOperand(y), z});
    } else {
        Emit(body_, Op::kCompositeConstruct, {vec2_, coord, FloatOperand(x), FloatOperand(y)});
    }
    // Vulkan sampling only accepts constant offsets. At explicit level
    // zero an integer texel displacement is an exact UV shift by offset/size.
    if (dynamic_offset) {
        image_query_ = true;
        const auto image = NewId(), size = NewId(), dimensions = NewId();
        Emit(body_, Op::kImage, {image_type, image, sampled});
        Emit(body_, Op::kImageQuerySizeLod, {int2_, size, image, Constant(0)});
        Emit(body_, Op::kConvertSToF, {vec2_, dimensions, size});
        const auto delta = [&](unsigned shift) {
            const auto part = NewId(), value = NewId();
            Emit(body_, Op::kBitFieldSExtract, {int_, part, Bitcast(int_, dynamic_offset), Constant(shift), Constant(4)});
            Emit(body_, Op::kConvertSToF, {float_, value, part});
            return value;
        };
        const auto texels = NewId();
        Emit(body_, Op::kCompositeConstruct, {vec2_, texels, delta(0), delta(4)});
        coord = Binary(Op::kFAdd, vec2_, coord, Binary(Op::kFDiv, vec2_, texels, dimensions));
    }
    const auto result = NewId();
    const bool implicit = arrayed || bias || (mode == (scalar ? 1u : 0u) && stage_ == ShaderStage::kFragment);
    Words operands{result_type, result, sampled, coord};
    if (bias) operands.push_back(1u); // Bias
    else if (!implicit || offset) operands.push_back((implicit ? 0u : 2u) | (offset ? 8u : 0u)); // Lod, ConstOffset
    if (!implicit || bias) operands.push_back(FloatOperand(lod));
    if (offset) operands.push_back(offset);
    if (fetch) {
        const auto image = NewId();
        Emit(body_, Op::kImage, {image_type, image, sampled});
        Emit(body_, Op::kImageFetch, {result_type, result, image, coord, 2, Constant(0)});
    } else {
        Emit(body_, implicit ? Op::kImageSampleImplicitLod : Op::kImageSampleExplicitLod, operands);
    }
    unsigned next = 0;
    for (unsigned channel = 0; channel < 4; ++channel) {
        if (mask & (1u << channel)) {
            const auto value = NewId();
            Emit(body_, Op::kCompositeExtract, {stencil ? uint_ : float_, value, result, channel});
            WriteRegister(scalar && next >= 2 ? second + next - 2 : dst + next, stencil ? value : Bitcast(uint_, value));
            ++next;
        }
    }
    return {};
}

Status Translator::SampleThreeCoordinates(std::uint64_t word, bool scalar) {
    const auto handle = static_cast<unsigned>((word >> 36) & 0x1fff) * 4;
    const auto a = SourceA(word);
    const auto b = static_cast<unsigned>((word >> 20) & 255);
    const auto first = Destination(word);
    const auto second = static_cast<unsigned>((word >> 28) & 255);
    const auto form = static_cast<unsigned>((word >> 53) & 15);
    const auto regular_mode = static_cast<unsigned>((word >> 55) & 7);
    const auto mask = static_cast<unsigned>((word >> 31) & 15);
    const auto channels = (word >> 50) & 7;
    const bool volume = compute_ && scalar && form == 10;
    const bool valid_scalar = (volume || form == 12 || form == 13) && (word & Field(59, 1)) &&
                              (channels == 0 || channels == 4) && first < 254 && (!channels || second < 254);
    const bool valid_regular = ((word >> 28) & 7) == 6 && (regular_mode == 0 || regular_mode == 1 || regular_mode == 2) &&
        !((word >> 50) & 1) && !((word >> 54) & 1) && !((word >> 58) & 1) && mask &&
        first + std::popcount(mask) <= 256;
    if ((scalar ? !valid_scalar : !valid_regular) || a >= 254 || b == 255 ||
        handle < kSampledHandleBase || handle >= kSampledHandleBase + 8 * kMaxwellSampledSlots || handle % 8) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell cube or volume sample form or texture slot");
    }
    const bool explicit_lod = scalar ? form == 13 : regular_mode == 2;
    const auto z_reg = scalar ? b : a + 2;
    const auto x = ReadRegister(a);
    const auto y = ReadRegister(a + 1);
    const auto z = ReadRegister(z_reg);
    const auto level = explicit_lod ? ReadRegister(scalar ? b + 1 : b) : Constant(0);
    if (!x || !y || !z || !level) {
        return Fail(Errc::kCorrupt, "Maxwell cube sample reads an undefined coordinate or level");
    }
    if (!float3_) {
        float3_ = NewId();
        Emit(declarations_, Op::kTypeVector, {float3_, float_, 3});
    }
    const auto slot = (handle - kSampledHandleBase) / 8;
    const auto sampled = volume ? ColorSampler(slot, false, true) : CubeSampler(slot);
    const auto coord = NewId();
    Emit(body_, Op::kCompositeConstruct, {float3_, coord, FloatOperand(x), FloatOperand(y), FloatOperand(z)});
    const auto result = NewId();
    Emit(body_, Op::kImageSampleExplicitLod, {vec4_, result, sampled, coord, 2, FloatOperand(level)});
    unsigned next = first;
    for (unsigned i = 0; i < 4; ++i) {
        if (scalar ? (channels || i < (second == 255 ? 1u : 3u)) : (mask & (1u << i))) {
            const auto channel = NewId();
            Emit(body_, Op::kCompositeExtract, {float_, channel, result, i});
            WriteRegister(scalar && i >= 2 ? second + i - 2 : next++, Bitcast(uint_, channel));
        }
    }
    return {};
}

Status Translator::QuerySurface(std::uint64_t word) {
    constexpr unsigned first_handle_word = kImageHandleBase / 4;
    const auto handle_word = static_cast<unsigned>((word >> 36) & 0x1fff);
    const auto mask = static_cast<unsigned>((word >> 31) & 15);
    const auto first = static_cast<unsigned>(word & 255);
    const bool surface = compute_ && handle_word >= first_handle_word && handle_word < first_handle_word + 2 * kMaxwellImageSlots;
    const bool sample = handle_word >= kSampledHandleBase / 4 &&
                        handle_word < kSampledHandleBase / 4 + 2 * kMaxwellSampledSlots;
    if (!Matches(word, UINT64_C(0xdf48000000470000), kDestination | kSourceA | Field(31, 4) | Field(36, 13)) ||
        (!surface && !sample) || handle_word % 2 || mask == 0 || (mask > 3 && (surface || mask != 8)) ||
        first + std::popcount(mask) > 256) {
        return Fail(Errc::kUnsupported, "Maxwell texture instruction TXQ has unsupported dimensions query");
    }
    const auto lod = ReadRegister(SourceA(word));
    if (!lod) {
        return Fail(Errc::kCorrupt, "Maxwell image query reads an undefined level");
    }
    Id size, valid;
    if (surface) {
        const auto slot = (handle_word - first_handle_word) / 2;
        const auto image = StorageImage(slot);
        if (!image) {
            return std::unexpected(image.error());
        }
        image_access_[slot].query = true;
        valid = Binary(Op::kIEqual, BoolType(), lod, Constant(0));
        size = ImageSize(*image);
    } else {
        const auto slot = (handle_word - kSampledHandleBase / 4) / 2;
        const bool cube = compute_ ? !fetch_hints_[slot] : cube_hints_[slot];
        const auto sampler = cube ? CubeSampler(slot) : ColorSampler(slot);
        const auto image = NewId();
        image_query_ = true;
        Emit(body_, Op::kImage, {cube ? cube_type_ : stencil_slots_[slot] ? stencil_2d_.image : color_2d_.image, image, sampler});
        const auto levels = NewId();
        Emit(body_, Op::kImageQueryLevels, {uint_, levels, image});
        if (mask == 8) {
            WriteRegister(first, levels);
            return {};
        }
        valid = Binary(Op::kULessThan, BoolType(), lod, levels);
        if (!uint2_) {
            uint2_ = NewId();
            Emit(declarations_, Op::kTypeVector, {uint2_, uint_, 2});
        }
        size = NewId();
        Emit(body_, Op::kImageQuerySizeLod, {uint2_, size, image, Select(uint_, valid, lod, Constant(0))});
    }
    unsigned next = first;
    for (unsigned i = 0; i < 2; ++i) {
        if (mask & (1u << i)) {
            const auto component = NewId();
            Emit(body_, Op::kCompositeExtract, {uint_, component, size, i});
            WriteRegister(next++, Select(uint_, valid, component, Constant(0)));
        }
    }
    return {};
}

Status Translator::SurfaceAccess(std::uint64_t word, bool write) {
    const auto handle = (word >> 39) & 255;
    const auto first = static_cast<unsigned>(word & 255);
    const auto coord = SourceA(word);
    const auto mask = static_cast<unsigned>((word >> 20) & 15);
    constexpr auto surface_operands = kDestination | kSourceA | Field(20, 4) | Field(39, 8);
    const auto encoding = write ? UINT64_C(0xeb20000600070000) : UINT64_C(0xeb00000600070000);
    if (!Matches(word, encoding, surface_operands) || coord + 1 >= kZeroRegister || !mask ||
        first + std::popcount(mask) > kZeroRegister + 1 || handle >= kZeroRegister || !image_handles_[handle]) {
        return Fail(Errc::kUnsupported, "expected a 2D pixel surface operation with a local NVN image handle");
    }
    const auto slot = *image_handles_[handle];
    const auto format = image_formats_[slot];
    const unsigned channels = format == MaxwellImageFormat::kR32Float || format == MaxwellImageFormat::kR8Unorm ? 1 : 4;
    if (write && (mask & ((1u << channels) - 1)) != ((1u << channels) - 1)) {
        return Failf(Errc::kUnsupported, "Maxwell storage image slot {} uses a partial component store", slot);
    }
    const auto storage = StorageImage(slot);
    if (!storage) {
        return std::unexpected(storage.error());
    }
    const auto image = *storage;
    if (write) {
        image_access_[slot].write = true;
    } else {
        image_access_[slot].read = true;
    }
    const auto x = ReadRegister(coord);
    const auto y = ReadRegister(coord + 1);
    if (!x || !y) {
        return Fail(Errc::kCorrupt, "Maxwell surface coordinates read undefined registers");
    }
    const auto size = ImageSize(image);
    const auto xy = NewId();
    const auto width = NewId();
    const auto height = NewId();
    Emit(body_, Op::kCompositeConstruct, {uint2_, xy, x, y});
    Emit(body_, Op::kCompositeExtract, {uint_, width, size, 0});
    Emit(body_, Op::kCompositeExtract, {uint_, height, size, 1});
    const auto in_x = Binary(Op::kULessThan, BoolType(), x, width);
    const auto in_y = Binary(Op::kULessThan, BoolType(), y, height);
    const auto inside = Binary(Op::kLogicalAnd, BoolType(), in_x, in_y);
    if (write) {
        Words vector{vec4_, NewId()};
        const auto texel = vector.back();
        unsigned next = first;
        for (unsigned i = 0; i < 4; ++i) {
            const auto bits = (mask & (1u << i)) ? ReadRegister(next++) : Constant(0);
            if (!bits) {
                return Fail(Errc::kCorrupt, "Maxwell surface store reads an undefined register");
            }
            vector.push_back(Bitcast(float_, bits));
        }
        Emit(body_, Op::kCompositeConstruct, vector);
        const auto merge = BeginIf(inside);
        Emit(body_, Op::kImageWrite, {image, xy, texel});
        EndIf(merge);
        return {};
    }
    const auto hit = NewId();
    const auto miss = NewId();
    const auto merge = NewId();
    const auto loaded = NewId();
    const auto texel = NewId();
    const auto zero = NewId();
    const auto zero_vec = NewId();
    Emit(declarations_, Op::kConstant, {float_, zero, 0});
    Emit(declarations_, Op::kConstantComposite, {vec4_, zero_vec, zero, zero, zero, zero});
    Emit(body_, Op::kSelectionMerge, {merge, 0});
    Emit(body_, Op::kBranchConditional, {inside, hit, miss});
    Emit(body_, Op::kLabel, {hit});
    Emit(body_, Op::kImageRead, {vec4_, loaded, image, xy});
    Emit(body_, Op::kBranch, {merge});
    Emit(body_, Op::kLabel, {miss});
    Emit(body_, Op::kBranch, {merge});
    Emit(body_, Op::kLabel, {merge});
    Emit(body_, Op::kPhi, {vec4_, texel, loaded, hit, zero_vec, miss});
    unsigned next = first;
    for (unsigned i = 0; i < 4; ++i) {
        if (mask & (1u << i)) {
            const auto value = NewId();
            Emit(body_, Op::kCompositeExtract, {float_, value, texel, i});
            WriteRegister(next++, Bitcast(uint_, value));
        }
    }
    return {};
}

Status Translator::SharedAccess(std::uint64_t word, bool write) {
    constexpr auto operands = kDestination | kSourceA | Field(20, 24) | Field(48, 3);
    const auto encoding = write ? UINT64_C(0xef58000000070000) : UINT64_C(0xef48000000070000);
    const auto width = static_cast<unsigned>((word >> 48) & 7);
    const auto first = static_cast<unsigned>(word & 255);
    if (!Matches(word, encoding, operands) || width < 4 || width > 6 ||
        first + (1u << (width - 4)) > kZeroRegister + 1 || compute_->shared_bytes == 0) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell shared-memory size or access modifiers");
    }
    const auto base = ReadRegister(SourceA(word));
    if (!base) {
        return Fail(Errc::kCorrupt, "Maxwell shared-memory access reads an undefined address");
    }
    if (!shared_) {
        const auto array = NewId();
        const auto ptr = NewId();
        shared_word_ptr_ = NewId();
        shared_ = NewId();
        Emit(declarations_, Op::kTypeArray, {array, uint_, Constant(compute_->shared_bytes / 4)});
        Emit(declarations_, Op::kTypePointer, {ptr, kWorkgroup, array});
        Emit(declarations_, Op::kTypePointer, {shared_word_ptr_, kWorkgroup, uint_});
        Emit(declarations_, Op::kVariable, {ptr, shared_, kWorkgroup});
    }
    const auto immediate = static_cast<std::uint32_t>((word >> 20) & 0xffffff) |
                           ((word & Field(43, 1)) ? 0xff000000u : 0);
    const auto byte_addr = Binary(Op::kIAdd, uint_, base, Constant(immediate));
    const auto index = Binary(Op::kShiftRightLogical, uint_, byte_addr, Constant(2));
    for (unsigned i = 0; i < (1u << (width - 4)); ++i) {
        const auto pointer = NewId();
        const auto offset = Binary(Op::kIAdd, uint_, index, Constant(i));
        Emit(body_, Op::kAccessChain, {shared_word_ptr_, pointer, shared_, offset});
        if (write) {
            const auto value = ReadRegister(first + i);
            if (!value) {
                return Fail(Errc::kCorrupt, "Maxwell shared-memory store reads an undefined register");
            }
            Emit(body_, Op::kStore, {pointer, value});
        } else {
            WriteRegister(first + i, Load(uint_, pointer));
        }
    }
    return {};
}

Status Translator::Compare(std::uint64_t word, bool floating) {
    const auto form = static_cast<unsigned>(word >> 56) & 0xfe;
    const auto mode = static_cast<unsigned>((word >> 45) & 3);
    const auto compare = static_cast<unsigned>((word >> 48) & (floating ? 15 : 7));
    const auto input_predicate = static_cast<unsigned>((word >> 39) & 15);
    const bool imm = form == 0x36;
    const bool cbuf = (word >> 60) == 4;
    const bool ftz = floating && (word & Field(47, 1));
    const bool is_signed = !floating && (word & Field(48, 1));
    const auto modifiers = floating ? Field(43, 2) | Field(6, 2) | Field(47, 1) | Field(48, 4)
                                    : Field(48, 4);
    auto encoding = floating ? (imm ? UINT64_C(0x36b0000000070000) : UINT64_C(0x5bb0000000070000)) :
                    imm ? UINT64_C(0x3660000000070000) : UINT64_C(0x5b60000000070000);
    if (cbuf) {
        encoding ^= Field(60, 1);
    }
    if (mode == 3 || !Matches(word, encoding, Field(0, 6) | kSourceA | Field(39, 4) | Field(45, 2) |
                               modifiers | (cbuf ? kCbufOperand : imm ? kImmediate : kSourceB))) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell compare modifiers");
    }
    const auto a = ReadRegister(SourceA(word));
    const auto immediate = static_cast<std::uint32_t>(((word >> 20) & 0x7ffffu) |
                           ((word & Field(56, 1)) ? 0xfff80000u : 0));
    const auto rhs = cbuf ? ReadConstantBank(word) :
        Result<Id>{imm ? Constant(floating ? immediate << 12 : immediate) : ReadRegister((word >> 20) & 255)};
    if (!rhs) {
        return std::unexpected(rhs.error());
    }
    const auto b = *rhs;
    if (!a || !b) {
        return Fail(Errc::kCorrupt, "Maxwell compare reads an undefined register");
    }
    Id result;
    if (floating) {
        constexpr std::array ordered{184u, 180u, 188u, 186u, 182u, 190u};
        const auto x = FloatOperand(a, ftz, (word >> 43) & 1, (word >> 7) & 1);
        const auto y = FloatOperand(b, ftz, (word >> 6) & 1, (word >> 44) & 1);
        if (compare == 0 || compare == 15) {
            result = Binary(Op::kIEqual, BoolType(), Constant(0), Constant(compare == 0));
        } else if (compare == 7 || compare == 8) {
            const auto xnan = NewId(), ynan = NewId();
            Emit(body_, Op::kIsNan, {BoolType(), xnan, x});
            Emit(body_, Op::kIsNan, {BoolType(), ynan, y});
            result = Binary(Op::kLogicalOr, BoolType(), xnan, ynan);
            if (compare == 7) {
                const auto ordered_result = NewId();
                Emit(body_, Op::kLogicalNot, {BoolType(), ordered_result, result});
                result = ordered_result;
            }
        } else {
            const auto op = ordered[(compare & 7) - 1] + (compare >> 3);
            result = Binary(static_cast<Op>(op), BoolType(), x, y);
        }
    } else {
        const auto code = (word >> 49) & 7;
        constexpr std::array unsigned_ops{0u, 176u, 170u, 178u, 172u, 171u, 174u, 0u};
        auto op = unsigned_ops[code];
        if (is_signed && op >= 172) {
            ++op;
        }
        if (op) {
            result = Binary(static_cast<Op>(op), BoolType(), is_signed ? Bitcast(int_, a) : a,
                            is_signed ? Bitcast(int_, b) : b);
        } else {
            result = Binary(Op::kIEqual, BoolType(), Constant(0), Constant(code == 0));
        }
    }
    const auto condition = PredicateValue(input_predicate);
    constexpr std::array combine{Op::kLogicalAnd, Op::kLogicalOr, Op::kLogicalNotEqual};
    WritePredicate((word >> 3) & 7, Binary(combine[mode], BoolType(), result, condition));
    const auto inverse = NewId();
    Emit(body_, Op::kLogicalNot, {BoolType(), inverse, result});
    WritePredicate(word & 7, Binary(combine[mode], BoolType(), inverse, condition));
    return {};
}

Status Translator::ShiftFunnelLeft(std::uint64_t word) {
    constexpr auto operands = kDestination | kSourceA | Field(20, 6) | Field(39, 8) | Field(50, 1);
    if (!Matches(word, UINT64_C(0x36f8000000070000), operands)) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell SHF.L modifiers");
    }
    const auto immediate = static_cast<unsigned>((word >> 20) & 63);
    const auto count = word & Field(50, 1) ? immediate & 31 : std::min(immediate, 32u);
    const auto low = ReadRegister(SourceA(word));
    const auto high = ReadRegister((word >> 39) & 255);
    if (!low || !high) {
        return Fail(Errc::kCorrupt, "Maxwell SHF.L reads an undefined register");
    }
    const auto value = count == 0 ? high : count == 32 ? low :
        Binary(Op::kBitwiseOr, uint_, Binary(Op::kShiftLeftLogical, uint_, high, Constant(count)),
               Binary(Op::kShiftRightLogical, uint_, low, Constant(32 - count)));
    WriteRegister(Destination(word), value);
    return {};
}

Status Translator::MultiplyHalfWords(std::uint64_t word) {
    // Immediate XMAD packs the unsigned 16-bit multiplier into bits 20..35.
    // PSL shifts the product and CLO selects the low half of the addend.
    const bool immediate = (word >> 56) == 0x36;
    const bool constant = (word >> 57) == 0x27;
    constexpr auto common = kDestination | kSourceA | Field(39, 8) | Field(53, 1);
    const auto mode = static_cast<unsigned>((word >> 50) & 7);
    const bool valid = immediate ? Matches(word, UINT64_C(0x3600000000070000), common | Field(20, 17) | Field(50, 1)) :
        constant ? Matches(word, UINT64_C(0x4e00000000070000), common | kCbufOperand | Field(52, 1) | Field(56, 1)) :
        Matches(word, UINT64_C(0x5b00000000070000), common | kSourceB | Field(35, 3) | Field(48, 5)) &&
            (mode <= 2 || mode == 4);
    if (!valid) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell XMAD modifiers");
    }
    const auto a = ReadRegister(SourceA(word));
    auto rhs = constant ? ReadConstantBank(word) :
        Result<Id>{immediate ? Constant((word >> 20) & 0xffff) : ReadRegister((word >> 20) & 255)};
    if (!rhs) return std::unexpected(rhs.error());
    const auto b = *rhs;
    auto c = ReadRegister((word >> 39) & 255);
    if (!a || !b || !c) {
        return Fail(Errc::kCorrupt, "Maxwell XMAD reads an undefined register");
    }
    const auto half = [&](Id bits, bool high, bool is_signed) {
        const auto value = NewId();
        const auto type = is_signed ? int_ : uint_;
        Emit(body_, is_signed ? Op::kBitFieldSExtract : Op::kBitFieldUExtract,
             {type, value, is_signed ? Bitcast(int_, bits) : bits, Constant(high ? 16 : 0), Constant(16)});
        return is_signed ? Bitcast(uint_, value) : value;
    };
    auto product = Binary(Op::kIMul, uint_, half(a, (word >> 53) & 1, (word >> 48) & 1),
                          immediate ? b : half(b, (word >> (constant ? 52 : 35)) & 1, (word >> 49) & 1));
    const auto high_b = Binary(Op::kShiftLeftLogical, uint_, b, Constant(16));
    if (!constant && (word & Field(36, 1))) {
        product = Binary(Op::kShiftLeftLogical, uint_, product, Constant(16));
    }
    if (mode == 1 || mode == 2) {
        c = half(c, mode == 2, false);
    } else if (mode == 4) {
        c = Binary(Op::kIAdd, uint_, c, high_b);
    }
    auto result = Binary(Op::kIAdd, uint_, product, c);
    if (word & Field(constant ? 56 : 37, 1)) {
        result = Binary(Op::kBitwiseOr, uint_, half(result, false, false), high_b);
    }
    WriteRegister(Destination(word), result);
    return {};
}

Status Translator::IntegerAdd(std::uint64_t word) {
    const auto encoding = word & UINT64_C(0xfff8000000000000);
    const bool scaled = (encoding & Field(51, 1)) != 0;
    const bool constant = (encoding >> 56) == 0x4c;
    const bool use_carry = !scaled && (word & Field(43, 1));
    const bool set_carry = (word & Field(47, 1)) != 0;
    const auto operands = kDestination | kSourceA | (constant ? kCbufOperand : kSourceB) |
                          Field(47, 1) | (scaled ? Field(39, 5) : Field(43, 1));
    const bool negate_a = Matches(word, UINT64_C(0x5c1a000000070000), kDestination | kSourceA | kSourceB | Field(39, 5)) ||
                          Matches(word, UINT64_C(0x4c12000000070000), kDestination | kSourceA | kCbufOperand) ||
                          Matches(word, UINT64_C(0x5c12000000070000), kDestination | kSourceA | kSourceB);
    const bool negate_b = Matches(word, UINT64_C(0x5c11000000070000), kDestination | kSourceA | kSourceB);
    if (!negate_a && !negate_b && !Matches(word, encoding | (kAlways << 16), operands)) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell integer-add modifiers");
    }
    auto lhs = ReadRegister(SourceA(word));
    const auto rhs = constant ? ReadConstantBank(word) : Result<Id>{ReadRegister((word >> 20) & 255)};
    if (!rhs) {
        return std::unexpected(rhs.error());
    }
    if (!lhs || !*rhs) {
        return Fail(Errc::kCorrupt, "Maxwell integer add reads an undefined register");
    }
    if (scaled) {
        lhs = Binary(Op::kShiftLeftLogical, uint_, lhs, Constant((word >> 39) & 31));
    }
    if (negate_a) lhs = Binary(Op::kISub, uint_, Constant(0), lhs);
    auto result = Binary(negate_b ? Op::kISub : Op::kIAdd, uint_, lhs, *rhs);
    if ((use_carry || set_carry) && !carry_) {
        carry_ = FunctionWord(Constant(0));
    }
    auto overflow = set_carry ? Binary(Op::kULessThan, BoolType(), result, lhs) : 0;
    if (use_carry) {
        const auto sum = Binary(Op::kIAdd, uint_, result, Load(uint_, carry_));
        if (set_carry) {
            overflow = Binary(Op::kLogicalOr, BoolType(), overflow, Binary(Op::kULessThan, BoolType(), sum, result));
        }
        result = sum;
    }
    if (set_carry) {
        nonzero_cc_ = 0;
        Emit(body_, Op::kStore, {carry_, Select(uint_, overflow, Constant(1), Constant(0))});
    }
    WriteRegister(Destination(word), result);
    return {};
}

Id Translator::BufferVariable(unsigned slot) {
    if (!buffer_block_ptr_) {
        const auto elements = NewId();
        const auto block = NewId();
        buffer_block_ptr_ = NewId();
        buffer_word_ptr_ = NewId();
        Emit(declarations_, Op::kTypeRuntimeArray, {elements, uint_});
        Emit(declarations_, Op::kTypeStruct, {block, elements});
        Emit(declarations_, Op::kTypePointer, {buffer_block_ptr_, kStorageBuffer, block});
        Emit(declarations_, Op::kTypePointer, {buffer_word_ptr_, kStorageBuffer, uint_});
        Emit(annotations_, Op::kDecorate, {elements, kArrayStride, 4});
        Emit(annotations_, Op::kDecorate, {block, kBlock});
        Emit(annotations_, Op::kMemberDecorate, {block, 0, kOffset, 0});
    }
    auto& variable = buffer_vars_[slot];
    if (!variable) {
        variable = NewId();
        Emit(declarations_, Op::kVariable, {buffer_block_ptr_, variable, kStorageBuffer});
        const auto binding = compute_ ? kMaxwellStorageBufferBinding + slot :
            kGraphicsStorageBinding + static_cast<unsigned>(stage_) * kMaxwellStorageSlots + slot;
        Emit(annotations_, Op::kDecorate, {variable, kDescriptorSet, compute_ ? 0u : 1u});
        Emit(annotations_, Op::kDecorate, {variable, kBinding, binding});
    }
    return variable;
}

Status Translator::GlobalAccess(std::uint64_t word, bool write) {
    const auto addr = SourceA(word);
    const bool returns_old = IsAtomicAdd(word) && word >> 56 == 0xed;
    const auto first = returns_old ? static_cast<unsigned>((word >> 20) & 255) : Destination(word);
    const bool atomic = IsAtomicExtremum(word) || IsAtomicOr(word) || IsAtomicAdd(word);
    if (atomic && !(compute_ ? !IsAtomicOr(word) : stage_ == ShaderStage::kFragment && IsAtomicOr(word))) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell RED stage");
    }
    const unsigned encoding = atomic ? 4 : (word >> 48) & 7;
    const bool byte_store = compute_ && write && encoding == 0;
    const unsigned count = byte_store || encoding == 4 ? 1 : encoding == 5 ? 2 : encoding < 8 && encoding >= 6 ? 4 : 0;
    const auto displacement = atomic ? SignedField(word, 28, 20) : SignedField(word, 20, 24);
    const auto cache = atomic ? 0 : (word >> 46) & 3;
    if (!count || (!atomic && !(word & Field(45, 1))) || cache == 3 || addr >= 254 ||
        (first != 255 && first + count > 255) || (!byte_store && displacement % 4)) {
        return Fail(Errc::kUnsupported, "unsupported Maxwell extended LDG/STG type or addressing");
    }
    if (provenance_probe_) {
        ReadRegister(addr);
        ReadRegister(addr + 1);
        if (write && first != 255) {
            for (unsigned lane = 0; lane < count; ++lane) ReadRegister(first + lane);
        }
        if (returns_old) WriteRegister(Destination(word), Constant(0));
        if (!write && first != 255) {
            for (unsigned lane = 0; lane < count; ++lane) {
                WriteRegister(first + lane, Constant(0));
            }
        }
        return {};
    }
    const auto binding = buffer_addresses_.find(current_pc_);
    if (binding == buffer_addresses_.end()) {
        return Fail(Errc::kUnsupported, "Maxwell LDG/STG address is not derived from a single c[0] buffer slot");
    }
    const auto slot = binding->second;
    if (!compute_ && write && !atomic) {
        return Fail(Errc::kUnsupported, "Maxwell graphics storage writes are unsupported");
    }
    if (!compute_) graphics_storage_.set(slot);
    if (compute_ && write && slot < kMaxwellStorageSlots) {
        return Fail(Errc::kUnsupported, "Maxwell STG targets a read-only UBO binding");
    }
    const auto member = (compute_ ? kMaxwellBufferBase : kGraphicsBufferBase) + 4 * slot;
    const auto low = ReadRegister(addr);
    const auto high = ReadRegister(addr + 1);
    if (!low || !high) {
        return Fail(Errc::kCorrupt, "Maxwell LDG/STG reads an undefined address");
    }
    const auto ptr_low = Binary(Op::kIAdd, uint_, low, Constant(displacement));
    auto ptr_high = Binary(Op::kIAdd, uint_, high,
        Select(uint_, Binary(Op::kULessThan, BoolType(), ptr_low, low), Constant(1), Constant(0)));
    if (displacement < 0) {
        ptr_high = Binary(Op::kISub, uint_, ptr_high, Constant(1));
    }
    const auto base_low = UniformWord(member);
    const auto base_high = UniformWord(member + 1);
    const auto offset = Binary(Op::kISub, uint_, ptr_low, base_low);
    const auto borrow = Select(uint_, Binary(Op::kULessThan, BoolType(), ptr_low, base_low), Constant(1), Constant(0));
    const auto difference = Binary(Op::kISub, uint_, Binary(Op::kISub, uint_, ptr_high, base_high), borrow);
    const auto size = UniformWord(member + 2);
    // The backing descriptor contains whole words. Check the containing
    // word for a byte store, retaining the low address bits for lane selection.
    const auto aligned = byte_store ? Binary(Op::kBitwiseAnd, uint_, offset, Constant(~3u)) : offset;
    auto valid = Binary(Op::kULessThanEqual, BoolType(), Constant(count * 4), size);
    valid = Binary(Op::kLogicalAnd, BoolType(), valid,
                   Binary(Op::kULessThanEqual, BoolType(), aligned, Binary(Op::kISub, uint_, size, Constant(count * 4))));
    valid = Binary(Op::kLogicalAnd, BoolType(), valid, Binary(Op::kIEqual, BoolType(), difference, Constant(0)));
    valid = Binary(Op::kLogicalAnd, BoolType(), valid,
        Binary(Op::kIEqual, BoolType(), Binary(Op::kBitwiseAnd, uint_, aligned, Constant(3)), Constant(0)));
    const auto word_offset = Binary(Op::kShiftRightLogical, uint_, offset, Constant(2));
    const auto index = Binary(Op::kIAdd, uint_, word_offset, UniformWord(member + 3));
    const auto variable = BufferVariable(slot);
    buffer_access_[slot].write |= write;
    buffer_access_[slot].read |= !write || atomic || byte_store;
    if (!write && first == 255) {
        return {};
    }
    std::array<Id, 4> values{};
    if (!write) {
        for (unsigned lane = 0; lane < count; ++lane) {
            values[lane] = FunctionWord(Constant(0));
            Emit(body_, Op::kStore, {values[lane], Constant(0)});
        }
    }
    const auto old = returns_old ? FunctionWord(Constant(0)) : 0;
    if (returns_old) Emit(body_, Op::kStore, {old, Constant(0)});
    const auto done = BeginIf(valid);
    for (unsigned lane = 0; lane < count; ++lane) {
        const auto element = lane ? Binary(Op::kIAdd, uint_, index, Constant(lane)) : index;
        const auto pointer = NewId();
        Emit(body_, Op::kAccessChain, {buffer_word_ptr_, pointer, variable, Constant(0), element});
        if (write) {
            const auto data = first == 255 ? Constant(0) : ReadRegister(first + lane);
            if (!data) {
                return Fail(Errc::kCorrupt, "Maxwell STG reads an undefined register");
            }
            if (byte_store) {
                // Adjacent RGB bytes can belong to different invocations. Two
                // disjoint masked atomics preserve the neighboring lanes.
                const auto lane_bits = Binary(Op::kBitwiseAnd, uint_, offset, Constant(3));
                const auto shift = Binary(Op::kShiftLeftLogical, uint_, lane_bits, Constant(3));
                const auto mask = Binary(Op::kShiftLeftLogical, uint_, Constant(255), shift);
                const auto bits = Binary(Op::kShiftLeftLogical, uint_, Binary(Op::kBitwiseAnd, uint_, data, Constant(255)), shift);
                const auto preserve = Binary(Op::kBitwiseXor, uint_, mask, Constant(~0u));
                Emit(body_, Op::kAtomicAnd, {uint_, NewId(), pointer, Constant(1), Constant(0), preserve});
                Emit(body_, Op::kAtomicOr, {uint_, NewId(), pointer, Constant(1), Constant(0), bits});
            } else if (atomic) {
                const auto op = IsAtomicAdd(word) ? Op::kAtomicIAdd : IsAtomicOr(word) ? Op::kAtomicOr :
                                (word & Field(24, 1)) ? Op::kAtomicSMax : Op::kAtomicSMin;
                const auto result = NewId();
                Emit(body_, op, {uint_, result, pointer, Constant(1), Constant(0), data});
                if (returns_old) Emit(body_, Op::kStore, {old, result});
            } else {
                Emit(body_, Op::kStore, {pointer, data});
            }
        } else {
            Emit(body_, Op::kStore, {values[lane], Load(uint_, pointer)});
        }
    }
    EndIf(done);
    if (returns_old) WriteRegister(Destination(word), Load(uint_, old));
    if (!write) {
        for (unsigned lane = 0; lane < count; ++lane) {
            WriteRegister(first + lane, Load(uint_, values[lane]));
        }
    }
    return {};
}

Status Translator::AnalyzeRegisterFlow(const Graph& graph) {
    // Collect exactly the registers lowered by each instruction, including pair
    // and vector destinations. Transfer c[0] provenance only through address
    // arithmetic and copies. A disagreement at a CFG join loses provenance.
    Translator probe(stage_, bank_one_, compute_, image_formats_, vertex_classes_, enabled_attrib_mask_);
    probe.provenance_probe_ = true;
    probe.fragment_input_map_ = fragment_input_map_;
    probe.vertex_output_slots_ = vertex_output_slots_;
    probe.cube_hints_ = cube_hints_;
    probe.fetch_hints_ = fetch_hints_;
    probe.fragment_selectors_ = fragment_selectors_;
    BIWA_RETURN_IF_ERROR(probe.LowerFlow(graph));
    using Origins = std::array<std::uint8_t, 256>;
    struct GuardedOrigin {
        unsigned predicate = kAlways;
        std::uint8_t value = 0;
    };
    // Keep original arguments for the corresponding host operations. Track
    // every possible reaching definition, including partially overwritten halves.
    struct Ranges {
        Registers angle, exponent, ordinary, low, high;
        Registers Reduced() const { return angle | exponent | low | high; }
    };
    // Track both polarities of each predicate and the unconditional union.
    // This is bounded even in loops and does not enumerate predicate combinations.
    using RangeFacts = std::array<Ranges, kNever + 1>;
    constexpr std::array fields{&Ranges::angle, &Ranges::exponent, &Ranges::ordinary, &Ranges::low, &Ranges::high};
    // For Pn = comparison AND Pm, a later write guarded by Pm also
    // overwrites the value on every path where Pn can read it.
    using Guards = std::array<unsigned, kAlways>;
    std::map<Pc, Guards> guard_at;
    guard_at[kEntry].fill(kAlways);
    std::map<Pc, RangeFacts> reduced_at;
    for (auto& state : reduced_at[kEntry]) state.ordinary.set();
    std::map<Pc, Origins> incoming{{kEntry, {}}};
    std::vector<Pc> pending{kEntry};
    while (!pending.empty()) {
        const auto entry = pending.back();
        pending.pop_back();
        auto origins = incoming.at(entry);
        auto facts = reduced_at[entry];
        auto guards = guard_at.at(entry);
        std::array<GuardedOrigin, 256> guarded{};
        const auto forward = [&](Pc next, unsigned condition = kAlways) {
            if (next == kExit) {
                return;
            }
            const auto [it, inserted] = incoming.try_emplace(next, origins);
            auto& possible = reduced_at[next];
            bool changed = inserted;
            auto& prior_guards = guard_at.try_emplace(next, guards).first->second;
            for (unsigned i = 0; i < kAlways; ++i) {
                if (prior_guards[i] != kAlways && prior_guards[i] != guards[i]) {
                    prior_guards[i] = kAlways;
                    changed = true;
                }
            }
            for (unsigned i = 0; i < kNever; ++i) {
                for (auto field : fields) {
                    auto& prior = possible[i].*field;
                    const auto incoming_bits = (facts[i].*field) & (facts[condition].*field);
                    changed |= (incoming_bits & ~prior).any();
                    prior |= incoming_bits;
                }
            }
            if (!inserted) {
                for (unsigned reg = 0; reg < kZeroRegister; ++reg) {
                    if (it->second[reg] && it->second[reg] != origins[reg]) {
                        changed = true;
                        it->second[reg] = 0;
                    }
                }
            }
            if (changed) {
                pending.push_back(next);
            }
        };
        for (auto pc = entry;;) {
            const auto& node = graph.instructions.at(pc);
            const auto pred = Predicate(node.word);
            auto& reduced = facts[pred];
            if (node.flow == Flow::kJump || node.flow == Flow::kExit || node.flow == Flow::kIndirect) {
                if (node.flow == Flow::kExit && stage_ == ShaderStage::kFragment && (reduced.Reduced() & Registers{((1u << color_words_) - 1) | (fragment_depth_ ? 2u << color_words_ : 0u)}).any()) {
                    return Fail(Errc::kUnsupported, "Maxwell fragment exports an RRO intermediate");
                }
                if (node.flow == Flow::kIndirect) {
                    if (SourceA(node.word) < kZeroRegister && reduced.Reduced()[SourceA(node.word)]) {
                        return Fail(Errc::kUnsupported, "Maxwell BRX reads an RRO intermediate");
                    }
                    for (auto successor : graph.indirect_targets.at(pc)) {
                        forward(successor);
                    }
                } else {
                    forward(node.taken, pred);
                }
                if (pred != kAlways) {
                    forward(node.next, (node.word & 31) == 13 ? kAlways : pred ^ 8);
                }
                break;
            }
            const auto word = (node.word & ~kPredicate) | (kAlways << 16);
            const auto op = word & UINT64_C(0xfff8000000000000);
            const auto value_under_predicate = [&](unsigned reg) {
                return pred != kAlways && guarded[reg].predicate == pred ? guarded[reg].value : origins[reg];
            };
            if (pred != kNever && IsGlobalAccess(word)) {
                const auto reg = SourceA(word);
                const auto low = value_under_predicate(reg);
                if (reg < 254 && low % 4 == 1 && value_under_predicate(reg + 1) == low + 1) {
                    buffer_addresses_[pc] = (low - 1) / 4;
                } else {
                    buffer_addresses_.erase(pc);
                }
            }
            if (pred != kNever) {
                const auto src = SourceA(word);
                const bool trig = IsMufu(word, 0) || IsMufu(word, 1);
                const auto whole = reduced.angle | reduced.exponent;
                if ((probe.ordinary_reads_[pc] & reduced.Reduced()).any() ||
                    (probe.half_reads_[0][pc] & (whole | reduced.low)).any() ||
                    (probe.half_reads_[1][pc] & (whole | reduced.high)).any() ||
                    (trig && (src == kZeroRegister || !reduced.angle[src] || reduced.ordinary[src] || reduced.exponent[src])) ||
                    (IsMufu(word, 2) && src != kZeroRegister && (reduced.angle[src] || reduced.low[src] || reduced.high[src]))) {
                    return Failf(Errc::kUnsupported, "Maxwell unmatched range reduction at +0x{:x}", pc);
                }
            }
            if (const auto written = probe.register_writes_.find(pc); written != probe.register_writes_.end()) {
                std::uint8_t origin = 0;
                if (op == UINT64_C(0x4c98000000000000) || op == UINT64_C(0x4c10000000000000) ||
                    op == UINT64_C(0x4c18000000000000)) {
                    if (const auto member = BufferDriverWord(word, stage_); member && *member % 4 < 2) {
                        origin = static_cast<std::uint8_t>(*member + 1);
                    }
                } else if (Matches(word, 0x1c10000000070000ull, kDestination | kSourceA | Field(20, 32))) {
                    origin = value_under_predicate(SourceA(word));
                } else if (op == UINT64_C(0x5c98000000000000)) {
                    origin = value_under_predicate((word >> 20) & 255);
                } else if (op == UINT64_C(0x5c10000000000000)) {
                    const auto a = value_under_predicate(SourceA(word));
                    const auto b = value_under_predicate((word >> 20) & 255);
                    origin = (a && b) || (a && (word & Field(49, 1))) || (b && (word & Field(48, 1))) ? 0 : (a | b);
                }
                for (auto reg : written->second) {
                    const auto half = probe.half_writes_.find(pc);
                    const bool keep_low = half != probe.half_writes_.end() && half->second == 1;
                    const bool keep_high = half != probe.half_writes_.end() && half->second == 0;
                    if (reduced.angle[reg] || reduced.exponent[reg]) {
                        if (keep_low) reduced.low.set(reg);
                        if (keep_high) reduced.high.set(reg);
                    }
                    if (!keep_low) reduced.low.reset(reg);
                    if (!keep_high) reduced.high.reset(reg);
                    const bool reduction = IsReduction(word);
                    reduced.ordinary.set(reg, !reduction);
                    reduced.angle.set(reg, reduction && !(word & Field(39, 1)));
                    reduced.exponent.set(reg, reduction && (word & Field(39, 1)));
                    // Other guards see the new definition plus any older value
                    // that can survive on the opposite arm. Complementary full
                    // writes therefore kill a stale RRO even before a join.
                    for (unsigned i = 0; i < kNever; ++i) {
                        if (i == pred || i == (pred ^ 8)) continue;
                        for (auto field : fields) {
                            auto& possible = facts[i].*field;
                            const bool implied = i < kAlways && guards[i] == pred;
                            const bool survives = !implied && pred != kAlways && possible[reg] && (facts[pred ^ 8].*field)[reg];
                            possible.set(reg, survives || (reduced.*field)[reg]);
                        }
                    }
                    const std::uint8_t value = reg == Destination(word) ? origin : 0;
                    origins[reg] = pred == kAlways || origins[reg] == value ? value : 0;
                    guarded[reg] = {pred, value};
                }
            }
            // A later predicate write invalidates the path-local proof even if
            // the later instruction tests the same predicate register number.
            if (const auto predicates = probe.predicate_writes_.find(pc); predicates != probe.predicate_writes_.end()) {
                for (unsigned i = 0; i < kAlways; ++i) {
                    if (predicates->second.test(i)) {
                        guards[i] = kAlways;
                        for (auto& guard : guards) {
                            if ((guard & 7) == i) guard = kAlways;
                        }
                        facts[i] = facts[kAlways];
                        facts[i + 8] = facts[kAlways];
                    }
                }
                const unsigned dest = (word >> 3) & 7;
                const unsigned input = (word >> 39) & 15;
                if (pred == kAlways && word >> 52 == 0x4bb && !(word & Field(45, 2)) &&
                    dest != kAlways && (input & 7) != kAlways && !predicates->second.test(input & 7)) {
                    guards[dest] = input;
                }
                for (auto& origin : guarded) {
                    if ((origin.predicate & 7) != kAlways && predicates->second.test(origin.predicate & 7)) {
                        origin = {};
                    }
                }
            }
            pc = node.next;
            if (graph.leaders.contains(pc)) {
                forward(pc);
                break;
            }
        }
    }
    return {};
}

std::optional<Status> Translator::LowerComputeInstruction(std::uint64_t word) {
    if (IsAtomicExtremum(word) || IsAtomicAdd(word)) return GlobalAccess(word, true);
    if ((word & 0xffc0000000000000ull) == 0xd840000000000000ull ||
        (word & 0xffe0000000000000ull) == 0xd820000000000000ull) {
        return Sample2D(word, true);
    }
    if ((word & UINT64_C(0xf600000000000000)) == UINT64_C(0xd000000000000000)) {
        return SampleThreeCoordinates(word, true);
    }
    if ((word & UINT64_C(0xfc38000000000000)) == UINT64_C(0xc038000000000000)) {
        return SampleThreeCoordinates(word, false);
    }
    if ((word & UINT64_C(0xfef0000000000000)) == UINT64_C(0x3660000000000000) ||
        (word & UINT64_C(0xfff0000000000000)) == UINT64_C(0x5b60000000000000)) {
        return Compare(word, false);
    }
    if ((word & UINT64_C(0xfef8000000000000)) == UINT64_C(0x36f8000000000000)) {
        return ShiftFunnelLeft(word);
    }
    constexpr auto opcode = UINT64_C(0xfff8000000000000);
    switch (word & opcode) {
        case 0xf0c8000000000000: {
            if (!Matches(word, UINT64_C(0xf0c8000000070000), kDestination | Field(20, 8))) {
                return Fail(Errc::kUnsupported, "unsupported Maxwell S2R modifiers");
            }
            const auto reg = static_cast<unsigned>(word & 255);
            const auto special = static_cast<unsigned>((word >> 20) & 255);
            if (special == 0 || special == 0x39) return std::nullopt; // Subgroup builtins below.
            if (special >= 0x21 && special <= 0x23) {
                WriteRegister(reg, ComputeBuiltin(0, special - 0x21));
            } else if (special >= 0x25 && special <= 0x27) {
                WriteRegister(reg, ComputeBuiltin(1, special - 0x25));
            } else {
                return Failf(Errc::kUnsupported, "unsupported Maxwell compute special register {:#x}", special);
            }
            return Status{};
        }
        case 0xf0a8000000000000:
            if (word != UINT64_C(0xf0a81b8000070000) || !straight_line_ || predicated_) {
                return Fail(Errc::kUnsupported, "Maxwell BAR requires an unconditional full-workgroup sync");
            }
            Emit(body_, Op::kControlBarrier, {Constant(2), Constant(2), Constant(0x108)});
            return Status{};
        case 0xf0f0000000000000: return Status{};  // SPIR-V values carry the scoreboard dependencies.
        case 0xef48000000000000: return SharedAccess(word, false);
        case 0xef58000000000000: return SharedAccess(word, true);
        case 0xeb00000000000000: return SurfaceAccess(word, false);
        case 0xeb20000000000000: return SurfaceAccess(word, true);
        case 0xdf48000000000000: return QuerySurface(word);
        case 0xeed0000000000000: return GlobalAccess(word, false);
        case 0xeed8000000000000: return GlobalAccess(word, true);
        case 0x4c10000000000000:
        case 0x4c18000000000000:
        case 0x5c10000000000000:
        case 0x5c18000000000000: return IntegerAdd(word);
        default: return std::nullopt;
    }
}

Status Translator::LowerInstruction(std::uint64_t word) {
    constexpr auto tex = kDestination | kSourceA | Field(36, 13) | Field(49, 1);
    if (Matches(word, 0xda40000000070000ull, tex | kSourceB | Field(28, 8) | Field(50, 3))) return Sample2D(word, true);
    if (Matches(word, 0xdf00000000070000ull, tex | kSourceB | Field(28, 8) | Field(52, 2))) return GatherOrLod(word, true, false);
    if (Matches(word, 0xc83800002ff70000ull, tex | Field(31, 4) | Field(56, 2))) return GatherOrLod(word, false, false);
    if (Matches(word, 0xdf5800012ff70000ull, tex)) return GatherOrLod(word, false, true);
    const auto family = word & UINT64_C(0xffc0000000000000);
    if (family == UINT64_C(0x5b00000000000000) || family == UINT64_C(0x3600000000000000) ||
        (word >> 57) == 0x27) {
        return MultiplyHalfWords(word);
    }
    if (compute_) {
        if (auto lowered = LowerComputeInstruction(word)) {
            return std::move(*lowered);
        }
    }
    if (!compute_) {
        const auto op = word & UINT64_C(0xfff8000000000000);
        if (IsGlobalAccess(word)) return GlobalAccess(word, IsAtomicOr(word) || op == UINT64_C(0xeed8000000000000));
        if (op == UINT64_C(0x4c10000000000000) || op == UINT64_C(0x4c18000000000000)) {
            return IntegerAdd(word);
        }
    }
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
        const auto bits = static_cast<std::uint32_t>(word >> 20);
        WriteRegister(reg, Constant(bits));
        if (reg != kZeroRegister && !predicated_) literals_[reg] = bits;
        return {};
    }
    if (Matches(word, 0x1c10000000070000ull, kDestination | kSourceA | Field(20, 32))) {
        const auto a = ReadRegister(src);
        if (!a) return Fail(Errc::kCorrupt, "Maxwell IADD32I.CC reads an undefined register");
        const auto sum = Binary(Op::kIAdd, uint_, a, Constant(static_cast<std::uint32_t>(word >> 20)));
        nonzero_cc_ = 0;
        if (!carry_) carry_ = FunctionWord(Constant(0));
        const auto overflow = Binary(Op::kULessThan, BoolType(), sum, a);
        Emit(body_, Op::kStore, {carry_, Select(uint_, overflow, Constant(1), Constant(0))});
        WriteRegister(reg, sum);
        return {};
    }
    const bool floor = Matches(word, 0x5ca8148000070a00ull, kDestination | kSourceB);
    if (floor || Matches(word, 0x5ca8150000070a00ull, kDestination | kSourceB)) {
        const auto value = ReadRegister((word >> 20) & 255);
        if (!value) return Fail(Errc::kCorrupt, "Maxwell F2F reads an undefined register");
        WriteRegister(reg, Bitcast(uint_, Ext(floor ? Glsl::kFloor : Glsl::kCeil, float_, {FloatOperand(value, true)})));
        return {};
    }
    if (Matches(word, 0x5c08000000070000ull, kDestination | kSourceB)) {
        const auto source = ReadRegister((word >> 20) & 255);
        if (!source) return Fail(Errc::kCorrupt, "undefined Maxwell POPC input");
        const auto count = NewId();
        Emit(body_, Op::kBitCount, {uint_, count, source});
        WriteRegister(reg, count);
        return {};
    }
    if (compute_ || stage_ == ShaderStage::kFragment) {
        // VOTE.ALL and VOTE.ANY produce the same active mask for PT
        // when the predicate result is discarded.
        if (Matches(word, 0x50d8e38000070000ull, kDestination | Field(48, 1))) {
            subgroup_ = true;
            if (!uint4_) {
                uint4_ = NewId();
                Emit(declarations_, Op::kTypeVector, {uint4_, uint_, 4});
            }
            const auto ballot = NewId(), mask = NewId();
            Emit(body_, Op::kBallot, {uint4_, ballot, Constant(3), PredicateValue(kAlways)});
            Emit(body_, Op::kCompositeExtract, {uint_, mask, ballot, 0});
            WriteRegister(reg, mask);
            return {};
        }
        const bool lane_id = Matches(word, 0xf0c8000000070000ull, kDestination);
        if (lane_id || Matches(word, 0xf0c8000003970000ull, kDestination)) {
            subgroup_ = true;
            const auto lane = LaneId();
            WriteRegister(reg, lane_id ? lane : Binary(Op::kISub, uint_,
                Binary(Op::kShiftLeftLogical, uint_, Constant(1), lane), Constant(1)));
            return {};
        }
        const bool butterfly = Matches(word, 0xef17007cf0070000ull, kDestination | kSourceA | Field(20, 5));
        const bool indexed = Matches(word, 0xef17007820070000ull, kDestination | kSourceA | kSourceB | Field(34, 1));
        if (butterfly || indexed) {
            subgroup_ = true;
            const auto value = ReadRegister(src);
            const auto index = indexed ? ReadRegister((word >> 20) & 255) : Constant((word >> 20) & 31);
            if (!value || !index) return Fail(Errc::kCorrupt, "undefined Maxwell SHFL input");
            const auto lane = LaneId();
            auto target = indexed ? Binary(Op::kBitwiseAnd, uint_, index, Constant(31))
                                  : Binary(Op::kBitwiseXor, uint_, lane, index);
            if (indexed && !(word & Field(34, 1))) {  // Clamp 30 keeps the caller for index 31.
                target = Select(uint_, Binary(Op::kULessThan, BoolType(), target, Constant(31)), target, lane);
            }
            const auto result = NewId();
            Emit(body_, Op::kShuffle, {uint_, result, Constant(3), value, target});
            WriteRegister(reg, result);
            return {};
        }
    }
    constexpr auto lut_fields = kDestination | kSourceA | kImmediate | Field(39, 8);
    const bool lut_ec = Matches(word, 0x3cec000000070000ull, lut_fields);
    if (lut_ec || Matches(word, 0x3c80000000070000ull, lut_fields)) {
        // LOP3.LUT 0xec = (a & c) | b, 0x80 = (a & c) & b.
        const auto a = ReadRegister(src);
        const auto c = ReadRegister((word >> 39) & 255);
        if (!a || !c) return Fail(Errc::kCorrupt, "undefined Maxwell LOP3 input");
        WriteRegister(reg, Binary(lut_ec ? Op::kBitwiseOr : Op::kBitwiseAnd, uint_, Binary(Op::kBitwiseAnd, uint_, a, c), Constant(imm)));
        return {};
    }
    const bool logic_cbuf = Matches(word, 0x4c47000000070000ull, kDestination | kSourceA | kCbufOperand);
    // LOP.OR.NZ with both operands inverted tests whether ~(a & b) is nonzero.
    const bool nand_nz = Matches(word, 0x5c40338000070000ull, kDestination | kSourceA | kSourceB | Field(48, 3));
    if (logic_cbuf || nand_nz ||
        Matches(word, 0x5c47040000070000ull, kDestination | kSourceA | kSourceB) ||
        Matches(word, 0x5c47000000070000ull, kDestination | kSourceA | kSourceB | Field(40, 2))) {
        auto a = ReadRegister(src);
        auto rhs = logic_cbuf ? ReadConstantBank(word) : Result<Id>{ReadRegister((word >> 20) & 255)};
        if (!rhs) return std::unexpected(rhs.error());
        if (!a || !*rhs) return Fail(Errc::kCorrupt, "undefined Maxwell LOP input");
        if (word & Field(39, 1)) a = Binary(Op::kBitwiseXor, uint_, a, Constant(~0u));
        const auto b = word & Field(40, 1) ? Binary(Op::kBitwiseXor, uint_, *rhs, Constant(~0u)) : *rhs;
        constexpr std::array ops{Op::kBitwiseAnd, Op::kBitwiseOr, Op::kBitwiseXor};
        const auto value = Binary(ops[(word >> 41) & 3], uint_, a, b);
        WriteRegister(reg, value);
        if (nand_nz) WritePredicate((word >> 48) & 7, Binary(Op::kINotEqual, BoolType(), value, Constant(0)));
        return {};
    }
    if (Matches(word, 0x3800010200070000ull, kDestination | kSourceA)) {  // BFE.U32.BREV 0x2000
        const auto a = ReadRegister(src);
        if (!a) return Fail(Errc::kCorrupt, "undefined Maxwell BFE.BREV input");
        const auto reversed = NewId();
        Emit(body_, Op::kBitReverse, {uint_, reversed, a});
        WriteRegister(reg, reversed);
        return {};
    }
    if (Matches(word, 0x5c30000000070000ull, kDestination | kSourceB | Field(41, 1))) {
        const auto b = ReadRegister((word >> 20) & 255);
        if (!b) return Fail(Errc::kCorrupt, "undefined Maxwell FLO input");
        auto msb = Ext(Glsl::kFindUMsb, uint_, {b});
        if (word & Field(41, 1)) {  // FLO.U32.SH counts shifts, preserving the zero-input sentinel.
            msb = Select(uint_, Binary(Op::kIEqual, BoolType(), b, Constant(0)), msb,
                         Binary(Op::kISub, uint_, Constant(31), msb));
        }
        WriteRegister(reg, msb);
        return {};
    }
    // SHF.L.W with a zero low word is a 32-bit wrapping left shift.
    if (Matches(word, 0x5bfc00000007ff00ull, kDestination | kSourceB | Field(39, 8))) {
        const auto value = ReadRegister((word >> 39) & 255);
        const auto count = ReadRegister((word >> 20) & 255);
        if (!value || !count) return Fail(Errc::kCorrupt, "undefined Maxwell SHF.L.W input");
        const auto shift = Binary(Op::kBitwiseAnd, uint_, count, Constant(31));
        WriteRegister(reg, Binary(Op::kShiftLeftLogical, uint_, value, shift));
        return {};
    }
    // LDL/STL with an absolute byte offset. Keep private scratch in
    // function variables so predicated stores and CFG joins share the same word.
    const auto local_op = word & ~ (kDestination | Field(20, 24));
    const bool local_store = local_op == 0xef5400000007ff00ull || local_op == 0xef5300000007ff00ull;
    if (local_store || (local_op & ~Field(44, 1)) == 0xef4400000007ff00ull ||
        (local_op & ~Field(44, 1)) == 0xef4300000007ff00ull) {
        const auto offset = static_cast<unsigned>((word >> 20) & 0xffffff);
        const bool half = ((word >> 48) & 7) == 3;
        if (offset % (half ? 2 : 4)) return Fail(Errc::kUnsupported, "unaligned Maxwell local access");
        auto& slot = local_words_[offset / 4];
        if (!slot) slot = FunctionWord(Constant(0));
        const auto shift = Constant((offset & 2) * 8);
        if (local_store) {
            auto value = ReadRegister(reg);
            if (!value) return Fail(Errc::kCorrupt, "undefined Maxwell local store");
            if (half) {
                const auto packed = NewId();
                Emit(body_, Op::kBitFieldInsert, {uint_, packed, Load(uint_, slot), value, shift, Constant(16)});
                value = packed;
            }
            Emit(body_, Op::kStore, {slot, value});
        } else {
            auto value = Load(uint_, slot);
            if (half) {
                const auto part = NewId();
                Emit(body_, Op::kBitFieldSExtract, {int_, part, Bitcast(int_, value), shift, Constant(16)});
                value = Bitcast(uint_, part);
            }
            WriteRegister(reg, value);
        }
        return {};
    }
    if (Matches(word, 0x53f0000000070000ull, kDestination | kSourceA | Field(39, 8) | kCbufOperand)) {
        // BFI: insert A into the constant-bank base, using C's packed
        // offset and width. Clamp the field to the remaining destination bits.
        const auto base = ReadConstantBank(word);
        if (!base) return std::unexpected(base.error());
        const auto value = ReadRegister(src);
        const auto control = ReadRegister((word >> 39) & 255);
        if (!value || !control) return Fail(Errc::kCorrupt, "undefined Maxwell BFI input");
        const auto offset = Binary(Op::kBitwiseAnd, uint_, control, Constant(255));
        const auto width = Binary(Op::kBitwiseAnd, uint_, Binary(Op::kShiftRightLogical, uint_, control, Constant(8)), Constant(255));
        const auto start = Select(uint_, Binary(Op::kULessThan, BoolType(), offset, Constant(32)), offset, Constant(32));
        const auto room = Binary(Op::kISub, uint_, Constant(32), start);
        const auto count = Select(uint_, Binary(Op::kULessThan, BoolType(), width, room), width, room);
        const auto result = NewId();
        Emit(body_, Op::kBitFieldInsert, {uint_, result, *base, value, start, count});
        WriteRegister(reg, result);
        return {};
    }
    constexpr auto ftz_mode = Field(44, 1);
    constexpr auto arithmetic_registers = kDestination | kSourceA;
    constexpr auto add_modes = ftz_mode | Field(45, 2) | Field(48, 3);
    constexpr auto mul_modes = ftz_mode | Field(41, 3) | Field(48, 1) | Field(50, 1);
    const bool ftz = (word & ftz_mode) != 0;
    const bool mul_immediate = Matches(word, UINT64_C(0x3868000000070000), arithmetic_registers | kImmediate | mul_modes);
    const bool add_immediate = Matches(word, UINT64_C(0x3858000000070000), arithmetic_registers | kImmediate | add_modes);
    if (Matches(word, UINT64_C(0x0880000000070000), arithmetic_registers | Field(20, 32) | Field(56, 1))) {
        // FADD32I encodes negate-A at bit 56 instead of bit 48.
        const auto modifiers = (word & ~Field(20, 32)) | ((word & Field(56, 1)) >> 8);
        return MultiplyOrAdd(modifiers, Constant(static_cast<std::uint32_t>(word >> 20)), Op::kFAdd, true);
    }
    if (mul_immediate || add_immediate) {
        const auto bits = static_cast<std::uint32_t>(((word >> 20) & 0x7ffff) << 12 | ((word >> 56) & 1) << 31);
        return MultiplyOrAdd(word, Constant(bits), mul_immediate ? Op::kFMul : Op::kFAdd, ftz);
    }
    const bool multiply = Matches(word, UINT64_C(0x5c68000000070000), arithmetic_registers | kSourceB | mul_modes);
    const bool multiply_rz = Matches(word, UINT64_C(0x5c68118000070000),
                                    arithmetic_registers | kSourceB | Field(48, 1) | Field(50, 1));
    const bool add = Matches(word, UINT64_C(0x5c58000000070000), arithmetic_registers | kSourceB | add_modes);
    if (multiply || multiply_rz || add) {
        return MultiplyOrAdd(word, ReadRegister((word >> 20) & 255), add ? Op::kFAdd : Op::kFMul, ftz);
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
    if (Matches(word, UINT64_C(0x1e00000000070000), arithmetic_registers | Field(20, 32) | Field(53, 1) | Field(55, 1))) {
        const auto immediate = Constant(static_cast<std::uint32_t>(word >> 20));
        const auto modifiers = (word & ~Field(20, 32)) | ((word & Field(55, 1)) >> 5);  // FMUL32I.SAT
        return MultiplyOrAdd(modifiers, immediate, Op::kFMul, (word >> 53) & 1);
    }
    constexpr auto fma_operands = arithmetic_registers | Field(39, 8) | Field(48, 3) | Field(53, 1);
    const bool fma_reg = Matches(word, UINT64_C(0x5980000000070000), fma_operands | kSourceB);
    const bool fma_const_b = Matches(word, UINT64_C(0x4980000000070000), fma_operands | kCbufOperand);
    const bool fma_const_c = Matches(word, UINT64_C(0x5180000000070000), fma_operands | kCbufOperand);
    const bool fma_imm = Matches(word, UINT64_C(0x3280000000070000), fma_operands | kImmediate);
    if (fma_reg || fma_const_b || fma_const_c || fma_imm) {
        const auto a_bits = ReadRegister(src);
        const auto last = ReadRegister((word >> 39) & 255);
        const auto float_bits = static_cast<std::uint32_t>(((word >> 20) & 0x7ffff) << 12 | ((word >> 56) & 1) << 31);
        auto middle = fma_reg ? Result<Id>{ReadRegister((word >> 20) & 255)} :
                      fma_imm ? Result<Id>{Constant(float_bits)} : ReadConstantBank(word);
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
    constexpr auto minmax = arithmetic_registers | Field(42, 1) | Field(48, 1);
    const bool minmax_bank = Matches(word, 0x4c20038000070000ull, minmax | kCbufOperand);
    if (minmax_bank || Matches(word, 0x5c20038000070000ull, minmax | kSourceB)) {
        const auto a = ReadRegister(src);
        const auto rhs = minmax_bank ? ReadConstantBank(word) : Result<Id>{ReadRegister((word >> 20) & 255)};
        if (!rhs) return std::unexpected(rhs.error());
        const auto b = *rhs;
        if (!a || !b) return Fail(Errc::kCorrupt, "Maxwell IMNMX reads an undefined register");
        const auto less = word & Field(48, 1) ?
            Binary(Op::kSLessThan, BoolType(), Bitcast(int_, a), Bitcast(int_, b)) :
            Binary(Op::kULessThan, BoolType(), a, b);
        const bool maximum = (word & Field(42, 1)) != 0;
        WriteRegister(reg, Select(uint_, less, maximum ? b : a, maximum ? a : b));
        return {};
    }
    // PSET.AND.AND writes a register mask (or 1.0 with BF). PSETP
    // writes a predicate. Read all three inputs before replacing any.
    constexpr auto predicate_inputs = Field(12, 4) | Field(29, 4) | Field(39, 4);
    const bool pset = Matches(word, 0x5088000000070000ull, kDestination | predicate_inputs | Field(44, 1));
    if (pset || Matches(word, 0x5090000000070007ull, Field(3, 3) | predicate_inputs)) {
        const auto a = PredicateValue((word >> 12) & 15);
        const auto b = PredicateValue((word >> 29) & 15);
        const auto c = PredicateValue((word >> 39) & 15);
        const auto result = Binary(Op::kLogicalAnd, BoolType(), Binary(Op::kLogicalAnd, BoolType(), a, b), c);
        if (pset) {
            WriteRegister(reg, Select(uint_, result, Constant(word & Field(44, 1) ? 0x3f800000 : ~0u), Constant(0)));
        } else {
            WritePredicate((word >> 3) & 7, result);
        }
        return {};
    }
    if (stage_ == ShaderStage::kFragment &&
        Matches(word, 0xc03e0000b0070000ull, kDestination | kSourceA | kSourceB | Field(36, 13))) {
        return SampleShadow(word);
    }
    const bool isetp_reg = Matches(word, UINT64_C(0x5b64038000070007), kSourceA | kSourceB | Field(3, 3) | Field(48, 1));
    const bool isetp_ne = Matches(word, UINT64_C(0x5b6a038000070007), kSourceA | kSourceB | Field(3, 3) | Field(48, 1));
    const bool isetp_imm =
        Matches(word, UINT64_C(0x3664038000070007), kSourceA | immediate_integer | Field(3, 3) | Field(48, 1));
    if (isetp_reg || isetp_ne || isetp_imm) {  // ISETP.EQ/NE.AND, second destination and input predicate PT
        const auto lhs = ReadRegister(src);
        const auto rhs = !isetp_imm ? ReadRegister((word >> 20) & 255) : Constant(imm);
        if (!lhs || !rhs) {
            return Fail(Errc::kCorrupt, "Maxwell ISETP reads an undefined register");
        }
        WritePredicate((word >> 3) & 7, Binary(isetp_ne ? Op::kINotEqual : Op::kIEqual, BoolType(), lhs, rhs));
        return {};
    }
    if ((word & UINT64_C(0xfff0000000000000)) == UINT64_C(0x4b60000000000000)) {
        return Compare(word, false);
    }
    if ((word & UINT64_C(0xfef0000000000000)) == UINT64_C(0x36b0000000000000) ||
        (word & UINT64_C(0xfff0000000000000)) == UINT64_C(0x5bb0000000000000) ||
        (word & UINT64_C(0xfff0000000000000)) == UINT64_C(0x4bb0000000000000)) {
        return Compare(word, true);
    }
    if (!compute_ && Matches(word, UINT64_C(0x3660038000070007), kSourceA | Field(20, 19) | Field(3, 3) | Field(48, 4))) {
        return Compare(word, false);
    }
    if (Matches(word, UINT64_C(0x5bd7000000070000), arithmetic_registers | kSourceB | Field(39, 5))) {
        const auto lhs = ReadRegister(src);
        const auto rhs = ReadRegister((word >> 20) & 255);
        if (!lhs || !rhs) {
            return Fail(Errc::kCorrupt, "Maxwell LEA reads an undefined register");
        }
        const auto scaled = Binary(Op::kShiftLeftLogical, uint_, lhs, Constant((word >> 39) & 31));
        WriteRegister(reg, Binary(Op::kIAdd, uint_, scaled, rhs));
        return {};
    }
    if (Matches(word, UINT64_C(0x5c10000000070000), arithmetic_registers | kSourceB | Field(48, 2)) ||
        Matches(word, UINT64_C(0x5c1a000000070000), arithmetic_registers | kSourceB | Field(39, 5))) {
        return IntegerAdd(word);
    }
    const bool scaled_immediate = Matches(word, UINT64_C(0x3818000000070000),
                                          arithmetic_registers | immediate_integer | Field(39, 5));
    if (scaled_immediate || IsUnsignedImmediateMin(word) || IsImmediateShiftLeft(word) ||
        Matches(word, UINT64_C(0x3800000000070000), arithmetic_registers | kCbufOperand) ||
        Matches(word, UINT64_C(0x1c00000000070000), arithmetic_registers | Field(20, 32) | Field(56, 1)) ||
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
        } else if (scaled_immediate || (word >> 56) == 0x5c) {  // ISCADD
            const auto rhs = scaled_immediate ? Constant(imm) : ReadRegister((word >> 20) & 255);
            if (!rhs) {
                return Fail(Errc::kCorrupt, "Maxwell ISCADD reads an undefined register");
            }
            const auto scaled = Binary(Op::kShiftLeftLogical, uint_, lhs, Constant((word >> 39) & 31));
            result = Binary(Op::kIAdd, uint_, scaled, rhs);
        } else if ((word >> 56) == 0x38) {  // BFE.U32
            const auto offset = imm & 255;
            const auto count = std::min((imm >> 8) & 255, offset < 32 ? 32 - offset : 0);
            result = Constant(0);
            if (count != 0) {
                result = NewId();
                Emit(body_, Op::kBitFieldUExtract, {uint_, result, lhs, Constant(offset), Constant(count)});
            }
        } else {
            // IADD32I encodes source negation independently of the full-width literal.
            const auto literal = Constant(static_cast<std::uint32_t>(word >> 20));
            result = Binary(word & Field(56, 1) ? Op::kISub : Op::kIAdd, uint_, literal, lhs);
        }
        WriteRegister(reg, result);
        return {};
    }
    const bool round_u16 = Matches(word, 0x5cb0100000070900ull, dst | kSourceB); // F2I.FTZ.U16.F32
    const bool unsigned_result = round_u16 || Matches(word, 0x5cb0118000070a00ull, dst | kSourceB);
    const bool trunc_constant = Matches(word, 0x4cb0118000071a00ull, dst | kCbufOperand);
    if (unsigned_result || trunc_constant ||
        Matches(word, UINT64_C(0x5cb0008000071a00), dst | kSourceB | ftz_mode | Field(40, 1))) {
        const auto bits = trunc_constant ? ReadConstantBank(word) : Result<Id>{ReadRegister((word >> 20) & 255)};
        if (!bits) return std::unexpected(bits.error());
        if (!*bits) return Fail(Errc::kCorrupt, "Maxwell F2I reads an undefined register");
        auto input = FloatOperand(*bits, ftz);
        if (round_u16) input = Ext(Glsl::kRoundEven, float_, {input});
        else if (!(word & Field(40, 1))) input = Ext(Glsl::kFloor, float_, {input});
        // Clamp before OpConvertFTo* to keep every conversion in range, then
        // replace saturated positive results with the exact integer maximum.
        const auto minimum = FloatOperand(Constant(unsigned_result ? 0u : 0xcf000000u));
        const auto limit = FloatOperand(Constant(round_u16 ? 0x47800000u : unsigned_result ? 0x4f800000u : 0x4f000000u));
        const auto low = Binary(Op::kFOrdLessThan, BoolType(), input, minimum);
        const auto high = Binary(Op::kFOrdGreaterThanEqual, BoolType(), input, limit);
        const auto nan = NewId();
        Emit(body_, Op::kIsNan, {BoolType(), nan, input});
        auto safe = Select(float_, nan, FloatOperand(Constant(0)), input);
        safe = Select(float_, low, minimum, safe);
        safe = Select(float_, high, FloatOperand(Constant(0)), safe);
        const auto converted = NewId();
        Emit(body_, unsigned_result ? Op::kConvertFToU : Op::kConvertFToS,
             {unsigned_result ? uint_ : int_, converted, safe});
        WriteRegister(reg, Select(uint_, high, Constant(round_u16 ? UINT16_MAX : unsigned_result ? UINT32_MAX : INT32_MAX),
                                  unsigned_result ? converted : Bitcast(uint_, converted)));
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
    // DEPBAR (dependency mask or LE counter) waits on a hardware scoreboard. The producer already
    // dominates its use in the SPIR-V value stream.
    if (Matches(word, UINT64_C(0xf0f0000034070000), Field(20, 6)) ||
        Matches(word, UINT64_C(0xf0f0000000070000), Field(0, 6))) return {};
    // FSET.AND.FTZ with PT. BF selects floating 1.0 instead of an all-ones mask.
    constexpr auto fset_modes = Field(48, 4) | Field(52, 1) | Field(43, 1) | Field(54, 1);
    const bool fset_cbuf = Matches(word, 0x4880038000070000ull, arithmetic_registers | kCbufOperand | fset_modes);
    const bool fset_cc_imm = Matches(word, 0x30c28380000700ffull, kSourceA | kImmediate);
    const bool fset_cc = fset_cc_imm || Matches(word, 0x58828380000700ffull, kSourceA | kSourceB) || Matches(word, 0x58c28380000700ffull, kSourceA | kSourceB);
    const bool fset_imm = fset_cc_imm || Matches(word, 0x3080038000070000ull, arithmetic_registers | kImmediate | fset_modes);
    if (fset_cc || fset_cbuf || fset_imm || Matches(word, 0x5880038000070000ull, arithmetic_registers | kSourceB | fset_modes | Field(53, 1))) {
        Op op;
        switch ((word >> 48) & 15) {
            case 1: op = Op::kFOrdLessThan; break;
            case 2: op = Op::kFOrdEqual; break;
            case 3: op = Op::kFOrdLessThanEqual; break;
            case 4: op = Op::kFOrdGreaterThan; break;
            case 6: op = Op::kFOrdGreaterThanEqual; break;
            case 11: op = Op::kFUnordLessThanEqual; break;
            case 14: op = Op::kFUnordGreaterThanEqual; break;
            default: return Fail(Errc::kUnsupported, "unsupported Maxwell FSET comparison");
        }
        const auto lhs = ReadRegister(src);
        const auto rhs = fset_cbuf ? ReadConstantBank(word) :
            Result<Id>{fset_imm ? Constant(imm << 12) : ReadRegister((word >> 20) & 255)};
        if (!rhs) return std::unexpected(rhs.error());
        if (!lhs || !*rhs) return Fail(Errc::kCorrupt, "Maxwell FSET reads an undefined register");
        const auto x = FloatOperand(lhs, true, (word >> 43) & 1, (word >> 54) & 1);
        const auto result = Binary(op, BoolType(), x, FloatOperand(*rhs, true, !fset_imm && (word & Field(53, 1))));
        if (fset_cc) {
            if (predicated_) return Fail(Errc::kUnsupported, "predicated Maxwell FSET.CC");
            nonzero_cc_ = result;
            if (carry_) Emit(body_, Op::kStore, {carry_, Constant(0)});
            return {};
        }
        WriteRegister(reg, Select(uint_, result, Constant(word & Field(52, 1) ? 0x3f800000 : ~0u), Constant(0)));
        return {};
    }
    const auto minmax_modes = Field(39, 4) | Field(44, 3) | Field(48, 2);
    const bool minmax_register = Matches(word, UINT64_C(0x5c60000000070000), arithmetic_registers | kSourceB | minmax_modes);
    const bool minmax_constant = Matches(word, UINT64_C(0x4c60000000070000), constant_arithmetic | minmax_modes);
    const bool minmax_immediate = Matches(word, UINT64_C(0x3860000000070000),
                                          arithmetic_registers | kImmediate | minmax_modes);
    if (minmax_register || minmax_constant || minmax_immediate) {
        const auto lhs = ReadRegister(src);
        const auto rhs = minmax_constant ? ReadConstantBank(word) :
            Result<Id>{minmax_register ? ReadRegister((word >> 20) & 255) : Constant(imm << 12)};
        if (!rhs) {
            return std::unexpected(rhs.error());
        }
        if (!lhs || !*rhs) {
            return Fail(Errc::kCorrupt, "Maxwell FMNMX reads an undefined register");
        }
        const auto a = FloatOperand(lhs, ftz, (word >> 48) & 1, (word >> 46) & 1);
        const auto b = FloatOperand(*rhs, ftz, (word >> 45) & 1, (word >> 49) & 1);
        const auto pred = (word >> 39) & 15;
        const auto result = pred == kAlways ? Ext(Glsl::kMinNumber, float_, {a, b}) :
                            pred == kNever ? Ext(Glsl::kMaxNumber, float_, {a, b}) :
                            Select(float_, PredicateValue(pred), Ext(Glsl::kMinNumber, float_, {a, b}),
                                   Ext(Glsl::kMaxNumber, float_, {a, b}));
        WriteRegister(reg, Bitcast(uint_, result));
        return {};
    }
    if (Matches(word, UINT64_C(0x5080000000070000), arithmetic_registers | Field(20, 4) | Field(46, 1) | Field(48, 1) | Field(50, 1))) {
        return SpecialFunction(word);
    }
    if (IsReduction(word)) {
        const auto operand = (word & Field(60, 1)) ? Result<Id>{ReadRegister((word >> 20) & 255)} : ReadConstantBank(word);
        if (!operand) return std::unexpected(operand.error());
        const auto input = *operand;
        if (!input) {
            return Fail(Errc::kCorrupt, "Maxwell RRO reads an undefined register");
        }
        WriteRegister(reg, word & Field(45, 1) ? Binary(Op::kBitwiseXor, uint_, input, Constant(0x80000000)) : input);
        if (reg != kZeroRegister) {
            range_reduced_[reg] = true;
        }
        return {};
    }
    constexpr auto select_fields = kDestination | kSourceA | Field(39, 4);
    const bool select_constant = Matches(word, 0x4ca0000000070000ull, select_fields | kCbufOperand);
    const bool select_register = Matches(word, 0x5ca0000000070000ull, select_fields | kSourceB);
    if (select_constant || select_register || Matches(word, 0x38a0000000070000ull, select_fields | kImmediate)) {
        const auto a = ReadRegister(src);
        const auto b = select_constant ? ReadConstantBank(word) :
            Result<Id>{select_register ? ReadRegister((word >> 20) & 255) : Constant(imm)};
        if (!b) return std::unexpected(b.error());
        if (!a || !*b) return Fail(Errc::kCorrupt, "Maxwell SEL reads an undefined register");
        WriteRegister(reg, Select(uint_, PredicateValue((word >> 39) & 15), a, *b));
        return {};
    }
    // IADD3.RS shifts the full intermediate sum, including the carry out of bit 31.
    if (Matches(word, 0x5cc0002000070000ull, kDestination | kSourceA | kSourceB | Field(39, 8))) {
        const auto a = ReadRegister(src);
        const auto b = ReadRegister((word >> 20) & 255);
        const auto c = ReadRegister((word >> 39) & 255);
        if (!a || !b || !c) return Fail(Errc::kCorrupt, "Maxwell IADD3.RS reads an undefined register");
        const auto sum = Binary(Op::kIAdd, uint_, a, b);
        const auto carry = Binary(Op::kULessThan, BoolType(), sum, a);
        const auto upper = Binary(Op::kShiftRightLogical, uint_, sum, Constant(16));
        const auto shifted = Binary(Op::kBitwiseOr, uint_, upper, Select(uint_, carry, Constant(65536), Constant(0)));
        WriteRegister(reg, Binary(Op::kIAdd, uint_, shifted, c));
        return {};
    }
    // LEA.HI PT, Rd, Ra, Rb, RZ, 31 adds Rb to the high word of Ra << 31.
    if (Matches(word, 0x5bdf7f81f0070000ull, kDestination | kSourceA | kSourceB)) {
        const auto a = ReadRegister(src);
        const auto b = ReadRegister((word >> 20) & 255);
        if (!a || !b) return Fail(Errc::kCorrupt, "Maxwell LEA.HI reads an undefined register");
        WriteRegister(reg, Binary(Op::kIAdd, uint_, Binary(Op::kShiftRightLogical, uint_, a, Constant(1)), b));
        return {};
    }
    if (Matches(word, 0x3828000000070000ull, kDestination | kSourceA | Field(20, 5) | Field(48, 1))) {
        const auto a = ReadRegister(src);
        if (!a) return Fail(Errc::kCorrupt, "Maxwell SHR reads an undefined register");
        const auto shift = word & Field(48, 1) ? Op::kShiftRightArithmetic : Op::kShiftRightLogical;
        WriteRegister(reg, Binary(shift, uint_, a, Constant(imm)));
        return {};
    }
    if (Matches(word, 0x364d000000070000ull, kDestination | kSourceA | kImmediate | Field(39, 8))) {
        const auto a = ReadRegister(src);
        const auto c = ReadRegister((word >> 39) & 255);
        if (!a || !c) return Fail(Errc::kCorrupt, "undefined Maxwell ICMP.GE.S32 input");
        const auto negative = Binary(Op::kSLessThan, BoolType(), Bitcast(int_, c), Bitcast(int_, Constant(0)));
        WriteRegister(reg, Select(uint_, negative, Constant(imm), a));
        return {};
    }
    if (Matches(word, 0x5cc6000000070000ull, kDestination | kSourceA | kSourceB | Field(39, 8))) {
        const auto a = ReadRegister(src);
        const auto b = ReadRegister((word >> 20) & 255);
        const auto c = ReadRegister((word >> 39) & 255);
        if (!a || !b || !c) return Fail(Errc::kCorrupt, "undefined Maxwell IADD3 input");
        WriteRegister(reg, Binary(Op::kISub, uint_, Binary(Op::kISub, uint_, a, b), c));
        return {};
    }
    if (Matches(word, 0x3b77006060070000ull, kDestination | kSourceA | kSourceB | Field(39, 8))) {
        // VMNMX.S32.S32.MX.MX
        const auto a = ReadRegister(src), b = ReadRegister((word >> 20) & 255), c = ReadRegister((word >> 39) & 255);
        if (!a || !b || !c) return Fail(Errc::kCorrupt, "undefined Maxwell VMNMX input");
        const auto pair = Ext(Glsl::kSMax, int_, {Bitcast(int_, a), Bitcast(int_, b)});
        WriteRegister(reg, Bitcast(uint_, Ext(Glsl::kSMax, int_, {pair, Bitcast(int_, c)})));
        return {};
    }
    if (!predicated_ && Matches(word, 0x4b5d8380000700ffull, kSourceA | kCbufOperand)) {
        const auto limit = ReadConstantBank(word);
        if (!limit) return std::unexpected(limit.error());
        const auto value = ReadRegister(src);
        if (!value) return Fail(Errc::kCorrupt, "undefined Maxwell ISET.GE.CC input");
        nonzero_cc_ = Binary(Op::kSLessThanEqual, BoolType(), Bitcast(int_, *limit), Bitcast(int_, value));
        return {};
    }
    constexpr auto iset_fields = kDestination | kSourceA | Field(44, 1);
    const bool iset_cbuf = Matches(word, 0x4b55038000070000ull, iset_fields | kCbufOperand);
    const bool iset_imm = Matches(word, 0x3655038000070000ull, iset_fields | kImmediate) ||
                          Matches(word, 0x365b038000070000ull, iset_fields | kImmediate);
    // Register ISET.EQ.AND with PT uses the same BF result encoding as
    // its cbuf and immediate forms. Equality compares the raw integer bits.
    const bool less_signed = Matches(word, 0x5b53038000070000ull, iset_fields | kSourceB);
    const bool not_equal = Matches(word, 0x5b5a038000070000ull, iset_fields | kSourceB);
    const bool equal_reg = Matches(word, 0x5b55038000070000ull, iset_fields | kSourceB);
    const bool positive = Matches(word, 0x5b5903800ff70000ull, iset_fields);
    const bool ge_unsigned = Matches(word, 0x5b5c038000070000ull, iset_fields | kSourceB);
    if (iset_cbuf || iset_imm || not_equal || less_signed || equal_reg || positive || ge_unsigned) {
        const auto a = ReadRegister(src);
        const auto b = iset_cbuf ? ReadConstantBank(word) :
            Result<Id>{iset_imm ? Constant(imm) : ReadRegister((word >> 20) & 255)};
        if (!b) return std::unexpected(b.error());
        if (!a || !*b) return Fail(Errc::kCorrupt, "Maxwell ISET reads an undefined register");
        const auto cmp = positive ? Binary(Op::kSLessThan, BoolType(), Bitcast(int_, *b), Bitcast(int_, a)) :
            less_signed ? Binary(Op::kSLessThan, BoolType(), Bitcast(int_, a), Bitcast(int_, *b)) :
            ge_unsigned ? Binary(Op::kULessThanEqual, BoolType(), *b, a) :
            Binary((word & Field(49, 1)) ? Op::kINotEqual : Op::kIEqual, BoolType(), a, *b);
        WriteRegister(reg, Select(uint_, cmp, Constant(word & Field(44, 1) ? 0x3f800000 : ~0u), Constant(0)));
        return {};
    }
    // HSETP2.EQ/GE.AND without H_AND. The two predicates receive
    // independent lane results, even when the operands are broadcast.
    constexpr auto half_predicate = Field(0, 6) | kSourceA | kSourceB | Field(28, 2) |
                                    Field(31, 1) | Field(47, 2);
    const bool half_eq = Matches(word, 0x5d20039000070000ull, half_predicate);
    if (half_eq || Matches(word, 0x5d2003b000070000ull, half_predicate)) {
        const auto a = ReadRegister(src), b = ReadRegister((word >> 20) & 255);
        if (!a || !b) return Fail(Errc::kCorrupt, "Maxwell HSETP2 reads an undefined register");
        for (unsigned lane = 0; lane < 2; ++lane) {
            const auto pred = (word >> (lane ? 0 : 3)) & 7;
            if (pred == 7) continue;
            const auto x = HalfOperand(a, static_cast<HalfInput>((word >> 47) & 3), lane);
            auto y = HalfOperand(b, static_cast<HalfInput>((word >> 28) & 3), lane);
            if (word & Field(31, 1)) {
                auto neg = NewId();
                Emit(body_, Op::kFNegate, {float_, neg, y});
                y = neg;
            }
            WritePredicate(pred, Binary(half_eq ? Op::kFOrdEqual : Op::kFOrdGreaterThanEqual, BoolType(), x, y));
        }
        return {};
    }
    // HSETP2 with a replicated F32 source and only the low predicate
    // destination enabled. The immediate uses the high ten bits of half.
    constexpr auto half_compare = kSourceA | Field(3, 3) | Field(39, 3);
    const bool le_one = Matches(word, UINT64_C(0x7e06803c0f070007), half_compare);
    const bool ge_minus_one = Matches(word, UINT64_C(0x7f0c803c2f070007), half_compare);
    if (le_one || ge_minus_one) {
        const auto a = ReadRegister(src);
        if (!a) return Fail(Errc::kCorrupt, "Maxwell HSETP2 reads an undefined register");
        const auto cmp = Binary(le_one ? Op::kFOrdLessThanEqual : Op::kFOrdGreaterThanEqual, BoolType(),
                                FloatOperand(a), FloatOperand(Constant(le_one ? 0x3f800000 : 0xbf800000)));
        const auto guard = PredicateValue((word >> 39) & 7);
        WritePredicate((word >> 3) & 7, Binary(Op::kLogicalAnd, BoolType(), cmp, guard));
        return {};
    }
    constexpr auto half_operands = arithmetic_registers | Field(47, 4);
    if (Matches(word, 0x7880000000070000ull, half_operands | kCbufOperand | Field(43, 1))) {
        return HalfArithmetic(word, HalfForm::kMulConstant);
    }
    if (Matches(word, 0x7080000000070000ull, half_operands | kCbufOperand | Field(39, 8) | Field(51, 4) | Field(56, 1))) {
        return HalfArithmetic(word, HalfForm::kFmaConstantFactor);
    }
    if (Matches(word, UINT64_C(0x7a80000000070000), half_operands | kCbufOperand | Field(43, 1) | Field(56, 1))) {
        return HalfArithmetic(word, HalfForm::kAddConstant);
    }
    if (Matches(word, UINT64_C(0x7a00000000070000), half_operands | kImmediate | Field(43, 1))) {
        return HalfArithmetic(word, HalfForm::kAddImmediate);
    }
    const auto half_register = half_operands | kSourceB | Field(28, 2) | Field(31, 1);
    if (Matches(word, UINT64_C(0x5d10000000070000), half_register | Field(43, 1))) {
        return HalfArithmetic(word, HalfForm::kAddRegister);
    }
    if (Matches(word, UINT64_C(0x6080000000070000),
                half_operands | kCbufOperand | Field(39, 8) | Field(52, 3) | Field(56, 1))) {
        return HalfArithmetic(word, HalfForm::kFmaConstantAddend);
    }
    if (Matches(word, UINT64_C(0x5d08000000070000), half_register)) {
        return HalfArithmetic(word, HalfForm::kMulRegister);
    }
    if (Matches(word, UINT64_C(0x7800000000070000), half_operands | kImmediate)) {
        return HalfArithmetic(word, HalfForm::kMulImmediate);
    }
    if (Matches(word, UINT64_C(0x5d00000000070000), half_register | Field(32, 1) | Field(35, 2) | Field(39, 8))) {
        return HalfArithmetic(word, HalfForm::kFmaRegister);
    }
    if (Matches(word, UINT64_C(0x7000000000070000), half_operands | kImmediate | Field(39, 8) | Field(51, 1) | Field(53, 2))) {
        return HalfArithmetic(word, HalfForm::kFmaImmediate);
    }
    if (stage_ == ShaderStage::kFragment && Matches(word, UINT64_C(0xe083ffbfcff7ff00), dst)) {
        if (!front_face_) {
            const auto pointer = NewId();
            front_face_ = NewId();
            Emit(declarations_, Op::kTypePointer, {pointer, kInput, BoolType()});
            Emit(declarations_, Op::kVariable, {pointer, front_face_, kInput});
            Emit(annotations_, Op::kDecorate, {front_face_, kBuiltIn, 17});  // FrontFacing
        }
        WriteRegister(reg, Select(uint_, Load(BoolType(), front_face_), Constant(UINT32_MAX), Constant(0)));
        return {};
    }
    if (stage_ == ShaderStage::kFragment &&
        Matches(word, UINT64_C(0xe003ff800ff7ff00), kDestination | Field(28, 10))) {
        const auto offset = static_cast<unsigned>((word >> 28) & 1023);
        const auto value = offset >= 0x70 && offset <= 0x7c && offset % 4 == 0 ?
                           Result<Id>{FragmentCoordinate((offset - 0x70) / 4)} : Interpolant(offset);
        if (!value) {
            return std::unexpected(value.error());
        }
        WriteRegister(reg, Bitcast(uint_, *value));
        return {};
    }
    if (stage_ == ShaderStage::kFragment &&
        Matches(word, UINT64_C(0xe043ff800007ff00), dst | kSourceB | Field(28, 10) | Field(51, 1))) {
        const auto offset = static_cast<unsigned>((word >> 28) & 1023);
        const auto scale = ReadRegister((word >> 20) & 255);
        if (!scale) {
            return Fail(Errc::kCorrupt, "Maxwell IPA multiplier reads an undefined register");
        }
        const auto value = Interpolant(offset);
        if (!value) {
            return std::unexpected(value.error());
        }
        const auto scaled = Binary(Op::kFMul, float_, *value, FloatOperand(scale));
        WriteRegister(reg, Bitcast(uint_, word & Field(51, 1) ? Saturate(scaled) : scaled));
        return {};
    }
    // Keep the integer zero flag local to this block. Reject ambiguous
    // producers instead of reusing an unrelated arithmetic result.
    if (Matches(word, 0x5ce0800000070affull, kSourceB) || Matches(word, 0x5ce0800000073affull, kSourceB)) {
        if (predicated_) return Fail(Errc::kUnsupported, "predicated Maxwell I2I.CC");
        const auto value = ReadRegister((word >> 20) & 255);
        if (!value) return Fail(Errc::kCorrupt, "undefined Maxwell I2I.CC input");
        nonzero_cc_ = Binary(Op::kINotEqual, BoolType(), value, Constant(0));
        if (carry_) Emit(body_, Op::kStore, {carry_, Constant(0)});
        return {};
    }
    if (Matches(word, 0x50a0038000070d07ull, Field(3, 3))) { // CSETP.NEU.AND Pn, PT, CC, PT
        if (!nonzero_cc_) return Fail(Errc::kUnsupported, "Maxwell CSETP without a local flag producer");
        WritePredicate((word >> 3) & 7, nonzero_cc_);
        return {};
    }
    const bool abs_int = Matches(word, 0x5ce2000000073a00ull, dst | source);
    const bool abs_float = Matches(word, 0x5cba000000072a00ull, dst | source);
    const bool round_zero = Matches(word, 0x5cb8018000070a00ull, dst | source);
    const bool byte_lane = Matches(word, UINT64_C(0x5cb8000000070200), dst | source | Field(41, 2));
    const bool convert_reg = byte_lane || abs_float || round_zero ||
                             Matches(word, UINT64_C(0x5cb8000000070a00), dst | source | signed_source);
    const bool convert_cbuf = Matches(word, UINT64_C(0x4cb8000000070a00), dst | cbuf | signed_source);
    const bool move_cbuf = Matches(word, UINT64_C(0x4c98078000070000), dst | cbuf);
    const bool move_reg = Matches(word, UINT64_C(0x5c98078000070000), dst | source);
    if (abs_int || convert_reg || convert_cbuf || move_cbuf || move_reg) {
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
        if (byte_lane) {
            const auto byte = NewId();
            Emit(body_, Op::kBitFieldUExtract, {uint_, byte, value, Constant(((word >> 41) & 3) * 8), Constant(8)});
            value = byte;
        }
        if (abs_int || abs_float) {
            const auto negative = Binary(Op::kSLessThan, BoolType(), Bitcast(int_, value), Bitcast(int_, Constant(0)));
            value = Select(uint_, negative, Binary(Op::kISub, uint_, Constant(0), value), value);
        }
        if (round_zero) {
            // Truncate to 24 significant bits so OpConvertUToF is exact.
            const auto msb = Ext(Glsl::kFindUMsb, uint_, {value});
            const auto large = Binary(Op::kULessThan, BoolType(), Constant(0xffffff), value);
            const auto shift = Select(uint_, large, Binary(Op::kISub, uint_, msb, Constant(23)), Constant(0));
            value = Binary(Op::kShiftLeftLogical, uint_, Binary(Op::kShiftRightLogical, uint_, value, shift), shift);
        }
        if (convert_cbuf || convert_reg) {
            const bool is_signed = (word & signed_source) != 0;
            const auto input = is_signed ? Bitcast(int_, value) : value;
            const auto converted = NewId();
            Emit(body_, is_signed ? Op::kConvertSToF : Op::kConvertUToF, {float_, converted, input});
            value = Bitcast(uint_, converted);
        }
        const auto input_reg = (word >> 20) & 255;
        const auto handle = move_cbuf ? ImageHandleSlot(word) :
                            move_reg && input_reg < kZeroRegister ? image_handles_[input_reg] : std::nullopt;
        const auto literal = input_reg == kZeroRegister ? std::optional<std::uint32_t>{0} : literals_[input_reg];
        WriteRegister(reg, value);
        if (move_reg && reg < kZeroRegister && !predicated_) literals_[reg] = literal;
        if (compute_ && reg < kZeroRegister && !predicated_) {
            image_handles_[reg] = handle;
        }
        return {};
    }

    const bool load = Matches(word, UINT64_C(0xefd87f800007ff00), dst | attribute | width);
    const bool store = Matches(word, UINT64_C(0xeff07f800007ff00), dst | attribute | width);
    if (stage_ == ShaderStage::kVertex && (load || store)) {
        // ALD/AST with constant attribute offset, no per-vertex index or relative address.
        const auto address = (word >> 20) & 0x3ff;
        const auto count = 1 + ((word >> 47) & 3);
        if (load && count == 1 && (address == 0x2f8 || address == 0x2fc)) {
            const bool vertex = address == 0x2fc;
            auto& variable = vertex ? vertex_index_ : input_;
            if (!variable) {
                const auto pointer = NewId();
                variable = NewId();
                Emit(declarations_, Op::kTypePointer, {pointer, kInput, int_});
                Emit(declarations_, Op::kVariable, {pointer, variable, kInput});
                Emit(annotations_, Op::kDecorate, {variable, kBuiltIn, vertex ? 42u : 43u});
            }
            // Vulkan already includes baseVertex and firstInstance. DrawArrays
            // stages the stream starting at firstVertex and draws from zero.
            auto value = Bitcast(uint_, Load(int_, variable));
            if (vertex) value = Binary(Op::kIAdd, uint_, value, UniformWord(2));
            WriteRegister(reg, value);
            return {};
        }
        if (store && address == 0x2c0 && count == 1) {
            const auto value = ReadRegister(reg);
            if (!value) return Fail(Errc::kCorrupt, "Maxwell clip distance reads an undefined register");
            if (!clip_distance_) {
                const auto array = NewId();
                const auto pointer = NewId();
                clip_distance_ = NewId();
                clip_element_ = NewId();
                Emit(declarations_, Op::kTypeArray, {array, float_, Constant(1)});
                Emit(declarations_, Op::kTypePointer, {pointer, kOutput, array});
                Emit(declarations_, Op::kTypePointer, {clip_element_, kOutput, float_});
                Emit(declarations_, Op::kVariable, {pointer, clip_distance_, kOutput});
                Emit(annotations_, Op::kDecorate, {clip_distance_, kBuiltIn, 3});  // ClipDistance
            }
            const auto ptr = NewId();
            Emit(body_, Op::kAccessChain, {clip_element_, ptr, clip_distance_, Constant(0)});
            Emit(body_, Op::kStore, {ptr, Bitcast(float_, value)});
            return {};
        }
        const auto start = load ? 0x80u : 0x70u;
        const auto end = load ? 0x180u : 0x80u + 4 * kMaxwellVaryingComponents;
        if (address < start || address % 4 || address + count * 4 > end || reg + count - 1 > kZeroRegister) {
            return Failf(Errc::kUnsupported, "unsupported Maxwell vertex attribute range at 0x{:x}", address);
        }
        for (unsigned i = 0; i < count; ++i) {
            const auto component = static_cast<std::uint32_t>((address - start) / 4 + i);
            if (load) {
                const auto location = component / 4;
                const auto type = vertex_classes_[location];
                const auto bit = static_cast<std::uint16_t>(1u << location);
                if (!(enabled_attrib_mask_ & bit)) {
                    // ALD moves raw bits. A missing NVN format has no integer type, so use
                    // float one for W unless an explicit integer input class was retained.
                    const bool integer = type == VertexClass::kSInt || type == VertexClass::kUInt;
                    const auto one = integer ? 1u : 0x3f800000u;
                    WriteRegister(reg + i, Constant(component % 4 == 3 ? one : 0u));
                    defaulted_attrib_mask_ |= bit;
                    continue;
                }
                if (type == VertexClass::kDisabled) {
                    return Failf(Errc::kInvalidArgument, "enabled vertex location {} has no format", location);
                }
                const auto scalar = type == VertexClass::kFloat ? float_ : type == VertexClass::kUInt ? uint_ : int_;
                auto& vector = type == VertexClass::kFloat ? vec4_ : type == VertexClass::kUInt ? uint4_ : int4_;
                auto& variable = vertex_inputs_[location];
                auto& loaded = vertex_values_[location];
                if (!variable) {
                    if (!vector) {
                        vector = NewId();
                        Emit(declarations_, Op::kTypeVector, {vector, scalar, 4});
                    }
                    const auto pointer = NewId();
                    variable = NewId();
                    loaded = NewId();
                    used_inputs_[location] = type;
                    Emit(declarations_, Op::kTypePointer, {pointer, kInput, vector});
                    Emit(declarations_, Op::kVariable, {pointer, variable, kInput});
                    Emit(annotations_, Op::kDecorate, {variable, kLocation, location});
                    Emit(entry_, Op::kLoad, {vector, loaded, variable});
                }
                const auto value = NewId();
                Emit(body_, Op::kCompositeExtract, {scalar, value, loaded, component % 4});
                WriteRegister(reg + i, scalar == uint_ ? value : Bitcast(uint_, value));
            } else {
                const auto value = ReadRegister(reg + i);
                if (value == 0) {
                    return Fail(Errc::kCorrupt, "Maxwell AST reads an undefined register");
                }
                if (component >= 4) {
                    const auto index = component - 4;
                    varyings_.set(index);
                    if (!predicated_) stores_[current_pc_].set(index);
                    const auto output = Varying(index);
                    const auto ptr = NewId();
                    Emit(body_, Op::kAccessChain, {varying_element_, ptr, output, Constant(index % 4)});
                    Emit(body_, Op::kStore, {ptr, Bitcast(float_, value)});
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
    if (!compute_ && (word >> 51) == (0xdf48000000000000ull >> 51)) return QuerySurface(word);
    if (stage_ == ShaderStage::kFragment && (word & 0xf7e0000000000000ull) == 0xd1a0000000000000ull) {
        return SampleThreeCoordinates(word, true);
    }
    if (!compute_ && (word & UINT64_C(0xf600000000000000)) == UINT64_C(0xd000000000000000)) {
        return Sample2D(word, true);
    }
    if (Matches(word, UINT64_C(0x38f0000000070000), kSourceA | Field(20, 7) | Field(41, 2))) {
        const auto bits = ReadRegister(SourceA(word));
        if (!bits) {
            return Fail(Errc::kCorrupt, "Maxwell R2P reads an undefined register");
        }
        const auto byte = static_cast<unsigned>((word >> 41) & 3);
        const auto mask = static_cast<unsigned>((word >> 20) & 127);
        for (unsigned pred = 0; pred < 7; ++pred) {
            if (mask & (1u << pred)) {
                const auto bit = Binary(Op::kBitwiseAnd, uint_, bits, Constant(std::uint32_t{1} << (byte * 8 + pred)));
                WritePredicate(pred, Binary(Op::kINotEqual, BoolType(), bit, Constant(0)));
            }
        }
        return {};
    }
    if (!compute_ && Matches(word, UINT64_C(0xc038000000000000), ~UINT64_C(0xfc38000000000000))) {
        return Sample2D(word, false);
    }
    if (Matches(word, UINT64_C(0x0400000000070000), Field(20, 32) | kSourceA | kDestination)) {
        const auto value = ReadRegister(SourceA(word));
        if (!value) {
            return Fail(Errc::kCorrupt, "Maxwell LOP32I reads an undefined register");
        }
        WriteRegister(Destination(word), Binary(Op::kBitwiseAnd, uint_, value, Constant(static_cast<std::uint32_t>(word >> 20))));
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
    if (!fragment_selectors_.empty() && pred != kAlways && IsCubeSample(word)) {
        const auto known = known_predicates_[pred & 7];
        if (known && *known == bool(pred & 8)) return {};
    }
    current_pc_ = pc;
    predicated_ = pred != kAlways;
    const auto merge = pred != kAlways ? BeginIf(PredicateValue(pred)) : 0;
    if (stage_ == ShaderStage::kFragment && (word & ~kPredicate) == UINT64_C(0xe33000000000000f)) {
        Emit(body_, Op::kKill, {});
        Emit(body_, Op::kLabel, {merge ? merge : NewId()});
        return {};
    }
    if (const auto status = LowerInstruction((word & ~kPredicate) | (kAlways << 16)); !status) {
        return Failf(status.error().code(), "Maxwell {} +0x{:x} (0x{:016x}): {}",
                     StageName(stage_), pc, word, status.error().message());
    }
    if (merge) {
        EndIf(merge);
    }
    if (!fragment_selectors_.empty()) {
        if (const auto key = PositiveUniform(word)) {
            const auto it = std::ranges::find(fragment_selectors_, *key, &MaxwellSelector::word);
            if (it != fragment_selectors_.end()) {
                known_predicates_[(word >> 3) & 7] = std::bit_cast<std::int32_t>(it->value) > 0;
            }
        }
    }
    return {};
}

Status Translator::LowerBlock(const Graph& graph, Pc pc, Id dispatch_pc) {
    known_predicates_ = {};
    image_handles_ = {};
    literals_ = {};
    nonzero_cc_ = 0;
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
            auto condition = PredicateValue(pred);
            if ((node.flow == Flow::kJump || node.flow == Flow::kExit) && (node.word & 31) == 13) {
                if (!nonzero_cc_) return Fail(Errc::kUnsupported, "Maxwell BRA.NEU without a local flag producer");
                condition = Binary(Op::kLogicalAnd, BoolType(), condition, nonzero_cc_);
            }
            target = Select(uint_, condition, target, Constant(node.next));
        }
        Emit(body_, Op::kStore, {dispatch_pc, target});
        return {};
    }
}

Status Translator::LowerFlow(const Graph& graph) {
    straight_line_ = !graph.dispatch && graph.leaders.size() == 1;
    mutable_registers_ = provenance_probe_ || graph.dispatch || graph.leaders.size() > 1 ||
        std::ranges::any_of(graph.instructions, [](const auto& entry) {
            const auto pred = Predicate(entry.second.word);
            return pred != kAlways && pred != kNever;
        });
    if (straight_line_) {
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

Status Translator::StoreGraphicsOutput() {
    // Maxwell packs all enabled color components first. The sample-mask
    // register occupies the next slot even when only depth is exported.
    if (fragment_depth_) {
        const auto depth = ReadRegister(color_words_ + 1);
        if (!depth) return Fail(Errc::kCorrupt, "undefined Maxwell fragment depth");
        Emit(body_, Op::kStore, {fragment_depth_, Bitcast(float_, depth)});
    }
    // Storage-only fragments have no color registers to validate or export.
    if (stage_ == ShaderStage::kFragment && !color_words_) return {};
    if (second_color_) {
        Words components{vec4_, NewId()};
        for (unsigned i = 4; i < 8; ++i) {
            const auto value = ReadRegister(i);
            if (!value) return Fail(Errc::kCorrupt, "undefined Maxwell secondary color");
            components.push_back(Bitcast(float_, value));
        }
        Emit(body_, Op::kCompositeConstruct, components);
        Emit(body_, Op::kStore, {second_color_, components[1]});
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
    // Compare the final fragment alpha before depth/stencil updates and
    // blending, even on depth-only draws. The reference is dynamic.
    if (stage_ == ShaderStage::kFragment && alpha_test_ != 8) {
        Id reject;
        if (alpha_test_ == 1) {  // NEVER
            reject = Binary(Op::kIEqual, BoolType(), Constant(0), Constant(0));
        } else {
            constexpr std::array comparisons{Op::kFOrdLessThan, Op::kFOrdEqual, Op::kFOrdLessThanEqual,
                                             Op::kFOrdGreaterThan, Op::kFOrdEqual, Op::kFOrdGreaterThanEqual};
            const auto ref = Bitcast(float_, UniformWord(offsetof(DriverConstants, alpha_ref) / 4));
            const auto comparison = Binary(comparisons[alpha_test_ - 2], BoolType(), output[3], ref);
            reject = comparison;  // NOTEQUAL rejects only ordered equality.
            if (alpha_test_ != 6) {
                reject = NewId();
                Emit(body_, Op::kLogicalNot, {BoolType(), reject, comparison});
            }
        }
        const auto merge = BeginIf(reject);
        Emit(body_, Op::kKill, {});
        Emit(body_, Op::kLabel, {merge});
    }
    if (!output_) return {};
    const auto vector = NewId();
    Emit(body_, Op::kCompositeConstruct, {vec4_, vector, output[0], output[1], output[2], output[3]});
    Emit(body_, Op::kStore, {output_, vector});
    return {};
}

// A flat component must have an actual store on every path. Propagate the
// components still unwritten at each PC and union at joins, including loop exits.
VaryingMask DefiniteOutputs(const Graph& graph, const std::map<Pc, VaryingMask>& stores, VaryingMask writes) {
    if (writes.none()) return {};
    std::map<Pc, VaryingMask> incoming{{kEntry, writes}};
    std::vector<Pc> pending{kEntry};
    while (!pending.empty()) {
        const auto pc = pending.back();
        pending.pop_back();
        auto missing = incoming.at(pc);
        if (const auto it = stores.find(pc); it != stores.end()) missing &= ~it->second;
        if (missing.none()) continue;
        const auto forward = [&](Pc next) {
            auto& prior = incoming[next];
            if ((missing & ~prior).none()) return;
            prior |= missing;
            if (next != kExit) pending.push_back(next);
        };
        const auto& node = graph.instructions.at(pc);
        if (node.flow == Flow::kIndirect) {
            for (auto target : graph.indirect_targets.at(pc)) forward(target);
        } else if (node.flow == Flow::kJump || node.flow == Flow::kExit) {
            forward(node.taken);
        }
        if (node.flow == Flow::kInstruction || node.flow == Flow::kSsy || Predicate(node.word) != kAlways) {
            forward(node.next);
        }
    }
    return writes & ~incoming[kExit];
}

Result<MaxwellShader> Translator::Run(std::span<const std::byte> code, std::span<const std::byte> header,
                                       std::span<const MaxwellSelector> selectors, std::uint32_t vertex_output_slots) {
    vertex_output_slots_ = vertex_output_slots;
    if (code.size() > UINT32_MAX - 32) {
        return Fail(Errc::kCorrupt, "Maxwell code span exceeds 32-bit addressing");
    }
    if (stage_ == ShaderStage::kFragment) {
        color_words_ = std::popcount(Read<std::uint32_t>(header, 0x48));
        if (!color_words_) output_ = 0;
        if (output_ && color_words_ == 8) {
            second_color_ = NewId();
            const auto ptr = NewId();
            Emit(declarations_, Op::kTypePointer, {ptr, kOutput, vec4_});
            Emit(declarations_, Op::kVariable, {ptr, second_color_, kOutput});
            Emit(annotations_, Op::kDecorate, {second_color_, kLocation, 1});
        }
        if (Read<std::uint32_t>(header, 0x4c) == 2) {
            fragment_depth_ = NewId();
            const auto ptr = NewId();
            Emit(declarations_, Op::kTypePointer, {ptr, kOutput, float_});
            Emit(declarations_, Op::kVariable, {ptr, fragment_depth_, kOutput});
            Emit(annotations_, Op::kDecorate, {fragment_depth_, kBuiltIn, 22}); // FragDepth
        }
        fragment_input_map_ = header.subspan(0x18, kMaxwellVaryingComponents / 4);
    }
    auto graph = BuildGraph(code, bank_one_);
    if (!graph) {
        return std::unexpected(std::move(graph.error()).WithContext(
            std::format("Maxwell {} CFG", StageName(stage_))));
    }
    if (compute_) {
        const auto& size = compute_->local_size;
        if (size[0] * size[1] * size[2] < 32) SpecializePartialWarp(*graph);
    }
    if (!selectors.empty()) {
        if (compute_ || selectors.size() > kMaxwellSelectorLimit) {
            return Fail(Errc::kInvalidArgument, "invalid Maxwell graphics specialization");
        }
        if (stage_ == ShaderStage::kVertex) Specialize(*graph, selectors);
        else fragment_selectors_ = selectors;
    }
    // TXQ has no dimension field and may precede the first sample/fetch.
    if (compute_ || stage_ == ShaderStage::kFragment) {
        for (const auto& [pc, node] : graph->instructions) {
            const auto word = node.word;
            const bool fetch = (word & 0xffe0000000000000ull) == 0xda40000000000000ull;
            if (Predicate(word) == kNever || (!fetch && !IsCubeSample(word))) continue;
            const auto handle = static_cast<unsigned>((word >> 36) & 0x1fff) * 4;
            if (handle >= kSampledHandleBase && handle < kSampledHandleBase + 8 * kMaxwellSampledSlots && !(handle % 8)) {
                (fetch ? fetch_hints_ : cube_hints_).set((handle - kSampledHandleBase) / 8);
            }
        }
    }
    if (std::ranges::any_of(graph->instructions, [](const auto& item) {
            const auto w = item.second.word;
            return IsGlobalAccess(w) || IsReduction(w) || IsMufu(w, 0) || IsMufu(w, 1);
        })) {
        BIWA_RETURN_IF_ERROR(AnalyzeRegisterFlow(*graph));
    }
    BIWA_RETURN_IF_ERROR(LowerFlow(*graph));
    if ((volumes_ & (sampled_arrays_ | sampled_2d_ | cubes_ | depth_slots_)).any() ||
        (sampled_arrays_ & (sampled_2d_ | cubes_ | depth_slots_)).any() ||
        (sampled_2d_ & (cubes_ | depth_slots_)).any() || (cubes_ & depth_slots_).any()) {
        return Fail(Errc::kUnsupported, "incompatible image types on one Maxwell texture slot");
    }
    if (!compute_) {
        for (unsigned slot = 0; slot < kMaxwellStorageSlots; ++slot) {
            if (buffer_vars_[slot] && !buffer_access_[slot].write) {
                Emit(annotations_, Op::kDecorate, {buffer_vars_[slot], 24}); // NonWritable
            }
        }
        BIWA_RETURN_IF_ERROR(StoreGraphicsOutput());
    }
    Emit(body_, Op::kReturn, {});
    Emit(body_, Op::kFunctionEnd, {});

    DeclareUniforms();
    const auto entry_label = NewId();
    Words spirv{0x07230203, compute_ || buffer_block_ptr_ || subgroup_ ? 0x00010300u : 0x00010000u, 0, next_id_, 0};
    Emit(spirv, Op::kCapability, {1});  // Shader
    if (subgroup_) {
        Emit(spirv, Op::kCapability, {61});  // GroupNonUniform
        Emit(spirv, Op::kCapability, {64});  // GroupNonUniformBallot
        Emit(spirv, Op::kCapability, {65});  // GroupNonUniformShuffle
    }
    if (clip_distance_) Emit(spirv, Op::kCapability, {32});  // ClipDistance
    if (uint2_ || image_query_) {
        Emit(spirv, Op::kCapability, {50});  // ImageQuery
    }
    if (extended_image_formats_) {
        Emit(spirv, Op::kCapability, {49});  // StorageImageExtendedFormats
    }
    if (glsl_) {
        Emit(spirv, Op::kExtInstImport, {glsl_, 0x4c534c47, 0x6474732e, 0x3035342e, 0});  // GLSL.std.450
    }
    Emit(spirv, Op::kMemoryModel, {0, 1});  // Logical, GLSL450
    constexpr std::uint32_t main_name = 0x6e69616d;
    constexpr std::array execution_models{0u, 4u, 5u};
    Words interfaces{execution_models[static_cast<unsigned>(stage_)], main_, main_name, 0};
    if (output_) {
        interfaces.push_back(output_);
    }
    if (second_color_) interfaces.push_back(second_color_);
    if (fragment_depth_) interfaces.push_back(fragment_depth_);
    if (lane_input_) interfaces.push_back(lane_input_);
    for (const auto input : compute_inputs_) {
        if (input) {
            interfaces.push_back(input);
        }
    }
    for (auto variable : vertex_inputs_) {
        if (variable) interfaces.push_back(variable);
    }
    if (input_) {
        interfaces.push_back(input_);
    }
    if (vertex_index_) interfaces.push_back(vertex_index_);
    if (clip_distance_) interfaces.push_back(clip_distance_);
    if (front_face_) interfaces.push_back(front_face_);
    for (auto varying : varying_ids_) {
        if (varying) {
            interfaces.push_back(varying);
        }
    }
    Emit(spirv, Op::kEntryPoint, interfaces);
    if (stage_ == ShaderStage::kFragment) {
        Emit(spirv, Op::kExecutionMode, {main_, 7});  // OriginUpperLeft
        if (fragment_depth_) Emit(spirv, Op::kExecutionMode, {main_, 12}); // DepthReplacing
    }
    if (compute_) {
        const auto& size = compute_->local_size;
        Emit(spirv, Op::kExecutionMode, {main_, 17, size[0], size[1], size[2]});  // LocalSize
    }
    spirv.insert(spirv.end(), annotations_.begin(), annotations_.end());
    spirv.insert(spirv.end(), declarations_.begin(), declarations_.end());
    Emit(spirv, Op::kFunction, {void_, main_, 0, fn_});
    Emit(spirv, Op::kLabel, {entry_label});
    spirv.insert(spirv.end(), variables_.begin(), variables_.end());
    spirv.insert(spirv.end(), entry_.begin(), entry_.end());
    spirv.insert(spirv.end(), body_.begin(), body_.end());
    return MaxwellShader{stage_, std::move(spirv), uniform_values_[0] != 0, uniform_values_[1] != 0,
                         std::move(uniform_words_), std::move(indexed_slots_), varyings_, compute_, image_access_, buffer_access_, cubes_, sampled_2d_, graphics_storage_, used_inputs_,
                         clip_distance_ != 0, depth_slots_, subgroup_, defaulted_attrib_mask_, varying_slots_,
                         stage_ == ShaderStage::kVertex ? DefiniteOutputs(*graph, stores_, varyings_) : VaryingMask{},
                         flat_inputs_, vertex_index_ != 0, folded_inputs_, sampled_arrays_, volumes_};
}

}  // namespace

Status ValidateMaxwellVaryings(const MaxwellShader& vertex, const MaxwellShader& fragment) {
    auto missing = fragment.flat_inputs & ~vertex.definite_outputs;
    for (unsigned i = 0; i < fragment.varyings.size(); ++i) {
        if (!fragment.varyings[i]) continue;
        const bool supplied = vertex.varying_slots & (1u << (i / 4));
        if (fragment.folded_inputs[i] == supplied) missing.set(i);
    }
    if (missing.none()) return {};
    std::string detail;
    for (unsigned i = 0; i < missing.size(); ++i) {
        if (missing[i]) detail += std::format(" a[{:#x}] ({}.{})", 0x80 + i * 4, i / 4, "xyzw"[i % 4]);
    }
    return Failf(Errc::kUnsupported, "Maxwell fragment inputs missing from paired vertex outputs:{}", detail);
}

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

std::vector<MaxwellUniformWord> VertexSelectors(std::span<const std::byte> image,
    std::span<const std::byte> constants, VertexClasses inputs, unsigned missing_storage) {
    if (ReadMaxwellStage(image) != ShaderStage::kVertex || image.size() > UINT32_MAX - 32) return {};
    auto graph = BuildGraph(image.subspan(kMaxwellHeaderSize), constants.first(std::min<std::size_t>(
        constants.size(), kMaxwellUniformBytes)));
    if (!graph) return {}; // Normal translation will report the CFG error.
    std::set<Pc> ambiguous;
    for (const auto& [pc, node] : graph->instructions) {
        auto w = node.word;
        if (Predicate(w) != kNever && Matches(w, 0x4c10800000000000ull, kPredicate | kSourceA | kCbufOperand | kDestination)) {
            auto base = BufferDriverWord(w, ShaderStage::kVertex);
            if (base && *base % 4 == 0 && (missing_storage & (1u << (*base / 4)))) ambiguous.insert(pc);
        }
        if (Predicate(w) == kNever || !Matches(w, 0xefd87f800000ff00ull,
            kPredicate | kDestination | Field(20, 10) | Field(47, 2))) continue;
        const auto address = unsigned(w >> 20 & 1023);
        for (unsigned i = 0; i <= ((w >> 47) & 3); ++i) {
            const auto loc = (address + i * 4 - 0x80) / 16;
            if (loc < inputs.size() && inputs[loc] == VertexClass::kDisabled) ambiguous.insert(pc);
        }
    }
    if (ambiguous.empty()) return {};
    std::vector<MaxwellUniformWord> result;
    unsigned budget = 32;
    for (const auto& [pc, edge] : SelectorEdges(*graph)) {
        const auto& node = graph->instructions.at(pc);
        if (node.flow == Flow::kInstruction) {
            if (!ambiguous.contains(pc)) continue;
        } else {
            // Ignore branches whose successors all reach the same disabled loads.
            auto successors = edge.table ? graph->indirect_targets.at(pc) : std::vector<Pc>{node.next, node.taken};
            if (successors.size() > budget) break;
            budget -= unsigned(successors.size());
            const auto first = Reachable(*graph, successors.front());
            if (std::ranges::none_of(std::span(successors).subspan(1), [&](Pc target) {
                const auto other = Reachable(*graph, target);
                return std::ranges::any_of(ambiguous, [&](Pc load) { return first.contains(load) != other.contains(load); });
            })) continue;
        }
        const auto add = [&](MaxwellUniformWord word) {
            if (std::ranges::find(result, word) == result.end()) result.push_back(word);
        };
        add(edge.word);
        if (edge.zero_test) add(*edge.zero_test);
        if (result.size() > kMaxwellSelectorLimit) return {};
    }
    return result;
}

std::vector<MaxwellUniformWord> FragmentCubeSelectors(std::span<const std::byte> image) {
    if (ReadMaxwellStage(image) != ShaderStage::kFragment) return {};
    const auto code = image.subspan(kMaxwellHeaderSize);
    std::array<std::optional<MaxwellUniformWord>, 7> candidates{};
    std::vector<MaxwellUniformWord> result;
    for (std::size_t pc = 8; pc + 8 <= code.size(); pc += 8) {
        if (pc % 32 == 0) continue;
        const auto word = Read<std::uint64_t>(code, pc);
        if (const auto key = PositiveUniform(word)) candidates[(word >> 3) & 7] = *key;
        const auto flag = Predicate(word) & 7;
        if (flag == kAlways || !IsCubeSample(word) || !candidates[flag]) continue;
        const auto key = *candidates[flag];
        if (std::ranges::find(result, key) == result.end()) result.push_back(key);
        if (result.size() == kMaxwellSelectorLimit) break;
    }
    return result;
}

Result<MaxwellShader> TranslateMaxwell(std::span<const std::byte> image, std::span<const std::byte> constants,
                                       VertexClasses inputs, std::span<const MaxwellSelector> selectors,
                                       std::optional<std::uint16_t> enabled_attrib_mask,
                                       std::uint32_t vertex_output_slots, bool export_color, unsigned alpha_test,
                                       std::uint32_t stencil_slots) {
    if (!alpha_test || alpha_test > 8) return Fail(Errc::kInvalidArgument, "invalid alpha test");
    auto stage = ReadMaxwellStage(image);
    if (!stage) {
        return std::unexpected(std::move(stage.error()));
    }
    if (*stage == ShaderStage::kFragment) {
        const auto colors = Read<std::uint32_t>(image, 0x48);
        const auto depth = Read<std::uint32_t>(image, 0x4c);
        if ((colors != 0xf && colors != 0xff && !(colors == 0 && (depth == 2 || !export_color) && alpha_test == 8)) ||
            (depth != 0 && depth != 2)) {
            return Fail(Errc::kUnsupported, "unsupported Maxwell fragment output mask");
        }
        export_color &= colors != 0;
    }
    const auto enabled = enabled_attrib_mask.value_or(EnabledAttribMask(inputs));
    return Translator(*stage, constants, {}, {}, inputs, enabled, export_color, alpha_test, stencil_slots)
        .Run(image.subspan(kMaxwellHeaderSize), image.first(kMaxwellHeaderSize), selectors, vertex_output_slots);
}

Result<MaxwellShader> TranslateMaxwellCompute(std::span<const std::byte> code, MaxwellComputeLayout layout,
    const std::array<MaxwellImageFormat, kMaxwellImageSlots>& formats, std::span<const std::byte> constants) {
    const auto [x, y, z] = layout.local_size;
    if (!x || !y || !z || x > 1024 || y > 1024 || z > 64 || x * y * z > 1024 ||
        layout.shared_bytes > 48 * 1024 || layout.shared_bytes % 4 != 0 || code.size() < 16 || code.size() % 8 != 0) {
        return Fail(Errc::kCorrupt, "invalid Maxwell compute launch metadata or instruction span");
    }
    return Translator(ShaderStage::kCompute, constants, layout, formats).Run(code);
}

}  // namespace biwa::graphics
