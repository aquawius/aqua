set(ROOT "${ROOT}")

function(require_pattern path pattern description)
    file(READ "${ROOT}/${path}" text)
    if (NOT text MATCHES "${pattern}")
        message(FATAL_ERROR "${description} (${path})")
    endif ()
endfunction()

function(forbid_pattern path pattern description)
    file(READ "${ROOT}/${path}" text)
    if (text MATCHES "${pattern}")
        message(FATAL_ERROR "${description} (${path})")
    endif ()
endfunction()

require_pattern("aqua_core/include/aqua/net/control/control_protocol.h"
        "kProtocolVersion = 1;" "TCP protocol version must be 1")
require_pattern("aqua_core/include/aqua/net/control/control_protocol.h"
        "kProtocolMagic = 0x4152;" "TCP protocol magic must be 0x4152")
require_pattern("aqua_core/include/aqua/c_api/aqua_capi.h"
        "AQUA_CAPI_ABI_VERSION 1u" "C API ABI version must be 1")
require_pattern("aqua_core/include/aqua/runtime/client_diagnostics_snapshot.h"
        "kDiagFormat = 2;" "client diagnostic format must be 2 (passthrough bl_ewma + served= field)")
require_pattern("aqua_core/include/aqua/runtime/server_diagnostics_snapshot.h"
        "kDiagFormat = 2;" "server diagnostic format must be 2 (passthrough bl_ewma, last_audio_error removed)")
require_pattern("aqua_app/gui/client/app_settings.cpp"
        "settings_version=1" "client settings version must be 1")
require_pattern("aqua_app/gui/server/server_settings.cpp"
        "settings_version=1" "server settings version must be 1")
# JNI 表与 Kotlin 声明必须同签名：RegisterNatives 对不齐会整库加载失败。
# 注意 MATCHES 是正则：字面括号必须转义。
require_pattern("aqua_core/src/c_api/android/jni/aqua_jni.cpp"
        "{ \"nativeSetLogLevel\", \"\\(I\\)V\"," "JNI table must register nativeSetLogLevel as (I)V")
require_pattern("aqua_app/aqua_android/app/src/main/java/com/aquawius/aqua/native/AquaNative.kt"
        "external fun nativeSetLogLevel\\(level: Int\\)" "Kotlin must declare nativeSetLogLevel(level: Int)")
require_pattern("aqua_app/aqua_android/app/src/main/java/com/aquawius/aqua/SettingsStore.kt"
        "const val CONFIG_VERSION = 1" "Android settings version must be 1")
require_pattern("aqua_app/aqua_android/app/src/main/java/com/aquawius/aqua/SettingsStore.kt"
        "const val KEY_CONFIG_VERSION = \"config_version\"" "Android settings version key is missing")

forbid_pattern("aqua_core/include/aqua/net/control/control_protocol.h"
        "MediaSubscribe|MediaReady|MessageType::Media|timeline_filler|PreconditionFailed|SessionNotFound|UnsupportedVersion|kTimelineMarkers|kKnownMask"
        "retired TCP protocol compatibility remains")
forbid_pattern("aqua_core/include/aqua/session/stream_profile.h"
        "timeline_filler" "legacy stream-profile field remains")
forbid_pattern("aqua_core/include/aqua/runtime/client_runtime_config.h"
        "playout_capacity_slots|playout_startup_target_slots|playout_adaptive_target|playout_stall_peak_cap_slots|estimator_stall_threshold_packets|legacy_four_slots"
        "legacy playout config fields remain")
forbid_pattern("aqua_core/include/aqua/audio/playback/playout/playout_config.h"
        "LegacyPackets" "legacy stall-gate source remains")
forbid_pattern("aqua_app/gui/client/app_settings.cpp"
        "settings_version[[:space:]]*<|jb_conceal|jb_splice|kLegacyToAndroid"
        "legacy client settings migration remains")
forbid_pattern("aqua_app/aqua_android/app/src/main/java/com/aquawius/aqua/SettingsStore.kt"
        "legacy[[:space:]]*=" "legacy Android settings fallback remains")

message(STATUS "internal v1 version contract passed")
