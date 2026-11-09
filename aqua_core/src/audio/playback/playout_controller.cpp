#include "aqua/audio/playback/playout_controller.h"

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
    std::uint32_t frame_count, std::uint32_t frame_bytes, std::byte silence_byte) noexcept
    : store_(std::move(store))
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
    std::uint32_t frame_bytes, std::byte silence_byte)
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
        return std::unique_ptr<PlayoutController>(
            new PlayoutController(std::move(*store), frame_count, frame_bytes, silence_byte));
    } catch (const std::bad_alloc&) {
        return std::unexpected(AudioError::BackendFailed);
    }
}

net::PacketStorePushResult PlayoutController::push(std::uint16_t raw_sequence,
    std::uint8_t payload_type, std::span<const std::byte> payload,
    std::uint64_t arrival_ns) noexcept
{
    net::PacketStoreInput input;
    input.raw_sequence = raw_sequence;
    input.payload_type = payload_type;
    // PCM identity：一个包正好是一帧。
    input.payload = payload;
    input.arrival_ns = arrival_ns;
    return store_->push(input);
}

PlayoutPullResult PlayoutController::pull(std::span<std::byte> output) noexcept
{
    PlayoutPullResult result;
    if (slot_bytes_ == 0) {
        return result;
    }
    const auto slots = static_cast<std::uint32_t>(output.size() / slot_bytes_);
    std::size_t offset = 0;
    for (std::uint32_t slot = 0; slot < slots; ++slot) {
        auto* dst = output.data() + offset;
        const auto pulled = store_->pull(play_sequence_);
        ++play_sequence_;

        const bool marker = pulled.kind == net::PacketStorePullKind::TimelineMarker;
        const bool packet = pulled.kind == net::PacketStorePullKind::Packet;
        if (packet && pulled.packet.payload_size == slot_bytes_) {
            std::memcpy(dst, pulled.packet.payload_storage.data(), slot_bytes_);
        }
        else {
            // 缺包 / marker / 尺寸不符：一律填静音，且时间线照样前进。
            // marker 与丢包的区别只在计数上——这正是它们在线上的区别。
            std::memset(dst, silence_byte_value(silence_byte_), slot_bytes_);
            result.silence_frames += frame_count_;
            if (marker) {
                ++result.marker_slots;
            }
            else if (!packet) {
                ++result.missing_slots;
            }
            // 到这里只剩"是包但尺寸不符"：静音照填，但既不记缺包也不记 marker，
            // 免得把发送端 bug 伪装成网络丢包。
        }
        offset += slot_bytes_;
        result.frames_filled += frame_count_;
    }
    // 不足一帧的尾巴：填满，但不计入 frames_filled（它不是完整的一帧）。
    if (offset < output.size()) {
        std::memset(output.data() + offset, silence_byte_value(silence_byte_),
            output.size() - offset);
    }
    return result;
}

} // namespace aqua::audio
