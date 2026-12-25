# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Allow managed deps (sepfy/libpeer, sepfy/srtp, sepfy/usrsctp) that still use
# cmake_minimum_required(<3.5) — CMake 4.x dropped that compat. Cache var covers the
# main configure; ENV covers the component-requirements child process project() spawns.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
set(ENV{CMAKE_POLICY_VERSION_MINIMUM} 3.5)

# Wi-Fi builds cannot configure without this. The component manager's "new versions
# available" check reads every published esp_hosted, and 3.1.0 (2026-11-05) makes
# dependencies conditional on Kconfig symbols our pinned 2.12.6 does not define. The
# check reports them as missing and the configure step fails with "Missing required
# kconfig option after retry". Versions are pinned in main/idf_component.yml anyway.
set(ENV{IDF_COMPONENT_CHECK_NEW_VERSION} 0)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)

add_compile_options(
    -Wno-format
    -Wno-unused-variable
    -Wno-missing-field-initializers
    -Wno-unused-but-set-variable
    -Wno-cast-function-type
    -Wno-ignored-qualifiers
)

project(esp32p4-ipc)
