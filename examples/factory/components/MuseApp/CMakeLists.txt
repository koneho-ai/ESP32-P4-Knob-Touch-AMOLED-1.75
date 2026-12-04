set(PROJ_SRC ${CMAKE_CURRENT_LIST_DIR})

set(PROJ_SRCS_C
    "assets/img_app_muse.c"
    "qrcodegen.c"
)

set(PROJ_SRCS_CPP
    "MuseApp.cpp"
    "MuseClient.cpp"
    "MuseUi.cpp"
    "MuseLink.cpp"
    "MuseSettingsUi.cpp"
    "MuseVideoAvatar.cpp"
    "muse_mood.cpp"
    "muse_led_status.cpp"
    "muse_wakeword_glue.cpp"
)

idf_component_register(
    SRCS ${PROJ_SRCS_C} ${PROJ_SRCS_CPP}
    INCLUDE_DIRS ${PROJ_SRC}
    REQUIRES brookesia_core app_services Settings MuseBlePairing muse_session muse_vm muse_avatar muse_link muse_wakeword esp_audio_effects VideoPlayer esp_driver_jpeg esp_new_jpeg esp_extractor esp_driver_ppa esp-dsp
    PRIV_REQUIRES
        app_fonts
        app_update
        board_app
        cjson
        esp_app_format
        esp_audio_codec
        esp_event
        esp_http_client
        esp_netif
        esp_timer
        mbedtls
        minimp3
        nvs_flash
)

set_source_files_properties(
    ${PROJ_SRCS_CPP}
    PROPERTIES
        COMPILE_FLAGS "-Wno-missing-field-initializers"
)
