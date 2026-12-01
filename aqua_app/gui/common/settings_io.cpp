#include "settings_io.h"

#include <SDL3/SDL.h>

#include <aqua/logger/logger.h>

#include <atomic>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <system_error>
#include <utility>

namespace aqua::gui {
namespace {

    std::string trim(std::string text)
    {
        const auto is_space = [](char c) { return c == ' ' || c == '\t'; };
        std::size_t begin = 0;
        while (begin < text.size() && is_space(text[begin])) {
            ++begin;
        }
        std::size_t end = text.size();
        while (end > begin && is_space(text[end - 1])) {
            --end;
        }
        return text.substr(begin, end - begin);
    }

    std::filesystem::path utf8_path(const std::string& text)
    {
        std::u8string converted;
        converted.reserve(text.size());
        for (const char c : text) {
            converted.push_back(static_cast<char8_t>(c));
        }
        return std::filesystem::path(converted);
    }

    std::string environment_value(const char* name)
    {
    // SDL_getenv 与 GUI 其它 9 处读取环境变量保持一致：它直接读进程环境，
    // 不需要（也不能）取得 SDL_GetEnvironment 返回的**进程级单例**再释放。
    // 旧实现调用 SDL_DestroyEnvironment(SDL_GetEnvironment())：所有权契约里
    // SDL_DestroyEnvironment 只配对 SDL_CreateEnvironment，进程环境不属于
    // 调用方；当前 SDL 版本靠 "env == 全局对象就直接 return" 的守卫兜住了，
    // 但那是实现细节，不该被依赖。
        const char* value = SDL_getenv(name);
        return value != nullptr ? std::string(value) : std::string();
    }

    bool ensure_directory(const std::filesystem::path& dir, std::string& error)
    {
        if (dir.empty()) {
            return true;
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            error = "无法创建设置目录：" + aqua::format_system_error_message(ec);
            return false;
        }
        return true;
    }

} // namespace

std::string settings_data_dir(const char* app_id)
{
    // 测试/回归用：把存档根目录整体挪走，避免跑测试改到用户真实设置。
    // 约定：环境变量给的是**根目录**，真正的 app 目录是 <根>/<app_id>/（带尾部分隔符）；
    // 目录不存在就建——SDL 文件 API 不会自己建目录。
    const std::string env_base = environment_value("AQUA_GUI_DATA_DIR");
    if (!env_base.empty()) {
        std::string env_dir(env_base);
        if (env_dir.back() != '/' && env_dir.back() != '\\') {
            env_dir += '/';
        }
        env_dir += (app_id != nullptr && *app_id != '\0') ? app_id : "aqua";
        env_dir += '/';
        std::string ignored_error;
        (void)ensure_directory(utf8_path(env_dir), ignored_error);
        return env_dir;
    }
    static std::string cached_id;
    static std::string cached;
    const std::string id = (app_id != nullptr && *app_id != '\0') ? app_id : "aqua";
    if (id == cached_id && !cached.empty()) {
        return cached;
    }
    if (char* pref = SDL_GetPrefPath("aquawius", id.c_str()); pref != nullptr) {
        cached = pref; // 带尾部分隔符
        SDL_free(pref);
        std::string ignored_error;
        (void)ensure_directory(utf8_path(cached), ignored_error);
    } else if (const std::string local = environment_value("LOCALAPPDATA"); !local.empty()) {
        // SDL 的 PrefPath 在精简环境 / 某些沙箱里会失败；%LOCALAPPDATA% 仍可写。
        const std::string root = std::string(local) + "\\aquawius";
        std::string ignored_error;
        (void)ensure_directory(utf8_path(root), ignored_error);
        cached = root + "\\" + id + "\\";
        (void)ensure_directory(utf8_path(cached), ignored_error);
    } else {
        // 取不到用户目录（极度精简的环境 / 沙箱）：退到 exe 同目录，至少别丢设置。
        const char* base = SDL_GetBasePath();
        cached = std::string(base != nullptr ? base : "");
        SDL_free(const_cast<char*>(base));
    }
    cached_id = id;
    return cached;
}

std::string settings_file_path(const char* app_id)
{
    static std::string cached_id;
    static std::string cached;
    const std::string id = (app_id != nullptr && *app_id != '\0') ? app_id : "aqua";
    if (id == cached_id && !cached.empty()) {
        return cached;
    }
    const std::string dir = settings_data_dir(id.c_str());
    cached = dir.empty() ? std::string("settings.ini") : dir + "settings.ini";
    cached_id = id;
    return cached;
}

std::vector<SettingEntry> read_settings(const std::string& path)
{
    std::vector<SettingEntry> out;
    std::size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (data == nullptr) {
        return out;
    }
    const std::string text(static_cast<const char*>(data), size);
    SDL_free(data);

    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        std::string entry = trim(line);
        if (!entry.empty() && entry.back() == '\r') {
            entry.pop_back();
            entry = trim(entry);
        }
        if (entry.empty() || entry[0] == '#') {
            continue;
        }
        const std::size_t eq = entry.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        out.push_back(SettingEntry { trim(entry.substr(0, eq)), trim(entry.substr(eq + 1)) });
    }
    return out;
}

const std::string* find_setting(const std::vector<SettingEntry>& entries, std::string_view key)
{
    for (const SettingEntry& e : entries) {
        if (std::string_view(e.key) == key) {
            return &e.value;
        }
    }
    return nullptr;
}

bool parse_setting_int(const std::string& text, long& out)
{
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    // 溢出：strtol 返回 LONG_MAX/MIN 并置 errno=ERANGE。不检查的话
    // "99999999999999999999" 会被 clamp 悄悄改成一个看似合法的上限值。
    if (errno == ERANGE) {
        return false;
    }
    out = value;
    return true;
}

bool parse_setting_uint32(const std::string& text, std::uint32_t& out)
{
    if (text.empty()) {
        return false;
    }
    std::uint32_t value = 0;
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    const auto result = std::from_chars(begin, end, value, 10);
    if (result.ec != std::errc { } || result.ptr != end) {
        return false;
    }
    out = value;
    return true;
}

bool parse_setting_double(const std::string& text, double& out)
{
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    // **必须拒绝 nan/inf**：std::clamp(NaN, lo, hi) 恒返回 NaN（两个比较都 false），
    // 于是 `jb_stall_decay=nan` 会把 NaN 一路带进播放窗口配置，最后
    // static_cast<uint32_t>(NaN) 是 UB；`rounding=nan` 则让 ImGui 拿到 NaN 几何。
    // strtod 接受 "nan"/"inf"/"infinity"，所以这里显式挡掉。
    if (!std::isfinite(value)) {
        return false;
    }
    out = value;
    return true;
}

bool parse_setting_bool(const std::string& text, bool& out)
{
    if (text == "1" || text == "true" || text == "on") {
        out = true;
        return true;
    }
    if (text == "0" || text == "false" || text == "off") {
        out = false;
        return true;
    }
    long value = 0;
    if (parse_setting_int(text, value)) {
        out = (value != 0);
        return true;
    }
    return false;
}

void copy_cstr_utf8(char* dst, std::size_t cap, const std::string& src)
{
    if (cap == 0) {
        return;
    }
    // 按 **UTF-8 码点边界**截断：snprintf 的截断按字节，可能把一个三字节汉字
    // 切成"头 1~2 字节"，留下非法 UTF-8。client_name 是协议字段（服务端会原样
    // 记日志），设备名 / 主机名也可能带中文，半个码点会一路显示成 '?'。
    std::size_t n = src.size();
    if (n > cap - 1) {
        n = cap - 1;
        // 往回收：只要第 n 个字节是延续字节（10xxxxxx），说明切在码点中间。
        while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0u) == 0x80u) {
            --n;
        }
    }
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

void appendf(std::string& out, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    va_list measure;
    va_copy(measure, args);
    const int need = std::vsnprintf(nullptr, 0, fmt, measure);
    va_end(measure);
    if (need > 0) {
        const std::size_t at = out.size();
        out.resize(at + static_cast<std::size_t>(need) + 1);
        std::vsnprintf(out.data() + at, static_cast<std::size_t>(need) + 1, fmt, args);
        out.resize(at + static_cast<std::size_t>(need));
    }
    va_end(args);
}

bool settings_file_content_equals(const std::string& path, std::string_view content)
{
    std::size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (data == nullptr) {
        return false;
    }
    const bool equal = size == content.size()
        && (content.empty()
            || std::memcmp(data, content.data(), content.size()) == 0);
    SDL_free(data);
    return equal;
}

bool write_settings_atomic(const std::string& path, const std::string& content,
    std::string* error)
{
    if (error != nullptr) {
        error->clear();
    }
    const auto fail = [error](std::string message) {
        if (error != nullptr) {
            *error = std::move(message);
        }
        return false;
    };

    const auto parent = utf8_path(path).parent_path();
    std::string directory_error;
    if (!ensure_directory(parent, directory_error)) {
        return fail(directory_error);
    }

    // 临时文件名带进程内唯一后缀：两个实例 / 两次保存不会互相删掉对方的 .tmp。
    static std::atomic<std::uint64_t> seq { 0 };
    const std::string tmp = path + ".tmp." + std::to_string(SDL_GetTicksNS())
        + "." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    SDL_IOStream* file = SDL_IOFromFile(tmp.c_str(), "wb");
    if (file == nullptr) {
        const char* reason = SDL_GetError();
        return fail("无法创建临时文件 " + tmp + "："
            + (reason != nullptr ? reason : "未知错误"));
    }
    const std::size_t written = SDL_WriteIO(file, content.data(), content.size());
    std::string write_error;
    if (written != content.size()) {
        const char* reason = SDL_GetError();
        write_error = reason != nullptr ? reason : "写入被中断";
    }
    if (!SDL_CloseIO(file)) {
        const char* reason = SDL_GetError();
        if (write_error.empty()) {
            write_error = reason != nullptr ? reason : "未知错误";
        }
    }
    if (!write_error.empty()) {
        SDL_RemovePath(tmp.c_str());
        return fail("写入临时文件失败：" + write_error);
    }

    // SDL_RenamePath 在目标已存在时直接替换。失败时保留旧设置，绝不先删旧文件；
    // 被杀毒/另一个实例短暂占用时，明确报错比破坏性 fallback 更安全。
    if (SDL_RenamePath(tmp.c_str(), path.c_str())) {
        return true;
    }
    const std::string rename_error = SDL_GetError() != nullptr ? SDL_GetError() : "未知错误";
    SDL_RemovePath(tmp.c_str());
    return fail("无法替换设置文件 " + path + "：" + rename_error);
}

} // namespace aqua::gui
