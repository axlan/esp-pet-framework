if(CONFIG_PET_NET_QEMU)
    set(optional "src/pet_net_qemu.c")
else()
    set(optional "src/pet_net.c" "src/pet_setup.c"
                 "src/policy/conn_policy.c" "src/policy/dns_answer.c")
endif()

if(CONFIG_PET_SERIAL)
    list(APPEND optional "src/pet_serial.c")
endif()

if(CONFIG_PET_MQTT)
    list(APPEND optional "src/pet_mqtt.c")
endif()

if(CONFIG_PET_HA)
    list(APPEND optional "src/pet_ha.c")
endif()

if(CONFIG_PET_OTA_SECTORS)
    list(APPEND optional "src/pet_ota_sectors.c")
endif()

if(CONFIG_PET_OTA_PULL)
    list(APPEND optional "src/pet_pull.c")
endif()

if(CONFIG_PET_LOG)
    list(APPEND optional "src/pet_log.c" "src/policy/log_tags.c")
endif()

if(CONFIG_PET_LOG_DEFERRED)
    list(APPEND optional "src/policy/log_args.c")
endif()

if(CONFIG_PET_TRACE)
    list(APPEND optional "src/pet_trace.c")
endif()

if(CONFIG_PET_LOG OR CONFIG_PET_TRACE)
    list(APPEND optional "src/pet_record.c" "src/policy/trace_ring.c")
endif()

# ESP-IDF 6 moved these to managed components. See idf_component.yml.
if(IDF_VERSION_MAJOR GREATER_EQUAL 6)
    set(json espressif__cjson)
    set(mqtt espressif__mqtt)
else()
    set(json json)
    set(mqtt mqtt)
endif()

# PRIV_REQUIRES cannot depend on CONFIG_* because IDF expands requirements before reading sdkconfig.
idf_component_register(
    SRCS "src/pet_core.c" ${optional} "src/pet_core_cmd.c" "src/pet_net_cmd.c"
         "src/pet_http.c" "src/pet_ota.c" "src/pet_cmd.c" "src/pet_config.c" "src/pet_health.c"
         "src/pet_crash.c"
         "src/policy/boot_policy.c" "src/policy/net_policy.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_event ${json}
    PRIV_REQUIRES app_update esp_driver_gpio esp_driver_uart esp_driver_usb_serial_jtag esp_eth
                  esp_app_format esp_http_client esp_http_server esp_netif esp_partition esp_timer esp_wifi espcoredump lwip mbedtls ${mqtt} nvs_flash spi_flash
    EMBED_TXTFILES "web/index.html"
)

# cJSON calls itself once per nesting level. Its own limit of 1000 would overflow a
# task's stack, so a small message could crash the device. In ESP-IDF 6 the component
# sets the limit itself, and setting it twice is an error, so that value is removed first.
idf_component_get_property(json_lib ${json} COMPONENT_LIB)
target_compile_options(${json_lib} PRIVATE -UCJSON_NESTING_LIMIT -DCJSON_NESTING_LIMIT=20)

if(CONFIG_PET_TRACE)
    target_linker_script(${COMPONENT_LIB} INTERFACE "linker/pet_trace.ld")
endif()
if(CONFIG_PET_TRACE_TASKS)
    idf_component_get_property(freertos freertos COMPONENT_LIB)
    target_compile_options(${freertos} PRIVATE
        "$<$<COMPILE_LANGUAGE:C>:SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/src/pet_trace_freertos.h>")
endif()
