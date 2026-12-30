// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>

#include "biwa/nx/storage.h"
#include "biwa/runtime/module.h"
#include "audio_renderer.h"
#include "producer.h"
#include "save_data.h"
#include "shared_fonts.h"

namespace biwa::runtime {

struct NpadLifo {
    struct Record {
        std::uint64_t guard;
        std::uint64_t sampling_number;
        BiwaPadState pad;
        std::uint32_t attributes;
        std::uint32_t reserved;
    };
    std::uint64_t timestamp = 0;
    std::uint64_t capacity = 17;
    std::uint64_t tail = 0;
    std::uint64_t count = 0;
    std::array<Record, 17> records{};
};
static_assert(sizeof(NpadLifo) == 0x350 && offsetof(NpadLifo::Record, attributes) == 0x28);

class GuestMemory;
struct ControllerApplet;
struct AppletStorage;
struct IpcRequest;
struct IpcReply;
inline constexpr std::uint64_t kHidSharedMemorySize = 0x40000;
inline constexpr std::uint64_t kTimeSharedMemorySize = 0x1000;
enum class IpcService {
    kManager, kSettings, kFilesystem, kStorage, kTime, kSystemClock, kSteadyClock, kTimeZone, kApm, kApmSession,
    kAppletRoot, kAppletProxy, kAppletFunctions, kAppletLibrary, kAppletCommon, kAppletSelf, kAppletWindow,
    kAppletAudio, kAppletDisplay, kAppletDebug, kIdleEvent, kAppletMessageEvent, kAppletLaunchableEvent,
    kLibraryApplet, kManualResetEvent,
    kHid, kHidResource, kHidSharedMemory, kVibrationList,
    kViRoot, kViApplication, kBinder,
    kLogService, kLogger, kAddOnContent, kErrorContext, kParentalControlFactory, kParentalControl, kTimeSharedMemory,
    kAccount, kAppletStorage, kAppletStorageAccessor, kAccountManager,
    kViManagerRoot, kViManagerApplication, kViSystemRoot, kViSystemApplication, kViManagerDisplay, kViSystemDisplay,
    kDisplayVsyncEvent, kPlatformFonts, kFontSharedMemory, kAudioRendererManager,
    kAudioRenderer, kAudioRendererEvent, kTransferMemory, kAudioDevice, kSaveFilesystem, kSaveFile, kSaveDirectory,
    kMultimedia, kAudioOutManager, kAudioOut, kAudioOutEvent, kPlayReport,
};

// Protected by the IPC mutex. A reset can race the scheduler refresh after
// SendSyncRequest. Preserve delivery to guests registered before that signal.
struct ManualResetEvent {
    bool signalled = false;
    std::uint64_t generation = 0;

    void Signal() {
        signalled = true;
        ++generation;
    }
};

struct IpcEvent {
    [[nodiscard]] std::string_view Name() const;
    IpcService kind;
    std::weak_ptr<HeadlessAudioRenderer> renderer;
    std::shared_ptr<ManualResetEvent> event_signal{};
    std::weak_ptr<AudioOut> out{};
    std::uint64_t generation = 0;
};

// The decoded request identity and service result. No guest payload bytes are retained.
struct IpcCall {
    std::string_view service;
    std::string_view protocol;
    std::string_view message;
    std::optional<std::uint16_t> tag;
    std::optional<std::uint32_t> command;
    std::optional<std::uint32_t> domain_object;
    std::optional<std::uint32_t> binder_transaction;
    std::optional<std::array<std::uint64_t, 2>> romfs_read;  // Offset and byte count.
    std::string romfs_error;
    std::array<char, 8> requested_service{};
    std::optional<std::uint32_t> result;
    bool control = false;
    bool event_schedule_changed = false;

    [[nodiscard]] std::string_view Issue(std::uint32_t transport) const;
};

// Sessions belong to one headless process and are shared by all its loaded modules.
class Ipc {
   public:
    bool StartAudio(const std::filesystem::path& path, bool playback);
    bool FinishAudio(AudioOutputStats& stats);
    struct Connection {
        std::uint32_t result;
        std::uint32_t handle = 0;
    };

    Ipc(std::uint32_t bootstrap_thread_handle, std::array<char, 8> language_code, nx::StoragePtr romfs,
        std::uint64_t process_id, std::unique_ptr<const SharedFonts> font_overrides = {},
        std::uint64_t program_id = 0, std::filesystem::path save_directory = {}, bool ephemeral_save = false);

    [[nodiscard]] Connection ConnectToNamedPort(const GuestMemory& memory, std::uint64_t name_address);
    [[nodiscard]] std::uint32_t SendSyncRequest(GuestMemory& memory, std::uint32_t handle, std::uint64_t buffer,
                                                IpcCall* call = nullptr);
    [[nodiscard]] bool CloseHandle(std::uint32_t handle);
    [[nodiscard]] std::optional<IpcEvent> WaitEvent(std::uint32_t handle) const;
    [[nodiscard]] std::chrono::steady_clock::time_point EventDeadline(const IpcEvent& event) const;
    [[nodiscard]] std::uint32_t ClearEvent(std::uint32_t handle, bool reset);
    [[nodiscard]] Connection CreateTransferMemory(const GuestMemory& memory, std::uint64_t address,
                                                   std::uint64_t size, std::uint32_t permission);
    [[nodiscard]] std::optional<IpcService> SharedMemory(std::uint32_t handle) const;
    [[nodiscard]] BiwaWindowCrop ProducerCrop(std::uint32_t slot) const;
    [[nodiscard]] bool SampleNpad(GuestMemory& memory, std::uint64_t ticks, const BiwaPadState& pad);
    [[nodiscard]] std::uint32_t MapHidMemory(GuestMemory& memory, std::uint64_t address, bool unmap);
    [[nodiscard]] std::uint32_t MapFontMemory(GuestMemory& memory, std::uint64_t address, bool unmap);

   private:
    struct SessionObject {
        std::uint32_t id = 0;
        IpcService service = IpcService::kManager;
        bool registered = false;
        bool domain = false;
        std::shared_ptr<AudioOut> out;
        std::weak_ptr<AudioOut> out_event;
        std::shared_ptr<HeadlessAudioRenderer> renderer;
        std::weak_ptr<HeadlessAudioRenderer> renderer_event;
        std::shared_ptr<ManualResetEvent> event_signal{};
        std::map<std::uint32_t, std::uint32_t> decoder_rates{};
        std::uint64_t transfer_address = 0;
        std::uint64_t transfer_size = 0;
        SaveObject save{};
    };

    struct Session {
        std::uint32_t handle = 0;
        SessionObject* object = nullptr;
    };

    struct DomainObject {
        std::uint32_t id = 0;
        std::uint32_t owner = 0;
        IpcService service = IpcService::kManager;
        SaveObject save{};
        std::shared_ptr<AppletStorage> storage{};
        std::shared_ptr<ControllerApplet> applet{};
    };

    struct Layer {
        bool allocated = false;
        bool open = false;
        bool connected = false;
        ProducerCrops crops{};
        std::array<std::uint32_t, 2> references{};
    };

    [[nodiscard]] Session* Find(std::uint32_t handle);
    [[nodiscard]] bool HasHandle(std::uint32_t handle, IpcService service) const;
    [[nodiscard]] bool CloseLocked(std::uint32_t handle);
    void Detach(Session& session);
    [[nodiscard]] Connection Open(IpcService service, bool registered = false, SaveObject save = {});
    [[nodiscard]] Connection Open(SessionObject& object);
    [[nodiscard]] DomainObject* FindDomainObject(std::uint32_t owner, std::uint32_t id);
    [[nodiscard]] Layer* FindLayer(std::uint64_t id);
    [[nodiscard]] IpcReply StageDomainObject(IpcService service, SaveObject save = {}) const;
    [[nodiscard]] IpcReply OpenSaveObject(const IpcRequest& request, IpcService service, SaveObject save);
    void CloseDomainObjects(std::uint32_t owner);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> Dispatch(
        SessionObject& object, const IpcRequest& request, GuestMemory& memory, std::uint64_t address,
        std::unique_lock<std::mutex>& lock, IpcCall* call);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchControl(
        SessionObject& object, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchSettings(const IpcRequest& request) const;
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchFilesystem(
        const SessionObject& object, const IpcRequest& request, const GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchSave(
        IpcService service, const SaveObject& save, const IpcRequest& request, GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchStorage(const IpcRequest& request,
                                                                        GuestMemory& memory, IpcCall* call) const;
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchTime(IpcService service, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchControllerApplet(
        const DomainObject& object, const IpcRequest& request, IpcCall* call);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchApplet(
        const DomainObject& object, const IpcRequest& request, const GuestMemory& memory, IpcCall* call);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchDisplay(IpcService service, const IpcRequest& request);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchHid(const IpcRequest& request, GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchFonts(const IpcRequest& request, GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchAudioManager(
        const IpcRequest& request, const GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchAudioRenderer(
        SessionObject& session, const IpcRequest& request, GuestMemory& memory, IpcCall* call);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchAudioDevice(
        const IpcRequest& request, GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchAudioOut(
        SessionObject& session, const IpcRequest& request, GuestMemory& memory, IpcCall* call);
    [[nodiscard]] const SharedFonts& Fonts() const;
    [[nodiscard]] bool PublishNpad(GuestMemory& memory);
    [[nodiscard]] std::expected<IpcReply, std::uint32_t> DispatchBinder(const IpcRequest& request, const GuestMemory& memory);

    mutable std::mutex mutex_;
    SaveStore saves_;
    std::uint64_t program_id_;
    static constexpr std::size_t kMaxSessions = 64;
    std::array<Session, kMaxSessions> sessions_{};
    std::array<SessionObject, kMaxSessions> session_objects_{};
    std::array<DomainObject, 128> objects_{};
    std::array<std::uint32_t, 2> language_code_{};
    nx::StoragePtr romfs_;
    std::unique_ptr<const SharedFonts> font_overrides_;
    std::uint64_t process_id_;
    std::uint32_t bootstrap_thread_handle_;
    std::uint32_t next_handle_ = 0x10000;
    std::uint32_t next_domain_id_ = 1;
    std::uint32_t next_media_request_ = 1;
    std::array<std::uint32_t, 2> performance_configurations_{0x20003, 0x20003};
    std::uint32_t npad_styles_ = 0;
    std::uint32_t npad_ids_ = 0;
    bool npad_active_ = false;
    bool npad_full_key_detached_ = false;
    std::uint32_t npad_published_style_ = 0;
    // Player 1-8, handheld and the system controller, in shared memory order.
    std::array<std::weak_ptr<ManualResetEvent>, 10> npad_style_events_{};
    NpadLifo npad_lifo_;
    std::uint64_t npad_sample_number_ = 0;
    std::uint32_t npad_hold_type_ = 0;
    std::set<std::uint64_t> hid_mappings_;
    std::set<std::uint64_t> font_mappings_;
    bool initial_focus_pending_ = true;
    bool preselected_user_pending_ = true;
    std::uint32_t idle_time_extension_ = 0;
    bool display_open_ = false;
    std::chrono::steady_clock::time_point vsync_deadline_{};
    std::array<Layer, 2> layers_{};
    AudioMixer audio;
    std::jthread audio_worker_;  // Joined before session state or the mixer is destroyed.
};

}  // namespace biwa::runtime
