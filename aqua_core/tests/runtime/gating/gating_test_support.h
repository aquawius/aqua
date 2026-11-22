#ifndef AQUA_TESTS_RUNTIME_GATING_TEST_SUPPORT_H
#define AQUA_TESTS_RUNTIME_GATING_TEST_SUPPORT_H

// gating 测试共享 helper。

#include "aqua/runtime/gating/push_gate.h"

#include <memory>

namespace aqua::runtime {

inline std::shared_ptr<PushGate> make_gate()
{
    return std::make_shared<PushGate>();
}

} // namespace aqua::runtime

#endif // AQUA_TESTS_RUNTIME_GATING_TEST_SUPPORT_H
