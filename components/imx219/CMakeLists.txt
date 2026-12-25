idf_component_register(SRCS "imx219.c" REQUIRES esp_cam_sensor)

# Nothing calls the driver by name: esp_video finds it in a linker section. Without this
# the linker would see an unused object and leave it out.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u imx219_detect")
