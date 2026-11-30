# logger 模块测试
add_subdirectory(logger)

# diagnostics 模块测试
add_subdirectory(diagnostics)

# c_api 模块测试（AQUA_BUILD_C_API=ON 时有效）
add_subdirectory(c_api)

# net 模块测试（address / udp / control —— 与 include/aqua/net/ 同构）
add_subdirectory(net)

# runtime / session 模块测试：include/ 下各自独立成模块，测试树同步独立，
# 不再寄住在 net/ 下。
add_subdirectory(runtime)
add_subdirectory(session)

# Header/domain tests that do not require platform audio backends.
add_subdirectory(audio)

add_test(NAME aqua_include_boundary_contract
        COMMAND ${CMAKE_COMMAND}
        -DROOT=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/check_include_boundaries.cmake)
