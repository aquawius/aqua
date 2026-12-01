#include "aqua/runtime/client_runtime.h"
#include "aqua/runtime/server_runtime.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <utility>

namespace {

template <typename T>
concept ExposesClientTestApi = requires(T& value,
                                   std::unique_ptr<aqua::audio::PlaybackManager> playback, std::function<void()> task) {
    value.set_test_playback(std::move(playback));
} || requires(T& value) {
    value.test_playout_controller();
} || requires(T& value) {
    value.test_source_clock();
} || requires(T& value) {
    value.test_push_gate();
} || requires(T& value) {
    value.test_playout_controller_weak();
} || requires(T& value) {
    value.test_source_clock_weak();
} || requires(T& value, std::function<void()> task) {
    value.test_post_on_receive_strand(std::move(task));
} || requires(T& value, std::function<void()> hook) {
    value.set_test_arrival_observer_hook(std::move(hook));
} || requires(const T& value) {
    value.test_receive_lifetime_allows_receive();
} || requires(T& value, std::uint64_t age_ns) {
    value.test_accumulate_playout_age(age_ns);
} || requires(const T& value) {
    value.test_playout_age_p99_ms();
};

template <typename T>
concept ExposesServerTestApi = requires(T& value,
                                   std::unique_ptr<aqua::audio::CaptureManager> capture) {
    value.set_test_capture(std::move(capture));
} || requires(T& value, std::span<const std::byte> input, std::size_t frame_bytes, aqua::audio::SampleRateConverter::Progress progress) {
    value.test_record_resample_progress(input, frame_bytes, progress);
};

static_assert(!ExposesClientTestApi<aqua::runtime::ClientRuntime>);
static_assert(!ExposesServerTestApi<aqua::runtime::ServerRuntime>);

TEST(RuntimePublicApiContractTest, TestOnlyAccessorsAreNotPublic)
{
    SUCCEED();
}

} // namespace
