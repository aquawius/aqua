#ifndef AQUA_UTIL_UTF8_UTF16_H
#define AQUA_UTIL_UTF8_UTF16_H

// UTF-8 <-> UTF-16 通用转换。
//
// 起源是 JNI 字符串边界（Java String 是 UTF-16，C API 需要标准 UTF-8），但转换
// 本身与 JNI / C API 无关，故放 util/ 而非 src/c_api/。Windows GUI 侧（日志编码
// 往返测试）同样需要它。
// GetStringUTFChars 返回的是 Modified UTF-8（NUL 编成 C0 80、补充平面字符编成
// 两个代理项），不能直接当标准 UTF-8 使用。这里显式转换，并让 host 测试覆盖
// NUL、代理对与非法码元；本头不依赖 jni.h。

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>

namespace aqua::util {

inline void append_utf8(std::string& out, std::uint32_t cp)
{
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// UTF-16 -> 标准 UTF-8。合法代理对编成 4 字节 UTF-8；孤立代理项替换为 U+FFFD。
// C API 的字符串参数是 NUL 结尾，无法无损表达内嵌 NUL，因此显式拒绝，避免
// “前半段有效、后半段被静默截断”。失败时 out 被清空。
template <typename Unit>
bool utf16_to_utf8(const Unit* data, std::size_t size, std::string& out)
{
    static_assert(sizeof(Unit) == sizeof(std::uint16_t), "UTF-16 unit must be 16-bit");
    out.clear();
    if (data == nullptr && size != 0) {
        return false;
    }
    if (size > out.max_size() / 3) {
        return false;
    }
    out.reserve(size * 3);
    for (std::size_t i = 0; i < size; ++i) {
        std::uint32_t cp = static_cast<std::uint16_t>(data[i]);
        if (cp == 0u) {
            out.clear();
            return false;
        }
        if (cp >= 0xD800u && cp <= 0xDBFFu) {
            if (i + 1 < size) {
                const std::uint32_t low = static_cast<std::uint16_t>(data[i + 1]);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                    ++i;
                } else {
                    cp = 0xFFFDu;
                }
            } else {
                cp = 0xFFFDu;
            }
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;
        }
        append_utf8(out, cp);
    }
    return true;
}

inline std::u16string utf8_to_utf16(std::string_view text)
{
    std::u16string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const auto byte = [&text](std::size_t at) {
            return static_cast<unsigned char>(text[at]);
        };
        const unsigned char first = byte(i);
        std::uint32_t cp = first;
        std::size_t length = 1;
        if (first < 0x80u) {
            // ASCII（包括 NUL）原样保留。
        } else if (first >= 0xC2u && first <= 0xDFu) {
            cp = first & 0x1Fu;
            length = 2;
        } else if (first >= 0xE0u && first <= 0xEFu) {
            cp = first & 0x0Fu;
            length = 3;
        } else if (first >= 0xF0u && first <= 0xF4u) {
            cp = first & 0x07u;
            length = 4;
        } else {
            out.push_back(u'\uFFFD');
            ++i;
            continue;
        }

        if (i + length > text.size()) {
            out.push_back(u'\uFFFD');
            ++i;
            continue;
        }
        bool valid = true;
        for (std::size_t j = 1; j < length; ++j) {
            const unsigned char next = byte(i + j);
            if ((next & 0xC0u) != 0x80u) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (next & 0x3Fu);
        }
        const std::uint32_t minimum = length == 1 ? 0u
            : length == 2                         ? 0x80u
            : length == 3                         ? 0x800u
                                                  : 0x10000u;
        if (!valid || cp < minimum || cp > 0x10FFFFu
            || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            out.push_back(u'\uFFFD');
            ++i;
            continue;
        }

        if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
        }
        i += length;
    }
    return out;
}

} // namespace aqua::util

#endif // AQUA_UTIL_UTF8_UTF16_H
