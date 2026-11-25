#ifndef AQUA_RUNTIME_RUNTIME_CONFIG_H
#define AQUA_RUNTIME_RUNTIME_CONFIG_H

// runtime / CLI 层的兼容入口：默认值已经收口到 aqua/config/runtime_default.h。
// 本文件只保留 include 与类型/边界，不再定义默认常量。
//
// 默认值分组：
//   - 音频/Opus -> config/audio_default.h
//   - UDP 端口/包长 -> config/network_default.h
//   - 控制面端口/keepalive -> config/control_default.h
//   - playout -> config/playout_default.h
//   - runtime/dispatcher -> config/runtime_default.h
//   - 诊断/日志 -> config/diagnostics_default.h

#include "aqua/config/runtime_default.h"

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace aqua::config {

// 绑定地址与 dispatcher 默认值在 config/runtime_default.h。

} // namespace aqua::config

#endif // AQUA_RUNTIME_RUNTIME_CONFIG_H
