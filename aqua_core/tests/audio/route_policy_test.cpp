// 路由两根轴 + 静音尾部填充的契约。两者都是纯数据/纯函数，定价极低，
// 但一旦语义漂移，capture/playback 的降级与自动切回就会静默改变。

#include "aqua/audio/devices/audio_route.h"
#include "aqua/audio/devices/route_policy.h"
#include "aqua/audio/playback/fill_silence.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <optional>
#include <string>

namespace {

using aqua::audio::AudioDeviceId;
using aqua::audio::AudioRoute;
using aqua::audio::fill_silence_tail;
using aqua::audio::RouteIntentOwner;
using aqua::audio::RouteLossAction;
using aqua::audio::RoutePolicy;

TEST(AudioRouteTest, SystemRouteCarriesNoDeviceRequest)
{
    const auto route = AudioRoute::follow_system();
    EXPECT_TRUE(route.follows_system());
    EXPECT_FALSE(route.is_pinned());
    EXPECT_FALSE(route.endpoint_request().has_value())
        << "跟随系统时不能把空 id 当成绑定请求交给 backend";
}

TEST(AudioRouteTest, PinnedRouteCarriesTheDeviceAndEmptyIdsDegrade)
{
    const auto route = AudioRoute::pin(AudioDeviceId { "wasapi:{abc}" });
    EXPECT_FALSE(route.follows_system());
    EXPECT_TRUE(route.is_pinned());
    ASSERT_TRUE(route.endpoint_request().has_value());
    EXPECT_EQ(route.endpoint_request()->value(), "wasapi:{abc}");

    // 空 id 不是"绑定到空设备"：它必须退化成跟随系统。
    const auto empty = AudioRoute::from_optional(AudioDeviceId { });
    EXPECT_TRUE(empty.follows_system());
    EXPECT_FALSE(AudioRoute::from_optional(std::nullopt).is_pinned());
    const auto pinned = AudioRoute::from_optional(AudioDeviceId { "x" });
    EXPECT_TRUE(pinned.is_pinned());

    EXPECT_STREQ(aqua::audio::audio_route_authority_name(aqua::audio::AudioRouteAuthority::System),
        "system");
    EXPECT_STREQ(
        aqua::audio::audio_route_authority_name(aqua::audio::AudioRouteAuthority::Application),
        "application");
}

TEST(RoutePolicyTest, InitialPolicyComesFromTheRouteAndKeepsTheLossAction)
{
    const auto follow = RoutePolicy::from_route(AudioRoute::follow_system(),
        RouteLossAction::Fatal);
    EXPECT_EQ(follow.owner, RouteIntentOwner::None);
    EXPECT_TRUE(follow.follows_system());
    EXPECT_TRUE(follow.fatal_on_loss());

    const auto pinned = RoutePolicy::from_route(
        AudioRoute::pin(AudioDeviceId { "dev" }), RouteLossAction::FallbackToSystem);
    EXPECT_EQ(pinned.owner, RouteIntentOwner::User);
    ASSERT_TRUE(pinned.intent.has_value());
    EXPECT_EQ(pinned.intent->value(), "dev");
    EXPECT_FALSE(pinned.fatal_on_loss());
}

TEST(RoutePolicyTest, OnlyAUserIntentAutoReturns)
{
    EXPECT_FALSE(RoutePolicy::follow_system().auto_returns());
    EXPECT_FALSE(RoutePolicy::app_pinned(AudioDeviceId { "a" }).auto_returns());
    EXPECT_TRUE(RoutePolicy::user_pinned(AudioDeviceId { "u" }).auto_returns());
}

TEST(RoutePolicyTest, RestartTargetDependsOnTheIntentOwner)
{
    const auto actual = std::optional<AudioDeviceId> { AudioDeviceId { "actual" } };

    // 跟随系统：目标交给平台（nullopt），不钉任何设备。
    EXPECT_FALSE(RoutePolicy::follow_system().restart_target(actual).has_value());

    // 用户意图：始终回到 sticky 目标，即使当前实际落点是别的设备（降级回滚后）。
    const auto user = RoutePolicy::user_pinned(AudioDeviceId { "sticky" });
    ASSERT_TRUE(user.restart_target(actual).has_value());
    EXPECT_EQ(user.restart_target(actual)->value(), "sticky");

    // App 钉住：优先用记录过的落点；还没有记录时锚定当前实际设备。
    const auto app = RoutePolicy::app_pinned(AudioDeviceId { "first" });
    ASSERT_TRUE(app.restart_target(actual).has_value());
    EXPECT_EQ(app.restart_target(actual)->value(), "first");
    const auto app_empty = RoutePolicy { RouteIntentOwner::Application,
        RouteLossAction::FallbackToSystem, std::nullopt };
    ASSERT_TRUE(app_empty.restart_target(actual).has_value());
    EXPECT_EQ(app_empty.restart_target(actual)->value(), "actual");

    // 用户意图但目标缺失（理论上不该出现）：不猜，交给调用方。
    const auto user_empty = RoutePolicy { RouteIntentOwner::User,
        RouteLossAction::Fatal, std::nullopt };
    EXPECT_FALSE(user_empty.restart_target(actual).has_value());
}

TEST(RoutePolicyTest, DiagnosticProjectionIsStable)
{
    EXPECT_EQ(RoutePolicy::follow_system().diagnostic_code(), 0);
    EXPECT_EQ(RoutePolicy::app_pinned(AudioDeviceId { "a" }).diagnostic_code(), 1);
    EXPECT_EQ(RoutePolicy::user_pinned(AudioDeviceId { "u" }).diagnostic_code(), 2);
    EXPECT_EQ(RoutePolicy::user_pinned(AudioDeviceId { "u" }).label(), "preferred_device");
    EXPECT_EQ(aqua::audio::route_loss_action_name(RouteLossAction::Fatal), "fatal");
}

TEST(FillSilenceTest, OnlyTheUnwrittenTailIsFilled)
{
    std::array<std::byte, 8> output { };
    output.fill(std::byte { 0x5A });
    fill_silence_tail(output, 3, std::byte { 0x80 });
    EXPECT_EQ(output[2], std::byte { 0x5A }); // 已写部分不动
    for (std::size_t i = 3; i < output.size(); ++i) {
        EXPECT_EQ(output[i], std::byte { 0x80 });
    }

    // 写满 / 越界：no-op，不清掉真实音频。
    std::array<std::byte, 4> full { };
    full.fill(std::byte { 0x11 });
    fill_silence_tail(full, full.size(), std::byte { 0x00 });
    for (const auto b : full) {
        EXPECT_EQ(b, std::byte { 0x11 });
    }
    fill_silence_tail(full, full.size() + 10, std::byte { 0x00 });
    for (const auto b : full) {
        EXPECT_EQ(b, std::byte { 0x11 });
    }
}

} // namespace
