# Read by esp_ipa, which compiles the tuning files of all sensors into one table.
idf_build_set_property(ESP_IPA_JSON_CONFIG_FILE_PATH "${COMPONENT_PATH}/imx219.json" APPEND)
