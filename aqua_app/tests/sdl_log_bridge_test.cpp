// SDL 日志桥契约：logger 就绪前的 SDL_Log 进早环、drain 时按原序补进 logger；
// 就绪后的 SDL_Log 直接转发。观测点是 GUI 日志缓冲（spdlog sink 的落点），
// 不依赖控制台 / 文件输出，级别映射一并钉住。

#include "log_buffer.h"
#include "log_sink.h"
#include "sdl_log_bridge.h"

#include <aqua/logger/logger.h>

#include <SDL3/SDL.h>
#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

std::vector<aqua::gui::LogLine> buffered_lines()
{
    std::vector<std::uint64_t> indices;
    aqua::gui::log_buffer().collect_indices(aqua::gui::kLogTrace, indices);
    std::vector<aqua::gui::LogLine> lines;
    for (const auto seq : indices) {
        aqua::gui::LogLine line;
        if (aqua::gui::log_buffer().line_at(seq, line)) {
            lines.push_back(std::move(line));
        }
    }
    return lines;
}

int find_line(const std::vector<aqua::gui::LogLine>& lines, const std::string& needle)
{
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].text.find(needle) != std::string::npos) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace

TEST(SdlLogBridge, EarlyLinesDrainInOrderAndLateLinesForwardDirectly)
{
    aqua::gui::install_sdl_log_bridge();
    SDL_Log("early bridge line alpha");
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "early bridge line beta");

    aqua::init_logger();
    aqua::set_log_level(aqua::LogLevel::Debug);
    aqua::gui::install_gui_log_sink();
    aqua::gui::drain_sdl_log_bridge();

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "late bridge line gamma");

    const auto lines = buffered_lines();
    const int alpha = find_line(lines, "sdl: early bridge line alpha");
    const int beta = find_line(lines, "sdl: early bridge line beta");
    const int gamma = find_line(lines, "sdl: late bridge line gamma");
    ASSERT_NE(alpha, -1);
    ASSERT_NE(beta, -1);
    ASSERT_NE(gamma, -1);
    // 早环按原序补进：alpha 先于 beta；drain 之后的直接转发排在最后。
    EXPECT_LT(alpha, beta);
    EXPECT_LT(beta, gamma);

    EXPECT_EQ(lines[static_cast<std::size_t>(alpha)].level_text, "info");
    EXPECT_EQ(lines[static_cast<std::size_t>(beta)].level_text, "warning");
    EXPECT_EQ(lines[static_cast<std::size_t>(gamma)].level_text, "error");

    aqua::shutdown_logger();
}
