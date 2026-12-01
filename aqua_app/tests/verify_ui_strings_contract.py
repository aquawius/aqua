#!/usr/bin/env python3
# UI 字符串契约（i18n 预处理防回归）：
#   去注释后，CJK 字符串字面量只允许出现在
#     · gui/common/ui_strings.cpp（目录本体）；
#     · RATCHET 白名单文件，且数量 <= 基线（棘轮：只准减少，不准增加）。
#   其余 gui 源文件一律 0——用户可见文案必须走 UiStringId 目录。
# 白名单 = 内容层（表单/对话框/卡片/统计/会话状态措辞）：措辞仍随 Android 权威口径
# 调整，随未来 i18n 正题一起抽取；棘轮保证它们不增长。
# 用法：verify_ui_strings_contract.py <repo-root>；--measure 只打印每文件计数。
import re
import sys
from pathlib import Path

ROOT = Path(sys.argv[1]).resolve()
GUI = ROOT / "aqua_app" / "gui"

# 基线 = 2026-12-01 实测（CJK 字面量条数）。减少基线时同步更新本表。
# 2026-12-01 一次性上调 ui_metrics / ui_server_cards：诊断统计表按“一行一指标”
# 重排（用户要求），行数变多 = 标签变多。这些标签是指标名不是产品文案，
# 与本棘轮防的“随意加用户可见文案”不同类；后续不再增长。
# 2026-12-01 一次性上调 ui_metrics / ui_server_cards：诊断统计表按“一行一指标”
# 重排（用户要求），行数变多 = 标签变多。这些标签是指标名不是产品文案，
# 与本棘轮防的“随意加用户可见文案”不同类；后续不再增长。
# 分类：内容层（表单/对话框/卡片/统计/预设/会话状态/格式单位）+ 输入侧别名
# （main.cpp 的 AQUA_GUI_* 环境变量中文别名，属输入解析而非显示文案）+ 设置解析日志。
BASELINE = {
    "client/app_settings.cpp": 2,
    "client/client_session.cpp": 40,
    "client/main.cpp": 10,
    "client/playout_presets.cpp": 58,
    "client/ui_connection.cpp": 65,
    "client/ui_demo.cpp": 1,
    "client/ui_dialogs.cpp": 108,
    "client/ui_metrics.cpp": 358,
    "common/settings_io.cpp": 8,
    "common/ui_format.cpp": 10,
    "common/ui_prefs.h": 5,
    "server/main.cpp": 10,
    "server/server_session.cpp": 23,
    "server/server_settings.cpp": 2,
    "server/server_ui_state.h": 3,
    "server/ui_server.cpp": 28,
    "server/ui_server_cards.cpp": 302,
    "server/ui_server_form.cpp": 25,
    "server/ui_server_internal.h": 3,
    "server/ui_server_settings.cpp": 79,
}

BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.S)
LINE_COMMENT = re.compile(r"//.*$")
STRING_LITERAL = re.compile(r'"(?:[^"\\\n]|\\.)*"')
CJK = re.compile(r"[一-鿿]")


def count_cjk_literals(path: Path) -> int:
    text = path.read_text(encoding="utf-8")
    text = BLOCK_COMMENT.sub("", text)
    total = 0
    for line in text.splitlines():
        line = LINE_COMMENT.sub("", line)
        for literal in STRING_LITERAL.findall(line):
            if CJK.search(literal):
                total += 1
    return total


def main() -> int:
    measure = "--measure" in sys.argv
    failures = []
    counts = {}
    for path in sorted(GUI.rglob("*.cpp")) + sorted(GUI.rglob("*.h")):
        rel = path.relative_to(GUI).as_posix()
        if rel == "common/ui_strings.cpp":
            continue
        n = count_cjk_literals(path)
        if n == 0:
            continue
        counts[rel] = n
        if measure:
            continue
        base = BASELINE.get(rel)
        if base is None:
            failures.append(f"{rel}: {n} CJK literals (not in catalog, not ratcheted)")
        elif n > base:
            failures.append(f"{rel}: {n} CJK literals > ratchet baseline {base}")
    if measure:
        for rel, n in counts.items():
            print(f'    "{rel}": {n},')
        return 0
    if failures:
        print("UI strings contract violated:")
        for f in failures:
            print("  " + f)
        print("用户可见文案必须走 ui_strings 目录；白名单文件只准减少不准增加。")
        return 1
    print("UI strings contract OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
