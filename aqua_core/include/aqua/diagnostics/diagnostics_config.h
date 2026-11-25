#ifndef AQUA_DIAGNOSTICS_DIAGNOSTICS_CONFIG_H
#define AQUA_DIAGNOSTICS_DIAGNOSTICS_CONFIG_H

// 诊断层的兼容入口：节奏默认值已收口到 config/diagnostics_default.h。
// 字段语义仍在 client/server diagnostics snapshot 头，读法/日志点位见 doc/diagnostics.md。

#include "aqua/config/diagnostics_default.h"

#include <chrono>
#include <cstdint>

namespace aqua::config {

// 诊断/日志节奏的默认值在 config/diagnostics_default.h。

} // namespace aqua::config

#endif // AQUA_DIAGNOSTICS_DIAGNOSTICS_CONFIG_H
