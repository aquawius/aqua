#include "aqua/audio/playback/playout_controller.h"

#include <algorithm>
#include <cstring>
#include <new>

namespace aqua::audio {

namespace {

int silence_byte_value(std::byte value) noexcept
{
    return static_cast<int>(std::to_integer<unsigned int>(value));
}

} // namespace

PlayoutController::PlayoutController(std::unique_ptr<net::PacketStore> store,
    std::uint32_t frame_count, std::uint32_t frame_bytes, std::byte silence_byte,
    PlayoutPolicyConfig policy) noexcept
    : store_(std::move(store))
    , policy_(policy)
    , capacity_slots_(static_cast<std::uint32_t>(store_->capacity_slots()))
    , frame_count_(frame_count)
    , frame_bytes_(frame_bytes)
    , slot_bytes_(frame_count * frame_bytes)
    , silence_byte_(silence_byte)
{
}

PlayoutController::~PlayoutController() = default;

std::expected<std::unique_ptr<PlayoutController>, AudioError>
PlayoutController::create(std::uint32_t capacity_slots, std::uint32_t frame_count,
    std::uint32_t frame_bytes, std::byte silence_byte, PlayoutPolicyConfig policy)
{
    if (capacity_slots == 0 || frame_count == 0 || frame_bytes == 0) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    auto store = net::PacketStore::create(capacity_slots);
    if (!store) {
        return std::unexpected(store.error() == net::PacketStoreCreateError::InvalidCapacity
                ? AudioError::InvalidArgument
                : AudioError::BackendFailed);
    }
    try {
        auto controller = std::unique_ptr<PlayoutController>(
            new PlayoutController(std::move(*store), frame_count, frame_bytes, silence_byte, policy));
        controller->current_slot_.assign(controller->slot_bytes_, silence_byte);
        return controller;
    } catch (const std::bad_alloc&) {
        return std::unexpected(AudioError::BackendFailed);
    }
}

net::PacketStorePushResult PlayoutController::push(std::uint16_t raw_sequence,
    std::uint32_t timestamp, std::uint32_t ssrc, std::uint8_t payload_type,
    std::span<const std::byte> payload, std::uint64_t arrival_ns) noexcept
{
    net::PacketStoreInput input;
    input.raw_sequence = raw_sequence;
    input.timestamp = timestamp;
    input.ssrc = ssrc;
    input.payload_type = payload_type;
    input.payload = payload;
    input.arrival_ns = arrival_ns;

    std::uint64_t extended = 0;
    auto result = store_->push(input, extended);
    if (result == net::PacketStorePushResult::Accepted) {
        consecutive_out_of_window_ = 0;
        consecutive_late_ = 0;
        if (!have_accepted_ || extended > highest_accepted_) {
            highest_accepted_ = extended;
            have_accepted_ = true;
        }
        // 起始锚定：首个被接受的包定义播放头。绝不从 0 开始。
        if (!clock_.seeded()) {
            clock_.seed(extended, frame_count_);
        }
        return result;
    }

    if (result == net::PacketStorePushResult::OutOfWindow) {
        ++pending_out_of_window_;
        ++consecutive_out_of_window_;
        consecutive_late_ = 0;
    }
    else if (result == net::PacketStorePushResult::Late) {
        ++pending_late_;
        ++consecutive_late_;
        consecutive_out_of_window_ = 0;
    }
    else {
        return result;
    }

    // 连续被拒说明时间线已经跳走。重锚后把这一包补投一次，让它落进新的窗口，
    // 否则触发重锚的那一包会被丢掉，播放头要等下一包才能重新锚定。
    const auto reason = policy_.reanchor_reason(consecutive_out_of_window_, consecutive_late_);
    if (reason != PlayoutReanchorReason::None) {
        reanchor(reason);
        // 重置后 store 的窗口是空的，这一包必然能进（除非本身非法）。
        // 补投必须走完整的"已接受"记账，否则播放头不会在新时间线上重新锚定。
        std::uint64_t retried_extended = 0;
        const auto retried = store_->push(input, retried_extended);
        if (retried == net::PacketStorePushResult::Accepted) {
            if (!have_accepted_ || retried_extended > highest_accepted_) {
                highest_accepted_ = retried_extended;
                have_accepted_ = true;
            }
            if (!clock_.seeded()) {
                clock_.seed(retried_extended, frame_count_);
            }
        }
        return retried;
    }
    return result;
}

net::PacketStorePushResult PlayoutController::push(std::uint16_t raw_sequence,
    std::uint8_t payload_type, std::span<const std::byte> payload,
    std::uint64_t arrival_ns) noexcept
{
    return push(raw_sequence, 0, 0, payload_type, payload, arrival_ns);
}

std::uint32_t PlayoutController::fill_silence(std::span<std::byte> output,
    std::uint32_t frames) const noexcept
{
    const auto bytes = static_cast<std::size_t>(frames) * frame_bytes_;
    if (bytes == 0 || bytes > output.size()) {
        return 0;
    }
    std::memset(output.data(), silence_byte_value(silence_byte_), bytes);
    return frames;
}

PlayoutController::SlotKind PlayoutController::load_next_slot() noexcept
{
    current_slot_valid_ = false;
    current_slot_arrival_ns_ = 0;
    const auto expected = clock_.sequence();
    const auto pulled = store_->pull(expected);
    switch (pulled.kind) {
    case net::PacketStorePullKind::Packet:
        if (pulled.packet.payload_size == slot_bytes_) {
            std::memcpy(current_slot_.data(), pulled.packet.payload_storage.data(), slot_bytes_);
            current_slot_valid_ = true;
            current_slot_arrival_ns_ = pulled.packet.arrival_ns;
            current_slot_kind_ = SlotKind::Valid;
            return current_slot_kind_;
        }
        // 尺寸不符：填静音，但既不记缺包也不记 marker，免得把发送端 bug
        // 伪装成网络丢包。
        current_slot_kind_ = SlotKind::WrongSize;
        return current_slot_kind_;
    case net::PacketStorePullKind::TimelineMarker:
        current_slot_kind_ = SlotKind::Marker;
        return current_slot_kind_;
    case net::PacketStorePullKind::Missing:
        break;
    }
    current_slot_kind_ = SlotKind::Missing;
    return current_slot_kind_;
}

PlayoutPullResult PlayoutController::pull(std::span<std::byte> output,
    std::uint64_t now_ns) noexcept
{
    PlayoutPullResult result;
    result.epoch = clock_.epoch();
    result.seeded = clock_.seeded();
    result.late = pending_late_;
    result.out_of_window = pending_out_of_window_;
    result.reanchor = pending_reanchor_;
    pending_late_ = 0;
    pending_out_of_window_ = 0;
    pending_reanchor_ = false;

    if (frame_bytes_ == 0 || slot_bytes_ == 0) {
        return result;
    }

    const auto complete_frames = static_cast<std::uint32_t>(output.size() / frame_bytes_);

    // 起步：未锚定或 prefill 不足时只输出静音，且**不推进播放头**。
    const bool ready = clock_.seeded()
        && policy_.ready_to_play(clock_.seeded(), started_, clock_.sequence(),
            have_accepted_ ? highest_accepted_ : 0);
    if (!ready) {
        result.holding = true;
        result.silence_frames = fill_silence(output, complete_frames);
        result.frames_filled = complete_frames;
        result.lead_slots = 0;
        return result;
    }

    started_ = true;
    std::uint32_t produced = 0;
    while (produced < complete_frames) {
        // 槽内偏移为 0 时，说明上一槽已播完，取下一槽。
        if (clock_.offset() == 0) {
            const auto kind = load_next_slot();
            // 静音槽的分类只在这里计一次（每个槽各计一次，不随帧数放大）。
            switch (kind) {
            case SlotKind::Missing:
                ++result.missing_slots;
                break;
            case SlotKind::Marker:
                ++result.marker_slots;
                break;
            case SlotKind::Valid:
            case SlotKind::WrongSize:
                break; // WrongSize 既不记缺包也不记 marker
            }
        }

        const auto remaining = clock_.frames_remaining_in_slot();
        const auto want = std::min<std::uint32_t>(complete_frames - produced, remaining);
        if (want == 0) {
            break; // 理论上不可达：remaining 为 0 时 offset 必然为 0
        }
        auto* dst = output.data() + static_cast<std::size_t>(produced) * frame_bytes_;
        if (current_slot_valid_) {
            const auto src_offset = static_cast<std::size_t>(clock_.offset()) * frame_bytes_;
            std::memcpy(dst, current_slot_.data() + src_offset,
                static_cast<std::size_t>(want) * frame_bytes_);
            // 刚开播这一槽：算一次"到达 → 开播"的年龄。
            if (result.play_age_ns == 0 && now_ns != 0 && current_slot_arrival_ns_ != 0
                && now_ns > current_slot_arrival_ns_) {
                result.play_age_ns = now_ns - current_slot_arrival_ns_;
            }
        }
        else {
            std::memset(dst, silence_byte_value(silence_byte_),
                static_cast<std::size_t>(want) * frame_bytes_);
            result.silence_frames += want;
        }
        produced += want;
        const auto crossed = clock_.advance(want);
        if (crossed != 0) {
            current_slot_valid_ = false; // 已跨槽，下次循环重新取
        }
    }

    result.frames_filled = produced;
    // 不足一帧的尾巴：填满，不计帧。
    if (static_cast<std::size_t>(produced) * frame_bytes_ < output.size()) {
        const auto tail = output.size() - static_cast<std::size_t>(produced) * frame_bytes_;
        std::memset(output.data() + static_cast<std::size_t>(produced) * frame_bytes_,
            silence_byte_value(silence_byte_), tail);
    }

    result.lead_slots = (have_accepted_ && highest_accepted_ >= clock_.sequence())
        ? static_cast<std::uint32_t>(highest_accepted_ - clock_.sequence())
        : 0;
    return result;
}

void PlayoutController::reanchor(PlayoutReanchorReason reason) noexcept
{
    store_->reset();
    current_slot_valid_ = false;
    current_slot_arrival_ns_ = 0;
    // 取消锚定并推进 epoch：等下一个被接受的包重新定义时间线。
    clock_.invalidate();
    highest_accepted_ = 0;
    have_accepted_ = false;
    consecutive_out_of_window_ = 0;
    consecutive_late_ = 0;
    ++reanchor_count_;
    last_reanchor_reason_ = reason;
    pending_reanchor_ = true;
}

void PlayoutController::reset() noexcept
{
    store_->reset();
    clock_.clear();
    clock_.reset_epoch();
    current_slot_valid_ = false;
    current_slot_arrival_ns_ = 0;
    highest_accepted_ = 0;
    have_accepted_ = false;
    consecutive_out_of_window_ = 0;
    consecutive_late_ = 0;
    pending_late_ = 0;
    pending_out_of_window_ = 0;
    pending_reanchor_ = false;
    reanchor_count_ = 0;
    last_reanchor_reason_ = PlayoutReanchorReason::None;
}

} // namespace aqua::audio
