// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include "biwa/core/sha256.h"
#include "biwa/graphics/maxwell.h"

namespace biwa::graphics {

// Only for trusted local caches. A checksum detects damage, not malicious code.
class DiskCache {
   public:
    static constexpr std::size_t kPipelineLimit = 64 * 1024 * 1024;
    DiskCache(const std::filesystem::path& root, const Sha256Digest& device);
    std::optional<MaxwellShader> LoadShader(const Sha256Digest& key) const;
    bool SaveShader(const Sha256Digest& key, const MaxwellShader& shader) const;
    std::vector<std::byte> LoadPipeline() const;
    bool SavePipeline(std::span<const std::byte> data) const;

   private:
    std::filesystem::path directory_;
    std::vector<std::byte> Load(const std::string& name, std::size_t limit) const;
    bool Save(const std::string& name, std::span<const std::byte> data) const;
    std::string identity_;
};

}  // namespace biwa::graphics
