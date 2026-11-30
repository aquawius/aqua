#include "aqua/audio/playback/playout/playout_controller.h"
#include "pcm_concealer.h"

#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/logger/logger.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace aqua::audio {

// 播放实时线程日志：只在"掩盖 episode / 重锚 / target 变更"这类低频事件打，
// 默认关；Debug preset 打开。宏关闭时分支被预处理掉，RT 路径零成本。
#ifndef AQUA_CLIENT_RT_DEBUG_LOG
#define AQUA_CLIENT_RT_DEBUG_LOG 0
#endif

float PlayoutController::sample_at(std::span<const std::byte> buf, std::uint32_t i) const noexcept
{
    const auto offset = static_cast<std::size_t>(i) * bytes_per_sample_;
    if (bytes_per_sample_ == 0 || offset + bytes_per_sample_ > buf.size()) {
        return 0.0f;
    }
    const auto* p = buf.data() + offset;
    switch (sample_format_) {
    case SampleFormat::F32: {
        float v = 0.0f;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    case SampleFormat::S16: {
        std::int16_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return static_cast<float>(v) / 32768.0f;
    }
    case SampleFormat::S24: {
        const auto u = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0]))
            | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 8)
            | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 16);
        // 显式 24 位符号扩展：不用 u<<8>>8，避免依赖 u32→i32 超范围转换语义；
        // 数值与补码平台上的 u<<8>>8 完全一致。
        std::int32_t v = (u & 0x800000u) ? static_cast<std::int32_t>(u & 0x7FFFFFu) - 0x800000
                                         : static_cast<std::int32_t>(u & 0x7FFFFFu);
        return static_cast<float>(v) / 8388608.0f;
    }
    case SampleFormat::S32: {
        std::int32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return static_cast<float>(static_cast<double>(v) / 2147483648.0);
    }
    case SampleFormat::U8:
        return (static_cast<int>(std::to_integer<std::uint8_t>(p[0])) - 128) / 128.0f;
    case SampleFormat::Unknown:
        break;
    }
    return 0.0f;
}

void PlayoutController::set_sample(std::span<std::byte> buf, std::uint32_t i, float v) noexcept
{
    const auto offset = static_cast<std::size_t>(i) * bytes_per_sample_;
    if (bytes_per_sample_ == 0 || offset + bytes_per_sample_ > buf.size()) {
        return;
    }
    auto* p = buf.data() + offset;
    switch (sample_format_) {
    case SampleFormat::F32: {
        std::memcpy(p, &v, sizeof(v));
        return;
    }
    case SampleFormat::S16: {
        const auto scaled = std::clamp(v * 32767.0f, -32768.0f, 32767.0f);
        const auto s = static_cast<std::int16_t>(std::lround(scaled));
        std::memcpy(p, &s, sizeof(s));
        return;
    }
    case SampleFormat::S24: {
        const auto scaled = std::clamp(v * 8388607.0f, -8388608.0f, 8388607.0f);
        const auto s = static_cast<std::int32_t>(std::lround(scaled));
        const auto u = static_cast<std::uint32_t>(s) & 0x00FFFFFFu;
        p[0] = static_cast<std::byte>(u & 0xFF);
        p[1] = static_cast<std::byte>((u >> 8) & 0xFF);
        p[2] = static_cast<std::byte>((u >> 16) & 0xFF);
        return;
    }
    case SampleFormat::S32: {
        const auto clamped = std::clamp(static_cast<double>(v) * 2147483647.0,
            -2147483648.0, 2147483647.0);
        const auto s = static_cast<std::int32_t>(std::llround(clamped));
        std::memcpy(p, &s, sizeof(s));
        return;
    }
    case SampleFormat::U8: {
        const auto scaled = std::clamp(v * 127.0f + 128.0f, 0.0f, 255.0f);
        p[0] = static_cast<std::byte>(static_cast<std::uint8_t>(std::lround(scaled)));
        return;
    }
    case SampleFormat::Unknown:
        return;
    }
}

std::uint32_t PlayoutController::fade_frames() const noexcept
{
    const auto ms = policy_.config().pcm_fade_ms;
    if (ms <= 0.0) {
        return 0;
    }
    const auto frames = static_cast<std::uint32_t>(
        std::llround(ms * static_cast<double>(sample_rate_) / 1000.0));
    return std::min(frames, frame_count_);
}

std::uint32_t PlayoutController::pcm_conceal_cap_frames() const noexcept
{
    return concealer_ ? concealer_->cap_frames() : 0;
}

std::uint32_t PlayoutController::pcm_conceal_history_frames() const noexcept
{
    return concealer_ ? concealer_->history_window_frames() : 0;
}

std::uint32_t PlayoutController::pcm_conceal_template_frames() const noexcept
{
    return concealer_ ? concealer_->template_cap_frames() : 0;
}

std::uint64_t PlayoutController::opus_plc_cap_frames() const noexcept
{
    return static_cast<std::uint64_t>(policy_.config().max_plc_slots(packet_ms()))
        * static_cast<std::uint64_t>(frame_count_);
}

void PlayoutController::reset_conceal_state(bool clear_history) noexcept
{
    concealed_frames_ = 0;
    conceal_mode_ = ConcealMode::None;
    current_slot_conceal_frames_ = 0;
    hole_recovery_pending_ = false;
    if (concealer_) {
        if (clear_history) {
            concealer_->reset_history();
        } else {
            concealer_->end_episode();
        }
    }
}

void PlayoutController::push_real_slot_to_history() noexcept
{
    if (!pcm_conceal_configured() || !concealer_ || channels_ == 0
        || current_slot_.size() != slot_bytes_
        || real_frame_scratch_.size() != channels_) {
        return;
    }
    for (std::uint32_t f = 0; f < frame_count_; ++f) {
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            real_frame_scratch_[ch] = sample_at(current_slot_, f * channels_ + ch);
        }
        concealer_->push_real_frame(real_frame_scratch_.data());
    }
}

std::uint32_t PlayoutController::render_pcm_conceal(std::uint32_t frames) noexcept
{
    if (!concealer_ || channels_ == 0
        || conceal_scratch_.size() < static_cast<std::size_t>(frames) * channels_) {
        return 0;
    }
    const auto rendered = concealer_->render(conceal_scratch_.data(), frames);
    if (rendered == 0) {
        return 0;
    }
    conceal_mode_ = ConcealMode::Pcm;
    concealed_frames_ += rendered;
    return rendered;
}

std::uint32_t PlayoutController::write_pcm_conceal(std::span<std::byte> dst,
    std::uint32_t frames, std::uint32_t rendered) noexcept
{
    if (channels_ == 0 || bytes_per_sample_ == 0 || frame_bytes_ == 0) {
        return 0;
    }
    const auto max_frames = static_cast<std::uint32_t>(dst.size() / frame_bytes_);
    frames = std::min(frames, max_frames);
    rendered = std::min(rendered, frames);
    for (std::uint32_t f = 0; f < rendered; ++f) {
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            set_sample(dst, f * channels_ + ch,
                conceal_scratch_[static_cast<std::size_t>(f) * channels_ + ch]);
        }
    }
    if (frames > rendered) {
        std::memset(dst.data() + static_cast<std::size_t>(rendered) * frame_bytes_,
            silence_byte_value(silence_byte_),
            static_cast<std::size_t>(frames - rendered) * frame_bytes_);
    }
    return rendered;
}

// 接缝与恢复点的线性接入：前 fade 帧从每个声道给定的 start[ch] 过渡到 buf 原值。
// 按**声道**逐个处理——所有声道共用一个末样本会让右声道淡入到左声道的值
// （立体声第一次接缝就能听出来）。splice=false 时完全不做（硬拼接 A/B）。
void PlayoutController::splice_head(std::span<std::byte> buf, const float* start,
    std::uint32_t max_frames) noexcept
{
    if (!policy_.config().splice || start == nullptr || channels_ == 0
        || bytes_per_sample_ == 0 || frame_bytes_ == 0 || buf.empty()) {
        return;
    }
    auto fade = std::min({ max_frames, fade_frames(), frame_count_ });
    fade = std::min(fade, static_cast<std::uint32_t>(buf.size() / frame_bytes_));
    if (fade == 0) {
        return;
    }
    for (std::uint32_t f = 0; f < fade; ++f) {
        // t 在最后一个淡化帧到达 1：整个淡化窗是一段完整斜坡，末样本不被
        // 额外衰减（否则短包上整槽都会被按 (f/fade) 压低）。
        const float t = static_cast<float>(f + 1) / static_cast<float>(fade);
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            const auto index = f * channels_ + ch;
            const float cur = sample_at(buf, index);
            set_sample(buf, index, start[ch] * (1.0f - t) + cur * t);
        }
    }
}

void PlayoutController::apply_hole_recovery_splice() noexcept
{
    if (!hole_recovery_pending_) {
        return;
    }
    hole_recovery_pending_ = false;
    if (!policy_.config().splice || hole_recovery_last_.size() != channels_
        || current_slot_.size() != slot_bytes_) {
        return;
    }
    splice_head(current_slot_, hole_recovery_last_.data(), fade_frames());
}

// 槽缝与恢复点：
//  - Valid：先把**原始真实 PCM**推进历史，再做接缝淡化（历史绝不收掩盖输出）。
//  - Fill（PCM 掩盖）：Concealer 在 t=0 已做自己的 splice；这里不做整槽 1→0 斜坡，
//    只置 continuity_pending_，让下一段真实音频从掩盖末样本淡入。
//  - Plc（Opus）：沿用旧语义（槽内音频，接缝淡化，但不进历史）。
//  - Missing/WrongSize：输出静音，下一段真实音频从 0 淡入。
void PlayoutController::apply_slot_continuity(SlotKind kind) noexcept
{
    // 亚槽洞的 Valid 包：历史推进/episode 结束都推迟到 P==m（洞已补完），恢复
    // crossfade 也由 finalize_deferred_real_slot 用洞的真实末样本做——这里若再按
    // last_samples_ 做一次就会和洞恢复 seam 叠成 double crossfade。
    if (kind == SlotKind::Valid && real_slot_history_pending_) {
        return;
    }
    if (current_slot_.size() != slot_bytes_ || last_samples_.size() != channels_
        || channels_ == 0) {
        return;
    }
    if (kind == SlotKind::Valid) {
        push_real_slot_to_history();
    }
    const bool audio = (kind == SlotKind::Valid || kind == SlotKind::Plc
        || kind == SlotKind::Fill);
    if (!audio) {
        // 输出的是静音（Missing/Marker/WrongSize）：下一段真实音频必须从 0 淡入。
        std::fill(last_samples_.begin(), last_samples_.end(), 0.0f);
        continuity_pending_ = true;
        hole_recovery_pending_ = false;
        return;
    }
    if (kind == SlotKind::Fill) {
        // 掩盖槽的起点淡化由 PcmConcealer 完成（从真实末样本到历史）；这里不再
        // 施加整槽斜坡，也不把掩盖输出当作下一槽的语料。
        continuity_pending_ = true;
    } else if (continuity_pending_) {
        splice_head(current_slot_, last_samples_.data(), fade_frames());
        continuity_pending_ = false;
    } else {
        continuity_pending_ = false;
    }
    // 记录本槽每个声道的末样本，作为下一槽淡入的起点。Fill 槽的末样本可能是
    // cap 后的 0（自然淡入）。
    for (std::uint32_t ch = 0; ch < channels_; ++ch) {
        last_samples_[ch] = sample_at(current_slot_, (frame_count_ - 1) * channels_ + ch);
    }
}

// 亚槽洞结算：调用时 P 已到真实包精确起点 m。洞的模板只可能来自 m 之前的真实
// 历史（defer 期间没有 push/note），所以这里是"先结束 episode、再收真实语料、
// 最后恢复 splice"的唯一顺序点。
void PlayoutController::finalize_deferred_real_slot() noexcept
{
    if (!real_slot_history_pending_) {
        return;
    }
    real_slot_history_pending_ = false;
    // reset_conceal_state 会清 hole_recovery_pending_，恢复决定必须在它之前取。
    const bool recovery = hole_recovery_pending_ || continuity_pending_;
#if AQUA_CLIENT_RT_DEBUG_LOG
    if (concealed_frames_ != 0) {
        log_debug_fmt(
            "event=playout.conceal_end expected_slots={} concealed_frames={} "
            "run_slots={} mode={} deferred=1",
            clock_.sequence(), concealed_frames_, consecutive_plc(), deferred_real_mode_);
    }
#endif
    reset_conceal_state(false); // 洞 episode 到此结束：下一槽级缺口从 t=0/cap 重开
    push_real_slot_to_history(); // 原始真实 PCM，必须在恢复 splice 改写 current_slot_ 前
    if (recovery) {
        // 用洞的实际末样本（PCM fill 末样本 / 静音 0 / PLC 末样本）做唯一一次
        // 恢复 crossfade；不叠加 apply_slot_continuity 的槽尾淡入。
        splice_head(current_slot_, hole_recovery_last_.data(), fade_frames());
    }
    continuity_pending_ = false;
    if (channels_ != 0 && frame_count_ != 0 && last_samples_.size() == channels_
        && current_slot_.size() == slot_bytes_) {
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            last_samples_[ch]
                = sample_at(current_slot_, (frame_count_ - 1) * channels_ + ch);
        }
    }
}

} // namespace aqua::audio
