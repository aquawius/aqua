#ifndef AQUA_APP_GUI_PRINTF_ATTR_H
#define AQUA_APP_GUI_PRINTF_ATTR_H

// printf 格式串编译期检查：MSVC 走 SAL（标在格式串参数上），GCC/Clang 走
// format(printf)（标在声明尾部）。format_printf / appendf 是全部 GUI 统计行
// 格式化的唯一入口（约 200 个调用点），%llu/%zu/%u 混用没有检查就是静默 UB。
#if defined(_MSC_VER)
#include <sal.h>
#define AQUA_PRINTF_FMT _Printf_format_string_
#define AQUA_PRINTF_ATTR(f, a)
#else
#define AQUA_PRINTF_FMT
#define AQUA_PRINTF_ATTR(f, a) __attribute__((format(printf, f, a)))
#endif

#endif // AQUA_APP_GUI_PRINTF_ATTR_H
