# tests/audio/CMakeLists.txt
# audio 模块测试：领域模型（audio_format / audio_frame）+ WASAPI 设备后端。
# 与 net / logger 测试一致，统一使用 Google Test（GTest::gtest_main + gtest_discover_tests）。

find_package(Threads REQUIRED) # std::thread（Linux 需 -pthread）

add_executable(aqua_audio_tests
        audio_format_test.cpp
        duration_test.cpp
        audio_frame_test.cpp
        buffer/encoded_frame_queue_test.cpp
        audio_packet_sizing_test.cpp
        codec/media_codec_test.cpp
        format/pcm_format_converter_test.cpp
        buffer/audio_block_ring_test.cpp
        buffer/stream_packetizer_test.cpp
        devices/device_set_poller_test.cpp
        playback/playback_format_stage_test.cpp
        playback/fill_silence_test.cpp
        devices/route_policy_test.cpp
        playback/aaudio_stream_state_test.cpp
        playout/playout_config_test.cpp
)

# AAudio 共享状态是纯 host 可测头实现，不需要 NDK/真机。
target_include_directories(aqua_audio_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src
)

target_link_libraries(aqua_audio_tests PRIVATE
        aqua_core_base
        GTest::gtest_main
        Threads::Threads
)
if (TARGET aqua_core_capture_format)
    target_sources(aqua_audio_tests PRIVATE format/sample_rate_converter_test.cpp)
    target_link_libraries(aqua_audio_tests PRIVATE aqua_core_capture_format)
endif ()

include(GoogleTest)
aqua_discover_tests(aqua_audio_tests)

# 播放（store/controller/estimator/actuator）属于 client core。
add_executable(aqua_playout_tests
        playout/playout_regression_test.cpp
        playout/playout_stream_test.cpp
        playout/playout_thread_ownership_test.cpp
        playout/playout_start_depth_test.cpp
        playout/store_playback_stage_test.cpp
        playout/playout_decoder_test.cpp
        playout/playout_opus_bench_test.cpp
        playout/playout_restart_test.cpp
        playout/playout_target_test.cpp
        playout/playout_cooldown_test.cpp
        playout/playout_lead_underflow_test.cpp
        playout/playout_plc_limit_test.cpp
        playout/playout_stall_term_test.cpp
        playout/playout_lead_ms_test.cpp
        playout/playout_ptime_compare_test.cpp
        playout/playout_pcm_fill_test.cpp
        playout/playout_pcm_conceal_quality_test.cpp
        playout/playout_controller_test.cpp
        playout/playout_event_eval_test.cpp
        playout/playout_stopgap_test.cpp
        playout/playout_headroom_ptime_test.cpp
        playout/source_clock_tracker_test.cpp
        playout/playout_clock_test.cpp
        playout/playout_policy_test.cpp
        playout/jitter_estimator_test.cpp
        playout/rate_actuator_test.cpp
        playout/rate_loop_sim_test.cpp
        playout/stream_resampler_test.cpp
        playout/playout_sim_harness_test.cpp
        playout/playout_sim_control_golden_test.cpp
        playout/playout_sim_acceptance_test.cpp
        playout/playout_sim_stability_test.cpp
        playout/playout_sim_recovery_test.cpp
        playout/playout_sim_stall_cap_test.cpp
        # PacketStore 实现在 src/audio/playback/playout/（client 侧），测试随模块归属
        # 从 tests/net/ 迁到 tests/audio/playout/，并编进本 client 侧播放目标；
        # 无需 server core。
        playout/packet_store_test.cpp
        playout/packet_store_concurrency_test.cpp
)

target_link_libraries(aqua_playout_tests PRIVATE
        aqua_client_core
        GTest::gtest_main
        Threads::Threads
)

include(GoogleTest)
aqua_discover_tests(aqua_playout_tests)

# PlaybackManager restart 事务测试：mock 后端 + 真实 PlayoutController，
# 跨平台（不依赖 Windows 音频设备）。
add_executable(aqua_playback_manager_tests
        playback/playback_manager_test.cpp
)

target_link_libraries(aqua_playback_manager_tests PRIVATE
        aqua_client_core
        GTest::gtest_main
        Threads::Threads
)

include(GoogleTest)
aqua_discover_tests(aqua_playback_manager_tests)

# 时间线属于采集侧（server core），测试链接 aqua_server_core。
add_executable(aqua_capture_timeline_tests
        capture/capture_timeline_test.cpp
)

target_link_libraries(aqua_capture_timeline_tests PRIVATE
        aqua_server_core
        GTest::gtest_main
)

include(GoogleTest)
aqua_discover_tests(aqua_capture_timeline_tests)

# CaptureManager restart 事务测试：
# mock 后端 + mock 设备管理器，跨平台（不依赖 Windows 音频设备）。
add_executable(aqua_capture_manager_tests
        capture/capture_manager_test.cpp
)

target_link_libraries(aqua_capture_manager_tests PRIVATE
        aqua_server_core
        GTest::gtest_main
        Threads::Threads
)

include(GoogleTest)
aqua_discover_tests(aqua_capture_manager_tests)

# 解包（wire decode → AudioFrame）已并入 UDP client 数据面协议层
#（net/udp/udp_client），测试见 tests/net/udp/。

# WASAPI 后端测试依赖 Windows 音频设备，仅 Windows 构建。
if (WIN32)
    add_executable(aqua_wasapi_device_manager_tests
            devices/wasapi_device_manager_test.cpp
    )
    target_link_libraries(aqua_wasapi_device_manager_tests PRIVATE
            aqua_server_core
            GTest::gtest_main
    )
    include(GoogleTest)
    aqua_discover_tests(aqua_wasapi_device_manager_tests)
endif ()

if (WIN32)
    add_executable(aqua_wasapi_capture_tests
            capture/wasapi_audio_capture_test.cpp
    )
    target_link_libraries(aqua_wasapi_capture_tests PRIVATE
            aqua_server_core
            GTest::gtest_main
    )
    include(GoogleTest)
    aqua_discover_tests(aqua_wasapi_capture_tests)
endif ()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Linux PipeWire 后端测试：纯 helper + 真实 PipeWire 会话（无会话时 SKIP）。
    add_executable(aqua_pipewire_tests
            devices/pipewire_common_test.cpp
            pipewire_backends_test.cpp
    )
    target_include_directories(aqua_pipewire_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    )
    target_link_libraries(aqua_pipewire_tests PRIVATE
            aqua_client_core
            aqua_server_core
            GTest::gtest_main
            Threads::Threads
    )
    include(GoogleTest)
    aqua_discover_tests(aqua_pipewire_tests)
endif ()

if (WIN32)
    add_executable(aqua_wasapi_playback_tests
            playback/wasapi_audio_playback_test.cpp
    )
    # 直测后端内部公共头（src/audio/public/wasapi/*）：aqua_client_core 把 src/ 设为
    # PRIVATE，测试要看到它必须自带这一条。目前只剩 wasapi_lifecycle.h（RAII 助手）
    # ——周期折算与水位算术已迁到 include/aqua/audio/wasapi_{engine_period,
    # endpoint_padding}.h，走公开路径。
    target_include_directories(aqua_wasapi_playback_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    )
    target_link_libraries(aqua_wasapi_playback_tests PRIVATE
            aqua_client_core
            GTest::gtest_main
    )
    include(GoogleTest)
    aqua_discover_tests(aqua_wasapi_playback_tests)
endif ()
