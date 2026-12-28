// SPDX-License-Identifier: GPL-3.0-or-later
#include "disk_cache.h"

#include <algorithm>
#include <cstring>
#include "biwa/core/hex.h"

#include "biwa/core/file.h"

namespace biwa::graphics {
namespace {
constexpr std::size_t kShaderLimit = 16 * 1024 * 1024;

Sha256Digest Checksum(const std::string& identity, const std::string& name, std::span<const std::byte> data) {
    Sha256 hash;
    hash.Update(std::as_bytes(std::span(identity)));
    hash.Update(std::as_bytes(std::span(name)));
    hash.Update(data);
    return hash.Finish();
}

// Fixed-width words, independent of std::optional, struct padding and bitset layout.
struct Writer {
    std::vector<std::uint32_t> data;
    template<class T> void Word(T& value, unsigned = UINT32_MAX) {
        data.push_back(static_cast<unsigned>(value));
    }
};

struct Reader {
    std::span<const std::uint32_t> data;
    bool valid = true;
    template<class T> void Word(T& value, unsigned max = UINT32_MAX) {
        if (data.empty() || data.front() > max) {
            valid = false;
            return;
        }
        value = static_cast<T>(data.front());
        data = data.subspan(1);
    }
};

void Metadata(auto& io, MaxwellShader& shader) {
    io.Word(shader.stage, 2);
    io.Word(shader.reads_base_instance, 1);
    io.Word(shader.reads_frame_height, 1);
    io.Word(shader.clip_distance, 1);
    io.Word(shader.uses_subgroup, 1);
    io.Word(shader.reads_vertex_index, 1);
    io.Word(shader.defaulted_attrib_mask, UINT16_MAX);
    io.Word(shader.varying_slots);
    auto indexed = static_cast<unsigned>(shader.indexed_uniform_slots.size());
    io.Word(indexed, shader.stage == ShaderStage::kCompute ? 1u : kGraphicsIndexedBanks);
    shader.indexed_uniform_slots.resize(indexed);
    for (auto& slot : shader.indexed_uniform_slots) io.Word(slot, kMaxwellUniformSlots - 1);
    if (shader.stage == ShaderStage::kCompute) {
        if (!shader.compute) shader.compute.emplace();
        for (auto& size : shader.compute->local_size) io.Word(size);
        io.Word(shader.compute->shared_bytes);
    }
    for (auto& input : shader.inputs) io.Word(input, 3);
    const auto access = [&](auto& slots) {
        for (auto& slot : slots) {
            io.Word(slot.read, 1);
            io.Word(slot.write, 1);
            io.Word(slot.query, 1);
        }
    };
    access(shader.images);
    access(shader.buffers);
    const auto mask = [&]<std::size_t N>(std::bitset<N>& bits) {
        for (unsigned i = 0; i < N; i += 32) {
            auto word = static_cast<std::uint32_t>(((bits >> i) & std::bitset<N>(UINT32_MAX)).to_ulong());
            io.Word(word);
            bits |= std::bitset<N>(word) << i;
        }
    };
    mask(shader.varyings);
    mask(shader.definite_outputs);
    mask(shader.flat_inputs);
    mask(shader.folded_inputs);
    mask(shader.cubes);
    mask(shader.sampled_2d);
    mask(shader.sampled_2d_array);
    mask(shader.sampled_3d);
    mask(shader.graphics_storage);
    mask(shader.depth_compare_2d_array);
    auto count = static_cast<unsigned>(shader.uniform_words.size());
    io.Word(count, kMaxwellUniformBytes / 4);
    shader.uniform_words.resize(count);
    for (auto& word : shader.uniform_words) {
        io.Word(word.slot, kMaxwellUniformSlots - 1);
        io.Word(word.offset, kMaxwellUniformBytes - 4);
    }
}
}  // namespace

DiskCache::DiskCache(const std::filesystem::path& root, const Sha256Digest& device) {
    identity_ = BIWA_CACHE_VERSION + ToHex(device);
    directory_ = root / ToHex(Sha256Of(std::as_bytes(std::span(identity_))));
}

std::vector<std::byte> DiskCache::Load(const std::string& name, std::size_t limit) const {
    auto file = InputFile::Open(directory_ / name);
    Sha256Digest digest;
    if (!file || file->Size() <= digest.size() || file->Size() - digest.size() > limit) return {};
    std::vector<std::byte> data(file->Size() - digest.size());
    if (!file->ReadAt(0, std::as_writable_bytes(std::span(digest))) ||
        !file->ReadAt(digest.size(), data) || Checksum(identity_, name, data) != digest) return {};
    return data;
}

bool DiskCache::Save(const std::string& name, std::span<const std::byte> data) const {
    std::error_code error;
    std::filesystem::create_directories(directory_, error);
    if (error || data.empty()) return false;
    const auto digest = Checksum(identity_, name, data);
    std::vector<std::byte> blob(digest.size() + data.size());
    std::memcpy(blob.data(), digest.data(), digest.size());
    std::memcpy(blob.data() + digest.size(), data.data(), data.size());
    return WriteFileAtomic(directory_ / name, blob).has_value();
}

bool DiskCache::SavePipeline(std::span<const std::byte> data) const {
    return data.size() <= kPipelineLimit && Save("pipelines.bin", data);
}

std::vector<std::byte> DiskCache::LoadPipeline() const {
    return Load("pipelines.bin", kPipelineLimit);
}

bool DiskCache::SaveShader(const Sha256Digest& key, const MaxwellShader& shader) const {
    if (shader.spirv.size() > kShaderLimit / 4 || shader.uniform_words.size() > kMaxwellUniformBytes / 4) return false;
    Writer writer;
    auto copy = shader;
    Metadata(writer, copy);
    writer.data.insert(writer.data.end(), shader.spirv.begin(), shader.spirv.end());
    return writer.data.size() <= kShaderLimit / 4 && Save(ToHex(key) + ".shader", std::as_bytes(std::span(writer.data)));
}

std::optional<MaxwellShader> DiskCache::LoadShader(const Sha256Digest& key) const {
    auto bytes = Load(ToHex(key) + ".shader", kShaderLimit);
    if (bytes.empty() || bytes.size() % 4) return {};
    std::vector<std::uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), bytes.size());
    Reader reader{words};
    MaxwellShader shader{};
    Metadata(reader, shader);
    const auto code = reader.data;
    if (!reader.valid || code.size() < 6 || code[0] != 0x07230203 || !code[3] || code[4] != 0) return {};
    for (std::size_t i = 5; i < code.size();) {
        const auto length = code[i] >> 16;
        if (!length || length > code.size() - i) return {};
        i += length;
    }
    shader.spirv.assign(code.begin(), code.end());
    return shader;
}

}  // namespace biwa::graphics
