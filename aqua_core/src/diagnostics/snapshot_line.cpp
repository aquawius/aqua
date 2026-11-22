#include "aqua/diagnostics/snapshot_line.h"

#include "aqua/logger/logger.h"

#include <exception>
#include <utility>

namespace aqua::diagnostics {

SnapshotLine::SnapshotLine(std::string component_name)
    : component_name_(std::move(component_name))
{
    aqua::log_debug_fmt("event=diag.line_created component={}", component_name_);
}

void SnapshotLine::add_source(std::string name, SourceFn fn)
{
    // 先打日志再 move：避免为了一行 trace 而多抄一份 name。
    aqua::log_trace_fmt("event=diag.source_registered component={} source={}",
        component_name_, name);
    sources_.push_back(Source { std::move(name), std::move(fn) });
}

void SnapshotLine::log_debug() const
{
    if (!aqua::log_level_enabled(aqua::LogLevel::Debug)) {
        return;
    }
    const auto line = assemble();
    if (aqua::log_level_enabled(aqua::LogLevel::Trace)) {
        aqua::log_trace_fmt("event=diag.assembled component={} sources={}",
            component_name_, sources_.size());
    }
    aqua::log_debug(line);
}

// 每秒一条的紧凑诊断块：长跑时它是唯一的观测面，所以也要能在 info 级输出。
// debug 留给逐包 trace（那类输出会淹掉日志、拖慢收包）。
void SnapshotLine::log_info() const
{
    if (!aqua::log_level_enabled(aqua::LogLevel::Info)) {
        return;
    }
    aqua::log_info(assemble());
}

std::string SnapshotLine::assemble() const
{

    std::string line = component_name_ + " diag:";
    for (const auto& source : sources_) {
        try {
            const auto value = source.fn();
            // 空值表示"这项诊断当前不适用"（例如未开启的开关），不打印空块。
            if (value.empty()) {
                continue;
            }
            line.push_back(' ');
            line.append(source.name);
            line.push_back('{');
            line.append(value);
            line.push_back('}');
        } catch (const std::exception& e) {
            aqua::log_debug_fmt("event=diag.source_failed component={} source=\"{}\" err=\"{}\"",
                component_name_, aqua::log_quote(source.name), aqua::log_quote(format_exception_message(e)));
        } catch (...) {
            aqua::log_debug_fmt("event=diag.source_failed component={} source=\"{}\" err=unknown_exception",
                component_name_, aqua::log_quote(source.name));
        }
    }
    return line;
}

} // namespace aqua::diagnostics
