idf_component_register(SRCS "main.c" "bsp_power.c" "bsp_display.c" "net_provision.c" "as11_ble.c" "as11_reconnect.c" "as11_adv.c"
                           "sd_storage.c" "session_writer.c" "time_sync.c" "tz_db.c"
                           "post_therapy.c" "edf_gen.c" "edf_header.c" "edf_waveform.c" "edf_annotations.c" "edf_summary.c" "edf_import.c" "settings_provenance.c" "settings_resolver.c" "upload_facts.c" "upload_facts_sd.c" "source_store.c" "tx_log.c" "log_stream.c" "device_settings.c"
                           "psram_task.c" "bsp_audio.c" "bsp_i2c.c" "bsp_touch.c" "session_graph.c" "nvs_writer.c"
                           "as11_time.c" "as11_events.c" "event_json.c" "leak_roll.c" "bridge_indicator.c"
                           "crash_diag.c"
                           "sb_ble.c" "sb_proto.c" "sb_root.c" "sb_root_ledger.c" "ppg_writer.c" "oximeter.c" "oximeter_oxyii.c" "oximeter_legacy.c" "oximetry_live_guard.c" "ox_link_stats.c" "legacy_file_list.c" "legacy_ppg_schedule.c" "legacy_reply.c" "legacy_ppg_time.c" "oximeter_store.c" "oximetry_vld3.c" "oxyii_trailer.c" "oxyii_codec.c" "oximetry_time.c" "oximetry_canonical.c" "oximetry_http.c" "web_auth.c" "web_auth_core.c"
                           "mqtt_manager.c" "http_query.c" "httpd_defer.c" "sdcard_api.c" "sdcard_api_core.c" "update_check.c" "update_check_core.c" "ws_clients.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_lcd driver esp_wifi esp_netif esp_event nvs_flash esp_http_server json esp_app_format
                                bt mbedtls esp_rom fatfs sdmmc esp-idf-ftpServer uploader esp_http_client mqtt
                                esp_driver_i2c esp_driver_i2s esp_adc app_update espcoredump esp_https_ota therapy_alert esp_coex somno_ml snt4)

if(SOMNOTRACE_STACK_AUDIT)
    target_compile_options(${COMPONENT_LIB} PRIVATE -fstack-usage -Wframe-larger-than=3072)
endif()

# Download zones.json (IANA-to-POSIX timezone database) if not present.
# Source: https://github.com/nayarsystems/posix_tz_db (MIT License)
find_package(Python3 REQUIRED)
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_LIST_DIR}/zones.json"
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/../scripts/gen_tz_db.py
    DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../scripts/gen_tz_db.py
    COMMENT "Fetching timezone database (zones.json)"
    VERBATIM)
add_custom_target(tz_db DEPENDS "${CMAKE_CURRENT_LIST_DIR}/zones.json")
add_dependencies(${COMPONENT_LIB} tz_db)

# Pre-compress larger web assets at build time into the build dir so clients
# receive Content-Encoding: gzip (3-4x smaller over Wi-Fi) without dirtying git.
set(_WEB_PORTAL_GZ "${CMAKE_CURRENT_BINARY_DIR}/portal.html.gz")
set(_WEB_UPLOT_GZ  "${CMAKE_CURRENT_BINARY_DIR}/uPlot.iife.min.js.gz")
set(_WEB_LOGO_GZ   "${CMAKE_CURRENT_BINARY_DIR}/logo-full.svg.gz")
add_custom_command(
    OUTPUT "${_WEB_PORTAL_GZ}" "${_WEB_UPLOT_GZ}" "${_WEB_LOGO_GZ}"
    COMMAND ${Python3_EXECUTABLE} -c "import gzip, pathlib, sys; [pathlib.Path(d).write_bytes(gzip.compress(pathlib.Path(s).read_bytes(), compresslevel=9, mtime=0)) for s, d in zip(sys.argv[1:4], sys.argv[4:7])]"
            "${CMAKE_CURRENT_LIST_DIR}/portal.html"
            "${CMAKE_CURRENT_LIST_DIR}/../third_party/uplot/dist/uPlot.iife.min.js"
            "${CMAKE_CURRENT_LIST_DIR}/../assets/svg/logo-full.svg"
            "${_WEB_PORTAL_GZ}" "${_WEB_UPLOT_GZ}" "${_WEB_LOGO_GZ}"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/portal.html"
            "${CMAKE_CURRENT_LIST_DIR}/../third_party/uplot/dist/uPlot.iife.min.js"
            "${CMAKE_CURRENT_LIST_DIR}/../assets/svg/logo-full.svg"
    COMMENT "Pre-compressing web assets (.gz)"
    VERBATIM)
add_custom_target(web_assets_gz DEPENDS "${_WEB_PORTAL_GZ}" "${_WEB_UPLOT_GZ}" "${_WEB_LOGO_GZ}")
add_dependencies(${COMPONENT_LIB} web_assets_gz)

target_add_binary_data(${COMPONENT_LIB} "${_WEB_PORTAL_GZ}" BINARY)
target_add_binary_data(${COMPONENT_LIB} "zones.json" TEXT)
target_add_binary_data(${COMPONENT_LIB} "${_WEB_UPLOT_GZ}" BINARY)
target_add_binary_data(${COMPONENT_LIB} "../third_party/uplot/dist/uPlot.min.css" TEXT)
target_add_binary_data(${COMPONENT_LIB} "${_WEB_LOGO_GZ}" BINARY)
target_add_binary_data(${COMPONENT_LIB} "../assets/svg/logo-small.svg" TEXT)
