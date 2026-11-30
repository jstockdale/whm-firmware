# NOTE: no REQUIRES on 'main' -> IDF gives main an implicit dependency on every
# component in the build, including managed components. Keep it that way.
idf_component_register(
    SRCS
        "bringup_main.c"
        "display_hal.cpp"
        "ui.c"
        "whlink_glue.c"
        "gfx5x7.c"
        "storage_test.c"
        "sensors_test.c"
        "audio_test.c"
        "wifi_tsf.c"
        "console.c"
        "settings.c"
        "timesync.c"
        "mp3_player.c" "crypto_id.c" "whm_media.c" "monocypher.c"
        "tz_table.c"
        "sync.c"
        "http_svc.c"
        "ota.c"
        "whm_nap.c"
        "whm_defer.c"
        "fire_core.c" "fire.c"   # (0.76.0) Naomi Most's fireplace
        "whm_jpeg.c" "whm_color.c"   # (0.76.0-rc3) video: JPEG frames, colour
        "whm_la_pkt.c"               # (0.76.0-rc4) the live sound's packet check
    INCLUDE_DIRS "."    PRIV_REQUIRES
        bt whlink
        spi_flash esp_wifi esp_netif esp_event nvs_flash esp_timer
        esp_http_client esp_http_server app_update esp_app_format
        driver sdmmc fatfs vfs esp_hw_support esp_system mdns
        esp_adc esp_psram console esp_codec_dev json mbedtls lwip
 whssh whpad
        opus                         # (0.76.0-rc4) libopus, the decoder (components/opus)
        esp-hub75 )   # the HUB75 driver, vendored since 0.74.2-rc5

target_compile_definitions(${COMPONENT_LIB} PRIVATE WHM_VERSION_STR="${PROJECT_VER}")

# THE DRAW AT RELEASE OPTIMIZATION (0.74.2-rc3). The project is built at
# IDF's "Debug" level (-Og, sdkconfig COMPILER_OPTIMIZATION_DEBUG): the
# walker's frame and the HUB75 driver's pixel loops ran at debug
# optimization - ~9 ms a frame on the panel. This component and the
# driver (top-level CMakeLists.txt) build at -O2; the rest of IDF stays as
# configured - its IRAM code would grow at -O2, and internal RAM is what
# BLE is short of.
#  -ffp-contract=off: no fused multiply-adds. The walker's world is float
#    math that must come out bit-identical on every panel and in every
#    inlined copy of a step (live, shadow, a rollback's re-run); -O2 would
#    otherwise fuse a*b+c into one madd.s in some copies and not others.
#  -fno-strict-aliasing: packets are read through struct pointers onto
#    byte buffers in places; -O2 must not reorder those accesses.
target_compile_options(${COMPONENT_LIB} PRIVATE
                       -O2 -ffp-contract=off -fno-strict-aliasing)
