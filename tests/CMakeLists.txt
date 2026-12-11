add_executable(wsm_core_tests wsm_core_tests.cpp)
target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)
add_test(NAME wsm_core_tests COMMAND wsm_core_tests)

add_executable(wsm_app_sync_tests wsm_app_sync_tests.cpp ../src/wsm-runtime/src/runtime_password.cpp)
target_link_libraries(wsm_app_sync_tests PRIVATE wsm-appman)
target_compile_definitions(wsm_app_sync_tests PRIVATE WSM_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/setup_assistant")
add_test(NAME wsm_app_sync_tests COMMAND wsm_app_sync_tests)

add_executable(wsm_qmp_input_tests wsm_qmp_input_tests.cpp)
add_executable(wsm_child_process_tests wsm_child_process_tests.cpp)
target_link_libraries(wsm_child_process_tests PRIVATE wsm-appman)
add_test(NAME wsm_child_process_tests COMMAND wsm_child_process_tests)
target_link_libraries(wsm_qmp_input_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_input_tests COMMAND wsm_qmp_input_tests)

add_executable(wsm_fullscreen_tests wsm_fullscreen_tests.cpp)
target_link_libraries(wsm_fullscreen_tests PRIVATE wsm-compositor)
add_test(NAME wsm_fullscreen_tests COMMAND wsm_fullscreen_tests)

add_executable(wsm_qmp_inheritance_tests wsm_qmp_inheritance_tests.cpp)
target_link_libraries(wsm_qmp_inheritance_tests PRIVATE wsm-core)
add_test(NAME wsm_qmp_inheritance_tests COMMAND wsm_qmp_inheritance_tests)

add_executable(wsm_runtime_storage_tests wsm_runtime_storage_tests.cpp)
target_link_libraries(wsm_runtime_storage_tests PRIVATE wsm-appman)
add_test(NAME wsm_runtime_storage_tests COMMAND wsm_runtime_storage_tests)

find_program(WSM_TEST_BASH NAMES bash PATHS "${PROJECT_SOURCE_DIR}/toolchains/msys64/usr/bin" NO_DEFAULT_PATH)
if(WSM_TEST_BASH)
    add_executable(wsm_recovery_script_tests wsm_recovery_script_tests.cpp)
    target_link_libraries(wsm_recovery_script_tests PRIVATE wsm-appman)
    add_test(NAME wsm_recovery_script_tests COMMAND wsm_recovery_script_tests "${WSM_TEST_BASH}")
    add_test(NAME wsm_stage_installer_tests COMMAND "${WSM_TEST_BASH}"
        "${CMAKE_CURRENT_SOURCE_DIR}/wsm-stage-installer-tests.sh"
        "${PROJECT_SOURCE_DIR}/src/wsm-guest/provision/wsm-stage-installer.sh")
endif()

add_executable(wsm_terminal_tests wsm_terminal_tests.cpp)
target_link_libraries(wsm_terminal_tests PRIVATE wsm-appman)
add_test(NAME wsm_terminal_tests COMMAND wsm_terminal_tests)

add_executable(wsm_portable_tests wsm_portable_tests.cpp)
target_link_libraries(wsm_portable_tests PRIVATE wsm-appman)
add_test(NAME wsm_portable_tests COMMAND wsm_portable_tests)

add_executable(wsm_mcp_tests wsm_mcp_tests.cpp ../src/wsm-runtime/src/mcp_image.cpp)
target_link_libraries(wsm_mcp_tests PRIVATE wsm-appman windowscodecs ole32)
add_test(NAME wsm_mcp_tests COMMAND wsm_mcp_tests)

add_executable(wsm_vm_metrics_tests wsm_vm_metrics_tests.cpp)
target_link_libraries(wsm_vm_metrics_tests PRIVATE wsm-appman)
add_test(NAME wsm_vm_metrics_tests COMMAND wsm_vm_metrics_tests)

add_executable(wsm_h264_convert_tests wsm_h264_convert_tests.cpp ../src/wsm-runtime/src/h264_encoder.cpp)
target_include_directories(wsm_h264_convert_tests PRIVATE ../src/wsm-runtime/include)
target_link_libraries(wsm_h264_convert_tests PRIVATE mfplat mfuuid mf ole32 oleaut32 winmm)
add_test(NAME wsm_h264_convert_tests COMMAND wsm_h264_convert_tests)

add_executable(wsm_remote_tls_tests wsm_remote_tls_tests.cpp ../src/wsm-runtime/src/remote_tls.cpp)
target_include_directories(wsm_remote_tls_tests PRIVATE ../src/wsm-runtime/include)
target_link_libraries(wsm_remote_tls_tests PRIVATE ws2_32 secur32 crypt32 ncrypt bcrypt)
add_test(NAME wsm_remote_tls_tests COMMAND wsm_remote_tls_tests)

add_executable(wsm_mcp_jobs_tests wsm_mcp_jobs_tests.cpp)
target_include_directories(wsm_mcp_jobs_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_mcp_jobs_tests COMMAND wsm_mcp_jobs_tests)

add_executable(wsm_frame_shm_tests wsm_frame_shm_tests.cpp ../src/wsm-runtime/src/frame_shm.cpp)
target_include_directories(wsm_frame_shm_tests PRIVATE ../src/wsm-runtime/include)
add_test(NAME wsm_frame_shm_tests COMMAND wsm_frame_shm_tests)

add_executable(wsm_gpu_frames_tests wsm_gpu_frames_tests.cpp ../src/wsm-runtime/src/gpu_frames.cpp ../src/wsm-runtime/src/frame_shm.cpp ../src/wsm-runtime/src/h264_encoder.cpp)
target_include_directories(wsm_gpu_frames_tests PRIVATE ../src/wsm-runtime/include)
target_link_libraries(wsm_gpu_frames_tests PRIVATE d3d11 dxgi mfplat mfuuid mf ole32 oleaut32 winmm)
add_test(NAME wsm_gpu_frames_tests COMMAND wsm_gpu_frames_tests)
