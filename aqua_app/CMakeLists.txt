# aqua_app：应用层（CLI / Android 等前端）。
# 由根 CMakeLists 的 AQUA_BUILD_APPS 开关控制是否构建。
#
# 目录约定：
#   cli/ —— 命令行前端（产出 aqua_server_cli / aqua_client_cli 两个可执行文件）
#   Android 等移动端由独立工程（gradle 等）构建，不参与本 CMake。

find_package(cxxopts CONFIG REQUIRED)
find_package(asio CONFIG REQUIRED)
find_package(Threads REQUIRED)

# CLI 版本头：模板在 cli/cli_version.h.in，生成到构建目录的镜像路径。
# 各 CLI 目标把 ${CMAKE_BINARY_DIR} 加入 include 路径，
# 即可 #include <aqua_app/cli/cli_version.h>。
configure_file(cli/cli_version.h.in
        ${CMAKE_BINARY_DIR}/aqua_app/cli/cli_version.h
        @ONLY
)

# ---- CLI parser 库 ----
# client/server 分开，避免任一端 CLI 被动链接另一端 core；生成版本头只供实现使用。

add_library(aqua_cli_parser_client STATIC
        cli/cli_parser/cli_parser_client.cpp
)
target_include_directories(aqua_cli_parser_client
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cli/cli_parser
        PRIVATE ${CMAKE_BINARY_DIR}
)
target_link_libraries(aqua_cli_parser_client
        PUBLIC aqua_client_core
        PRIVATE cxxopts::cxxopts
)

add_library(aqua_cli_parser_server STATIC
        cli/cli_parser/cli_parser_server.cpp
)
target_include_directories(aqua_cli_parser_server
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cli/cli_parser
        PRIVATE ${CMAKE_BINARY_DIR}
)
target_link_libraries(aqua_cli_parser_server
        PUBLIC aqua_server_core
        PRIVATE cxxopts::cxxopts
)

# ---- CLI 两段式信号关闭（不依赖 runtime / RT）----

add_library(aqua_cli_signal_guard STATIC
        cli/signal_guard.cpp
)
target_include_directories(aqua_cli_signal_guard PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/cli
)
target_link_libraries(aqua_cli_signal_guard
        PUBLIC asio::asio Threads::Threads
        PRIVATE aqua_core_foundation
)

# ---- CLI 前端 ----

add_executable(aqua_server_cli
        cli/server_main.cpp
)
target_link_libraries(aqua_server_cli PRIVATE
        aqua_cli_parser_server
        aqua_cli_signal_guard
        aqua_server_core
)

add_executable(aqua_client_cli
        cli/client_main.cpp
)
target_link_libraries(aqua_client_cli PRIVATE
        aqua_cli_parser_client
        aqua_cli_signal_guard
        aqua_client_core
)

# ---- GUI 前端（Dear ImGui + SDL3）----
# 桌面图形客户端（Windows / Linux / macOS 一套代码；SDL3 platform binding +
# SDLRenderer3 renderer binding，二者由 vcpkg port 编入 imgui 静态库、只装头文件）。
#
# 依赖独立性：imgui / sdl3 只声明在根 vcpkg.json 的 manifest feature "gui" 中，
# 由桌面 preset 的 VCPKG_MANIFEST_FEATURES（"tests;gui;server"）激活。因此：
#   构建 GUI（默认）：cmake --preset windows-x64-debug
#   不构建 GUI      ：cmake --preset windows-x64-debug -DAQUA_BUILD_GUI=OFF \
#                       -DVCPKG_MANIFEST_FEATURES="tests;server"
#     —— vcpkg 不下载/编译 imgui 与 sdl3，本 target 也不定义。
#     只传 -DAQUA_BUILD_GUI=OFF 而忘记关 feature 时，依赖仍会被安装（仅不构建）。
if (AQUA_BUILD_GUI)
    find_package(imgui CONFIG QUIET)
    find_package(SDL3 CONFIG QUIET)
    if (NOT imgui_FOUND OR NOT SDL3_FOUND)
        message(FATAL_ERROR
                "AQUA_BUILD_GUI=ON 但未找到 imgui/SDL3。二者声明在 vcpkg manifest "
                "feature \"gui\" 中：请确认 VCPKG_MANIFEST_FEATURES 含 \"gui\""
                "（桌面 preset 默认含），或改用 -DAQUA_BUILD_GUI=OFF 跳过 GUI。")
    endif ()

    # spdlog 必须在本目录再 find_package 一次：find_package 生成的 IMPORTED
    # target 只在调用它的目录作用域里可见，而 aqua_core 是 aqua_app 的兄弟
    # 目录——aqua_core/CMakeLists.txt 里的 find_package(spdlog) 不会让
    # spdlog::spdlog 在 aqua_app 里可用（不写这一句，配置期报 "target not
    # found"，随后 link 把 spdlog::spdlog 当成字面库名，报 LNK1104）。
    # GUI 直接 include <spdlog/...>（log_sink.cpp），所以这不是多余的显式依赖：
    # 它的 INTERFACE_COMPILE_DEFINITIONS（SPDLOG_SHARED_LIB 等）也必须生效，
    # 否则 TU 会按 header-only 编 spdlog、与动态库符号重复定义（LNK2005）。
    find_package(spdlog CONFIG REQUIRED)

    # 目录分层（2026-11-05）：
    #   gui/common —— 两个前端共用：窗口引导 / 主题 / 日志面板 / 格式化 / 设置 IO
    #   gui/client —— 桌面客户端：连接、播放、诊断面板
    #   gui/server —— 桌面服务端：服务生命周期 + 概况页（无图表）
    # include 目录按 target 挂：common 对所有 GUI 目标可见，client/server 只挂自己的，
    # 于是"server 误 include 了 client 的头"在编译期就会失败（分层是真的，不靠自觉）。
    #
    # 公共件按职责：
    #   app_window.cpp   SDL3 建窗 + ImGui 上下文/后端 + 字体加载 + 截图落盘
    #   app_style.cpp    主题与间距度量
    #   log_buffer.cpp   运行日志缓冲
    #   log_sink.cpp     core 日志（spdlog）→ 日志面板的桥
    #   sdl_log_bridge.cpp SDL3 日志流 → aqua logger / 调试器输出字符串的桥
    #   ui_log_panel.cpp 日志面板（认 LogView，不认 UiState）
    #   ui_about.cpp     两端共用的关于窗正文（产品名/版本/致谢/安全说明）
    #   ui_appearance.cpp 外观偏好公共件（主题/密度/圆角/帧率/字号 + 控件）
    #   ui_strings.cpp   桌面语义字符串目录（i18n 预处理的唯一 choke point）
    #   ui_address_picker.cpp 绑定地址三件套（输入框 + 本机地址下拉 + 复制）
    #   ui_format.cpp    字节 / 时长 / 采样率 / 声道 / 等宽基线
    #   settings_io.cpp  key=value 读写 + 用户数据目录 + 原子替换
    #   app_frame_loop.cpp 帧率节流 / fps 滑窗 / 设置 debounce（两端主循环骨架）
    add_library(aqua_gui_common STATIC
            gui/common/app_style.cpp
            gui/common/ui_about.cpp
            gui/common/app_window.cpp
            gui/common/app_frame_loop.cpp
            gui/common/log_buffer.cpp
            gui/common/log_sink.cpp
            gui/common/sdl_log_bridge.cpp
            gui/common/settings_io.cpp
            gui/common/ui_format.cpp
            gui/common/ui_appearance.cpp
            gui/common/ui_log_panel.cpp
            gui/common/ui_address_picker.cpp
            gui/common/ui_strings.cpp
    )
    target_include_directories(aqua_gui_common PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/gui/common
    )
    target_link_libraries(aqua_gui_common
            PUBLIC aqua_core_base imgui::imgui SDL3::SDL3
            PRIVATE spdlog::spdlog
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_common PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()

    # 客户端（依赖方向：数据 → 布局/契约 → 各面板 → 编排）：
    #   main.cpp         启动 + 主循环
    #   client_session.cpp 会话层：worker 线程跑 ClientRuntime + 快照发布 + 自动重连
    #   playout_presets.cpp   网络预设表（播放参数单一数据源）
    #   ui_connection.cpp 连接卡片 + toggle_connection
    #   ui_metrics.cpp   指标（卡片简表 + 设置→统计详表）
    #   ui_telemetry.cpp 遥测面板（6 指标 + 60s 水位曲线）
    #   ui_dialogs.cpp   设置（外观/统计/高级 三 tab）/ 关于
    #   ui_menu.cpp      菜单栏
    #   ui_demo.cpp      演示数据（AQUA_GUI_DEMO）
    #   ui_main.cpp      编排：draw_main_window
    add_executable(aqua_client_gui
            gui/client/main.cpp
            gui/client/app_settings.cpp
            gui/client/client_session.cpp
            gui/client/playout_presets.cpp
            gui/client/ui_connection.cpp
            gui/client/ui_metrics.cpp
            gui/client/ui_telemetry.cpp
            gui/client/ui_dialogs.cpp
            gui/client/ui_menu.cpp
            gui/client/ui_demo.cpp
            gui/client/ui_main.cpp
    )
    target_link_libraries(aqua_client_gui PRIVATE
            aqua_gui_common
            aqua_client_core
            imgui::imgui
            SDL3::SDL3
            spdlog::spdlog
    )
    # 复用 CLI 版本头（单一版本源 = 根 CMakeLists 的 AQUA_VERSION）。
    target_include_directories(aqua_client_gui PRIVATE
            ${CMAKE_BINARY_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/gui/client
    )
    # MSVC 的 C4996（fopen 等"不安全"CRT 函数 deprecation）：
    # 本工程要跨 Linux/macOS，不用 MSVC 专有的 fopen_s，
    # 统一以编译定义关闭该告警（仅影响本 target，不污染 core / CLI）。
    if (MSVC)
        target_compile_definitions(aqua_client_gui PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()

    # ---- 服务端 GUI ----
    # 与客户端同一套窗口/主题/日志面板；界面只有"概况 + 运行日志"两页。
    # 参数解析直接复用 CLI 的那一份（cli_parser_server.cpp）：不另造一套默认值，
    # 也不让 GUI 与服务端的校验规则分叉。
    add_executable(aqua_server_gui
            gui/server/main.cpp
            gui/server/server_session.cpp
            gui/server/server_settings.cpp
            gui/server/ui_server.cpp
            gui/server/ui_server_cards.cpp
            gui/server/ui_server_form.cpp
            gui/server/ui_server_settings.cpp
    )
    target_link_libraries(aqua_server_gui PRIVATE
            aqua_gui_common
            aqua_cli_parser_server
            aqua_server_core
            imgui::imgui
            SDL3::SDL3
            spdlog::spdlog
    )
    target_include_directories(aqua_server_gui PRIVATE
            ${CMAKE_BINARY_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/cli
            ${CMAKE_CURRENT_SOURCE_DIR}/gui/server
    )
    if (MSVC)
        target_compile_definitions(aqua_server_gui PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()

    # ---- 两个 GUI 都是窗口程序，不是控制台程序 ----
    # 不这么链接的话，Windows 会给进程分配一个控制台窗口：从资源管理器双击、或从
    # 开始菜单启动时，背后会一直挂着一个黑框（用户 2026-11-06 报"打开就有命令行
    # 窗口在后台"）。
    #   · WIN32_EXECUTABLE = 链接器用 /SUBSYSTEM:WINDOWS（MinGW 是 -mwindows）；
    #   · MSVC 还要显式给入口：我们的源码是普通 main()（SDL.h **不会**自动包含
    #     SDL_main.h，我们也没有包含它，所以没有 SDL_main/WinMain 这一层），而
    #     /SUBSYSTEM:WINDOWS 的默认入口是 WinMainCRTStartup，只认 WinMain ——
    #     不给 /ENTRY 就是 LNK2019。mainCRTStartup 才是"GUI 子系统 + 普通 main()"
    #     的正确入口，CRT 初始化（argv、全局构造、atexit）一切照旧。
    # 代价：没有控制台，stdout/stderr 上的东西看不见了。GUI 的日志本来就同时落在
    # 日志文件与「运行日志」页，这里不补 "AttachConsole" 之类的花活。
    # CLI 两个目标（aqua_client_cli / aqua_server_cli）是控制台程序，不动。
    if (WIN32)
        set_target_properties(aqua_client_gui aqua_server_gui PROPERTIES WIN32_EXECUTABLE ON)
        if (MSVC)
            target_link_options(aqua_client_gui PRIVATE /ENTRY:mainCRTStartup)
            target_link_options(aqua_server_gui PRIVATE /ENTRY:mainCRTStartup)
        endif ()
    endif ()
endif ()

# ---- UDP 损伤代理（自适应低延迟试验台工具，host-only）----
# Android 交叉编译不构建（preset 已 AQUA_BUILD_APPS=OFF；这里再按平台守卫，
# 防止未来 Android preset 打开 APPS 时把 host 工具带进交叉编译）。
if (NOT ANDROID)
    add_subdirectory(tools/udp_impair)
endif ()

# ---- 测试（仅 AQUA_BUILD_TEST 时）----
# CLI 前端与 Core 的契约测试需要把 CLI parser 实现编进测试目标，因此挂在 aqua_app 侧。
# 内容见 tests/CMakeLists.txt。
if (AQUA_BUILD_TEST)
    add_subdirectory(tests)
endif ()
