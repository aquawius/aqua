#ifndef AQUA_DIAGNOSTICS_LATENCY_LEDGER_H
#define AQUA_DIAGNOSTICS_LATENCY_LEDGER_H

// 延迟账本：把一条音频路径拆成**可命名、可相加**的几段，并回答一个问题：
// 这些段加起来，是否等于我们独立测到的总延迟？
//
// 存在理由：延迟预算最常见的失败不是"某一段变慢"，而是"有一段没人记账"。数字看起来
// 正常，加起来却对不上总和，于是所有人都不再相信这些数字。账本把"未归因"显式打印出来
// ——它应该接近 0；持续偏大就说明有环节没埋点，这个偏差本身就是诊断信息。
//
// 单位：**毫秒**。内部一律 frames / ns，只在快照边界换算一次（与 doc/diagnostics.md
// 的单位规则一致：frames 是算术事实，ms 是策略/展示）。
//
// 语义约定：
//   - 每个 stage 是一个**时间段**，同一层级的 stage 互不重叠；
//   - `unknown` 表示这一段没有埋点或本轮不适用（例如 PCM 会话没有重采样），
//     渲染成 "—"，**不参与求和**——把它当 0 会让"未归因"假性变小；
//   - `total_ms` 只在有**独立测量**时有效（客户端：到达→出声）；没有独立测量时
//     total = 各段之和，且 `total_measured = false`，账本仍然可读，但不能当作校验。

#include <cstddef>
#include <cstring>

namespace aqua::diagnostics {

inline constexpr std::size_t kMaxLedgerStages = 12;

struct LedgerStage {
    // 短名（渲染用）。必须指向静态存储（字符串字面量或全局常量），
    // LatencyLedger 不持有所有权，也不拷贝；调用方须保证 name 的生命周期
    // 不晚于本 LatencyLedger 实例，否则访问 name 即悬空引用。
    const char* name; // NOLINT(runtime/string)：诊断路径零拷贝，依赖静态字面量契约
    double ms = 0.0;
    bool known = false; // false = 未埋点/不适用，渲染为 "—"，不计入 sum
    // false = "参考值"：显示但不求和。用于**包在另一段内部**的量（例如解码时间
    // 属于 store 等待的一部分），把它加进去会重复计算。
    bool counted = true;
};

class LatencyLedger final {
public:
    // 追加一段（参与求和）。名字从字面量取，必须指向静态存储。
    void add(const char* name, double ms) noexcept
    {
        push(name, ms, true, true);
    }

    // 追加一段**参考值**：显示但不算进 sum。用于嵌套在别的段内部的量。
    void add_info(const char* name, double ms) noexcept
    {
        push(name, ms, true, false);
    }

    // 追加一段"未埋点/不适用"。它出现在渲染里但**不参与求和**，
    // 因为把未知当 0 会让 unaccounted 变成负数或假性变小。
    void add_unknown(const char* name) noexcept
    {
        push(name, 0.0, false, false);
    }

    void set_total(double ms) noexcept
    {
        total_ms_ = ms;
        total_measured_ = true;
    }

    [[nodiscard]] double sum_ms() const noexcept
    {
        double sum = 0.0;
        for (std::size_t i = 0; i < count_; ++i) {
            if (stages_[i].known && stages_[i].counted) {
                sum += stages_[i].ms;
            }
        }
        return sum;
    }

    // 独立总量－各段之和。没有独立总和时返回 0（此时 total 就是 sum，不该报"未归因"）。
    [[nodiscard]] double unaccounted_ms() const noexcept
    {
        return total_measured_ ? total_ms_ - sum_ms() : 0.0;
    }

    // 按名字取一段（capi 搬运用）。名字是静态字面量，比较的是字符串内容值。
    [[nodiscard]] const LedgerStage* find(const char* name) const noexcept
    {
        if (name == nullptr) {
            return nullptr;
        }
        for (std::size_t i = 0; i < count_; ++i) {
            if (std::strcmp(stages_[i].name, name) == 0) {
                return &stages_[i];
            }
        }
        return nullptr;
    }

    [[nodiscard]] const LedgerStage* stages() const noexcept { return stages_; }
    [[nodiscard]] std::size_t count() const noexcept { return count_; }
    [[nodiscard]] double total_ms() const noexcept
    {
        return total_measured_ ? total_ms_ : sum_ms();
    }
    [[nodiscard]] bool total_measured() const noexcept { return total_measured_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

    void clear() noexcept
    {
        count_ = 0;
        total_ms_ = 0.0;
        total_measured_ = false;
    }

private:
    void push(const char* name, double ms, bool known, bool counted) noexcept
    {
        if (count_ >= kMaxLedgerStages || name == nullptr) {
            return;
        }
        stages_[count_++] = LedgerStage { name, ms, known, counted };
    }

    LedgerStage stages_[kMaxLedgerStages] { };
    std::size_t count_ = 0;
    double total_ms_ = 0.0;
    bool total_measured_ = false;
};

} // namespace aqua::diagnostics

#endif // AQUA_DIAGNOSTICS_LATENCY_LEDGER_H
