idf_component_register(SRCS "app_web.c" "app_web_viewer.c" "app_web_download.c" "app_web_proto.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "private"
    REQUIRES app_auth app_record esp_common
    PRIV_REQUIRES app_net app_pins app_uart esp_http_server esp_hw_support esp_timer
        espressif__cjson heap log lwip mbedtls)

# Page files are compressed into a header; see embed_gz.py for the known types.
set(web_dir "${CMAKE_CURRENT_LIST_DIR}/web")
file(GLOB_RECURSE web_files CONFIGURE_DEPENDS
    "${web_dir}/*.html" "${web_dir}/*.css" "${web_dir}/*.js" "${web_dir}/*.svg")
set(assets_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(assets_header "${assets_dir}/app_web_assets.h")
file(MAKE_DIRECTORY "${assets_dir}")
idf_build_get_property(python PYTHON)
add_custom_command(OUTPUT "${assets_header}"
    COMMAND ${python} "${CMAKE_CURRENT_LIST_DIR}/embed_gz.py"
        --root "${web_dir}" --output "${assets_header}" ${web_files}
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/embed_gz.py" ${web_files}
    VERBATIM)
target_sources(${COMPONENT_LIB} PRIVATE "${assets_header}")
target_include_directories(${COMPONENT_LIB} PRIVATE "${assets_dir}")
