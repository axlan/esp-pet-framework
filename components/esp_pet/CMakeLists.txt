if(CONFIG_PET_NET_QEMU)
    set(net "src/pet_net_qemu.c")
else()
    set(net "src/pet_net.c")
endif()

idf_component_register(
    SRCS "src/pet_core.c" ${net} "src/pet_http.c" "src/pet_ota.c" "src/pet_mqtt.c"
         "src/pet_ha.c" "src/pet_cmd.c" "src/pet_config.c" "src/pet_health.c"
         "src/policy/net_policy.c" "src/policy/boot_policy.c" "src/policy/json_depth.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_event json
    PRIV_REQUIRES app_update driver esp_eth esp_app_format esp_http_client esp_http_server esp_netif
                  esp_partition esp_timer esp_wifi espcoredump lwip mbedtls mqtt nvs_flash spi_flash
    EMBED_TXTFILES "web/index.html"
)
