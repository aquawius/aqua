# tests/audio/CMakeLists.txt
# audio 模块测试：领域模型（audio_format / audio_frame）+ WASAPI 设备后端。
# 与 net / logger 测试一致，统一使用 Google Test（GTest::gtest_main + gtest_discover_tests）。

add_executable(aqua_audio_tests
        audio_format_test.cpp
        buffer/encoded_frame_queue_test.cpp
        audio_packet_sizing_test.cpp
        codec/media_codec_test.cpp
        format/sample_rate_converter_test.cpp
        buffer/audio_block_ring_test.cpp
        devices/device_set_poller_test.cpp
        playback/playback_format_stage_test.cpp
        devices/route_policy_test.cpp
)

target_link_libraries(aqua_audio_tests PRIVATE
        aqua_core_base
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_audio_tests)

# 播放（store/controller/estimator/actuator）属于 client core。
add_executable(aqua_playout_tests
        playout/playout_repro_test.cpp
        playout/playout_stream_test.cpp
        playout/playout_thread_ownership_test.cpp
        playout/playout_start_depth_test.cpp
        playout/playout_store_stage_test.cpp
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
        playout/playout_controller_test.cpp
        playout/playout_stopgap_test.cpp
        playout/playout_headroom_ptime_test.cpp
        playout/source_clock_tracker_test.cpp
        playout/playout_clock_policy_test.cpp
        playout/jitter_estimator_test.cpp
        playout/rate_actuator_test.cpp
        playout/rate_loop_sim_test.cpp
        # 目录归 format/（被测头是 include/aqua/audio/format/stream_resampler.h），但目标留在本
        # exe：StreamResampler 的实现在 aqua_client_core，而 aqua_audio_tests 只链 aqua_core_base，
        # 移过去会是未定义符号。目录按源模块镜像，目标归属不动。
        format/stream_resampler_test.cpp
        playout/playout_sim_harness_test.cpp
        playout/playout_sim_baseline_test.cpp
        playout/playout_sim_acceptance_test.cpp
        # PacketStore 实现在 src/audio/playback/playout/（client 侧），测试随模块归属
        # 从 tests/net/ 迁到 tests/audio/playout/，并编进本 client 侧播放目标；
        # 无需 server core。
        playout/packet_store_test.cpp
        playout/packet_store_concurrency_test.cpp
        # TEMPORARY refactor sentinel (bit-level "logic unchanged" guard); removed before the
        # refactor closes.
        playout/playout_sim_trace_oracle_test.cpp
)

target_link_libraries(aqua_playout_tests PRIVATE
        aqua_client_core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_playout_tests)

# PlaybackManager restart 事务测试：mock 后端 + 真实 PlayoutController，
# 跨平台（不依赖 Windows 音频设备）。
add_executable(aqua_playback_manager_tests
        playback/playback_manager_test.cpp
)

target_link_libraries(aqua_playback_manager_tests PRIVATE
        aqua_client_core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_playback_manager_tests)

# 时间线属于采集侧（server core），测试链接 aqua_server_core。
add_executable(aqua_capture_timeline_tests
        capture/capture_timeline_test.cpp
)

target_link_libraries(aqua_capture_timeline_tests PRIVATE
        aqua_server_core
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(aqua_capture_timeline_tests)

# CaptureManager restart 事务测试：
# mock 后端 + mock 设备管理器，跨平台（不依赖 Windows 音频设备）。
add_executable(aqua_capture_manager_tests
        capture/capture_manager_test.cpp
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
            devices/wasapi_device_manager_test.cpp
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
            capture/wasapi_audio_capture_test.cpp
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
            playback/wasapi_audio_playback_test.cpp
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
