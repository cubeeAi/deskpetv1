# 固定 12×12 连续位资源；长度错误时拒绝编译，避免混用旧格式。
function(deskpet_verify_packed_font FONT_NAME FONT_BYTES)
    file(SIZE "${CMAKE_CURRENT_LIST_DIR}/assets/cjk_${FONT_NAME}_12_packed.bin" ACTUAL_FONT_BYTES)
    if(NOT ACTUAL_FONT_BYTES EQUAL FONT_BYTES)
        message(FATAL_ERROR "字库 ${FONT_NAME} 的 packed 格式长度错误")
    endif()
endfunction()

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    deskpet_verify_packed_font("3000_303f" 1152)
    deskpet_verify_packed_font("3400_9fff" 497664)
    deskpet_verify_packed_font("ff00_ffef" 4320)
endif()

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set(DESKBUDDY_OTA_PUBLIC_KEY_FILE "${CMAKE_CURRENT_LIST_DIR}/services/ota/trusted_public_key.pem" CACHE FILEPATH "OTA SPKI P-256 信任公钥")
    set(DESKBUDDY_OTA_PUBLIC_KEY_PEM "")
    if(EXISTS "${DESKBUDDY_OTA_PUBLIC_KEY_FILE}")
        file(READ "${DESKBUDDY_OTA_PUBLIC_KEY_FILE}" DESKBUDDY_OTA_PUBLIC_KEY_PEM)
        if(NOT DESKBUDDY_OTA_PUBLIC_KEY_PEM MATCHES "-----BEGIN PUBLIC KEY-----" OR
           DESKBUDDY_OTA_PUBLIC_KEY_PEM MATCHES "PRIVATE KEY")
            message(FATAL_ERROR "OTA 信任文件必须只包含 SPKI 公钥，禁止签名私钥")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${DESKBUDDY_OTA_PUBLIC_KEY_FILE}")
        string(REPLACE "\\" "\\\\" DESKBUDDY_OTA_PUBLIC_KEY_PEM "${DESKBUDDY_OTA_PUBLIC_KEY_PEM}")
        string(REPLACE "\"" "\\\"" DESKBUDDY_OTA_PUBLIC_KEY_PEM "${DESKBUDDY_OTA_PUBLIC_KEY_PEM}")
        string(REPLACE "\r" "" DESKBUDDY_OTA_PUBLIC_KEY_PEM "${DESKBUDDY_OTA_PUBLIC_KEY_PEM}")
        string(REPLACE "\n" "\\n" DESKBUDDY_OTA_PUBLIC_KEY_PEM "${DESKBUDDY_OTA_PUBLIC_KEY_PEM}")
    else()
        message(STATUS "尚未配置 OTA 信任公钥；固件将拒绝 OTA 升级")
    endif()
    configure_file("${CMAKE_CURRENT_LIST_DIR}/services/ota/deskbuddy_ota_key.h.in"
                   "${CMAKE_CURRENT_BINARY_DIR}/deskbuddy_ota_key.h" @ONLY)
endif()

idf_component_register(
    SRCS
        "app/app_main.cpp"
        "app/app_types.cpp"
        "display/oled_display.cpp"
        "display/text_render.cpp"
        "display/display_assets.cpp"
        "services/app_services.cpp"
        "services/network_recovery.cpp"
        "services/network_manager.cpp"
        "services/network_wifi_driver.cpp"
        "services/network_fault_store.cpp"
        "services/device_config.cpp"
        "services/mood_controller.cpp"
        "services/mqtt_protocol.cpp"
        "services/thing_model.cpp"
        "services/ota/deskbuddy_ota_platform.cpp"
        "services/ota/deskbuddy_ota_protocol.c"
        "services/ota/deskbuddy_ota_verify.c"
        "services/ota/deskbuddy_ota.c"
        "ui/ui_runtime.cpp"
        "ui/touch_gesture.cpp"
    INCLUDE_DIRS "." "include"
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_BINARY_DIR}/generated"
    EMBED_FILES "assets/cjk_3000_303f_12_packed.bin" "assets/cjk_3400_9fff_12_packed.bin" "assets/cjk_ff00_ffef_12_packed.bin" "assets/wifi_setup.html"
    REQUIRES app_update bootloader_support efuse esp_partition esp_http_client mbedtls esp-tls driver esp_event esp_http_server esp_netif esp_timer esp_wifi json lwip mqtt nvs_flash
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=uninitialized)
