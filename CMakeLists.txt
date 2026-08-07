set(DEFAULT_ROOT_HTML_FILE "src/html/portal.html")
if("${CONFIG_WIFI_PROV_ROOT_HTML_FILE}" STREQUAL "")
    set(ROOT_HTML_FILE "${DEFAULT_ROOT_HTML_FILE}")
    message(NOTICE "Using default portal root html file `${COMPONENT_DIR}/${ROOT_HTML_FILE}`.`:")
else()
    set(ROOT_HTML_FILE "${PROJECT_DIR}/${CONFIG_WIFI_PROV_ROOT_HTML_FILE}")
    if(EXISTS ${ROOT_HTML_FILE})
        message(NOTICE "Using `${ROOT_HTML_FILE}` as portal root HTML file.")
    else()
        # Not working path prevents using `idf.py menuconfig` to correct the problem,
        # so we fallback to the default value and display a message to the user.
        message(WARNING "Portal root HTML file `${ROOT_HTML_FILE}` could not be found.\nDefaulting to `${DEFAULT_ROOT_HTML_FILE}`.")
        set(ROOT_HTML_FILE "${DEFAULT_ROOT_HTML_FILE}")
    endif()
endif()

idf_component_register(
    SRCS
        "src/wifi_provisioner.c"
        "src/wifi_sta.c"
        "src/wifi_ap.c"
        "src/http_server.c"
        "src/dns_server.c"
        "src/nvs_store.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        nvs_flash
        esp_wifi
        esp_netif
        esp_http_server
        esp_event
        lwip
    EMBED_TXTFILES
        ${ROOT_HTML_FILE}
)
