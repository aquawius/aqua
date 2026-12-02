#ifndef AQUA_TEST_ACP_TEST_TEXT_H
#define AQUA_TEST_ACP_TEST_TEXT_H

// 测试共享 helper：Windows ACP→UTF-8 回归用的测试文本。logger 与 gui 两个测试
// 宿主测的是同一条契约——异常消息里的 ANSI 码页字节必须归一成 UTF-8——共用
// 同一份文本选择逻辑，避免两处各写一份还慢慢走样。
//
// 文本按当前 ACP 动态挑选：中文 ACP（936 等）跑真实场景文本（Windows 中文
// 系统错误消息），西欧 ACP（GitHub runner 的 1252）退回拉丁文样本——测试仍
// 覆盖「非 ASCII 的 ACP 字节 → UTF-8」的转换路径，而不是整例跳过。
//
// 有损检测是关键：WideCharToMultiByte 对表示不了的字符会替换成 '?' 并照样
// 返回成功（1252 上中文就变成 "??????????"，转换"通过"但测了个寂寞）。
// WC_NO_BEST_FIT_CHARS 禁掉最佳映射，配合 lpUsedDefaultChar 才能识别有损。

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cwchar>
#include <optional>
#include <string>
#include <utility>

namespace aqua::test {

struct AcpTestText {
    std::string acp_bytes;     // 喂给被测函数的输入：wide 按当前 ACP 编出的字节
    std::string expected_utf8; // 期望输出：wide 的 UTF-8 形态
};

inline std::optional<AcpTestText> make_acp_test_text()
{
    struct Candidate {
        const wchar_t* wide;
        const char* utf8;
    };
    static constexpr Candidate kCandidates[] = {
        { L"提供了一个无效的参数", "提供了一个无效的参数" },
        // 西欧 ACP 兜底样本：é / ü 都有精确映射，同样走非 ASCII 转换路径。
        { L"caf\xE9 M\xFCnster", "caf\xC3\xA9 M\xC3\xBCnster" },
    };
    for (const Candidate& candidate : kCandidates) {
        const int wide_len = static_cast<int>(std::wcslen(candidate.wide));
        const int required = ::WideCharToMultiByte(CP_ACP, 0, candidate.wide, wide_len,
            nullptr, 0, nullptr, nullptr);
        if (required <= 0) {
            continue;
        }
        std::string acp(static_cast<std::size_t>(required), '\0');
        BOOL used_default = FALSE;
        // 显式长度（不含结尾 NUL）+ 有损探测：used_default 置位说明当前 ACP
        // 只能用默认字符 '?' 凑数——这段文本对本 ACP 无效，换下一个候选。
        const int written = ::WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS,
            candidate.wide, wide_len, acp.data(), required, nullptr, &used_default);
        if (written <= 0 || used_default) {
            continue;
        }
        acp.resize(static_cast<std::size_t>(written));
        return AcpTestText { std::move(acp), candidate.utf8 };
    }
    return std::nullopt;
}

} // namespace aqua::test

#endif // _WIN32

#endif // AQUA_TEST_ACP_TEST_TEXT_H
