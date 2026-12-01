// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>

#include "biwa/graphics/frame.h"
#include "biwa/runtime/module.h"

namespace biwa::graphics {

// Guest addresses of opaque objects already set up by the launcher for this port.
struct NvnObjects {
    std::uint64_t device;
    std::uint64_t queue;
    std::uint64_t window;
    std::uint64_t command_buffer;
    std::uint64_t texture;
};

class NvnFrame {
   public:
    NvnFrame(FrameMode mode, NvnObjects objects);

    static std::span<const BiwaGuestThunk> Thunks();
    static BiwaNsoResult Bootstrap(BiwaCpu* cpu, BiwaNsoContext* context);

    [[nodiscard]] std::size_t frames() const { return frames_; }
    [[nodiscard]] const std::optional<Rgba8>& pixel() const { return pixel_; }
    [[nodiscard]] const std::optional<Error>& failure() const { return failure_; }
    void WaitForClose();

   private:
    struct Procedure {
        std::string_view name;
        BiwaGuestThunk invoke;
    };
    static constexpr std::size_t kProcedureCount = 8;
    static const std::array<Procedure, kProcedureCount> kProcedures;

    struct Clear {
        Rgba8 color{};
        std::uint32_t mask = 0;
        void Apply(Rgba8& destination) const;
    };

    using Handler = BiwaNsoResult (NvnFrame::*)(BiwaCpu&, BiwaNsoContext&);
    template <Handler handler>
    static BiwaNsoResult Invoke(BiwaCpu* cpu, BiwaNsoContext* context);
    BiwaNsoResult Lookup(BiwaCpu& cpu, BiwaNsoContext& context, std::uint64_t address, bool bootstrap);
    BiwaNsoResult GetProcAddress(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult AcquireTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult BeginRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SetRenderTargets(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult ClearColor(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult EndRecording(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult SubmitCommands(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult PresentTexture(BiwaCpu& cpu, BiwaNsoContext& context);
    BiwaNsoResult Stop(std::string_view operation, std::string_view reason);

    const FrameMode mode_;
    const NvnObjects objects_;
    bool acquired_ = false;
    bool submitted_ = false;
    bool recording_ = false;
    bool has_target_ = false;
    Clear recorded_;
    Rgba8 texture_color_{};
    std::uint64_t next_handle_ = 1;
    std::map<std::uint64_t, Clear> recordings_;
    std::size_t frames_ = 0;
    std::optional<VulkanFrame> target_;
    std::optional<Rgba8> pixel_;
    std::optional<Error> failure_;
};

}  // namespace biwa::graphics
