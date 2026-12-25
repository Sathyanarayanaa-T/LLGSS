add_executable(webos_webrtc_probe main.cpp)

target_link_libraries(webos_webrtc_probe PRIVATE
    llgss_media_deps
    llgss_warnings
    llgss_sanitizers
)

target_compile_definitions(webos_webrtc_probe PRIVATE
    LLGSS_PROBE_DEFAULT_WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
)
