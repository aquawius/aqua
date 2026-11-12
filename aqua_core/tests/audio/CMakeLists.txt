# tests/audio/CMakeLists.txt
# audio 模块测试：领域模型（audio_format / audio_frame）+ WASAPI 设备后端。
# 与 net / logger 测试一致，统一使用 Google Test（GTest::gtest_main + gtest_discover_tests）。

add_executable(aqua_audio_tests
        audio_format_test.cpp
        audio_frame_queue_test.cpp
        audio_packet_sizing_test.cpp
        media_codec_test.cpp
        sample_rate_converter_test.cpp
    audio_block_ring_test.cpp
        device_set_poller_test.cpp
        playback_format_stage_test.cpp
)

target_link_libraries(aqua_audio_tests PRIVATE
        aqua_core_base
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_audio_tests)

# JitterBuffer 属于回放侧（client core），测试链接 aqua_client_core。
add_executable(aqua_jitter_buffer_tests
        jitter_buffer_test.cpp
        playout_repro_test.cpp
        playout_stream_test.cpp
        playout_thread_ownership_test.cpp
        playout_start_depth_test.cpp
        playout_store_stage_test.cpp
        playout_decoder_test.cpp
        playout_opus_bench_test.cpp
        playout_restart_test.cpp
        playout_target_test.cpp
        playout_target_compare_test.cpp
        playout_cooldown_test.cpp
        playout_lead_underflow_test.cpp
        playout_plc_limit_test.cpp
        playout_stall_term_test.cpp
        playout_lead_ms_test.cpp
        playout_ptime_compare_test.cpp
        playout_pcm_fill_test.cpp
        playout_bench_test.cpp
        playout_controller_test.cpp
        jitter_buffer_boundary_test.cpp
        jitter_buffer_recovery_regression_test.cpp
        jitter_estimator_test.cpp
        target_controller_test.cpp
        jitter_buffer_concealment_test.cpp
        jitter_buffer_invariants_test.cpp
        jitter_buffer_splice_test.cpp
        jitter_control_replay_test.cpp
        jitter_trace_replay_test.cpp
        rate_actuator_test.cpp
        stream_resampler_test.cpp
        rate_control_harness_test.cpp
)

target_link_libraries(aqua_jitter_buffer_tests PRIVATE
        aqua_client_core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_jitter_buffer_tests)

# PlaybackManager restart 事务测试（Phase A-0）：mock 后端 + 真实 JitterBuffer，
# 跨平台（不依赖 Windows 音频设备）。
add_executable(aqua_playback_manager_tests
        playback_manager_test.cpp
)

target_link_libraries(aqua_playback_manager_tests PRIVATE
        aqua_client_core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_playback_manager_tests)

# 打包器属于采集侧（server core），测试链接 aqua_server_core。
add_executable(aqua_audio_packetizer_tests
        packetizer/audio_packetizer_test.cpp
        packetizer/audio_packetizer_boundary_test.cpp
        capture_timeline_test.cpp
)

target_link_libraries(aqua_audio_packetizer_tests PRIVATE
        aqua_server_core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_audio_packetizer_tests)

# CaptureManager restart 事务测试（capture_switching_design.md §11 Phase S1）：
# mock 后端 + mock 设备管理器，跨平台（不依赖 Windows 音频设备）。
add_executable(aqua_capture_manager_tests
        capture_manager_test.cpp
)

target_link_libraries(aqua_capture_manager_tests PRIVATE
        aqua_server_core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_capture_manager_tests)

# 解包（wire decode → AudioFrame）已并入 UDP client 数据面协议层
#（net/udp/udp_client），测试见 tests/net/udp/。

# WASAPI 后端测试依赖 Windows 音频设备，仅 Windows 构建。
if (WIN32)
    add_executable(aqua_wasapi_device_manager_tests
            wasapi/wasapi_device_manager_test.cpp
    )
    target_link_libraries(aqua_wasapi_device_manager_tests PRIVATE
            aqua_server_core
            GTest::gtest_main
    )
    include(GoogleTest)
    gtest_discover_tests(aqua_wasapi_device_manager_tests)
endif ()

if (WIN32)
    add_executable(aqua_wasapi_capture_tests
            wasapi/wasapi_audio_capture_test.cpp
    )
    target_link_libraries(aqua_wasapi_capture_tests PRIVATE
            aqua_server_core
            GTest::gtest_main
    )
    include(GoogleTest)
    gtest_discover_tests(aqua_wasapi_capture_tests)
endif ()

if (WIN32)
    add_executable(aqua_wasapi_playback_tests
            wasapi/wasapi_audio_playback_test.cpp
    )
    # 直测后端内部公共头（audio/public/wasapi/*）：aqua_client_core 把 src/ 设为 PRIVATE，
    # 测试要看到它必须自带这一条。目前用于 wasapi_engine_period.h 的周期折算单测 ——
    # 那段四边界算术被回放与采集共用，直测它比覆盖两条完整流便宜。
    target_include_directories(aqua_wasapi_playback_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    )
    target_link_libraries(aqua_wasapi_playback_tests PRIVATE
            aqua_client_core
            GTest::gtest_main
    )
    include(GoogleTest)
    gtest_discover_tests(aqua_wasapi_playback_tests)
endif ()
