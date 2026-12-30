# Everything optional is off, on a board with 8 MB, and the app is linked last.
# Only built, to see that it still can be.
#   scripts/idf.sh tests/variants build
cmake_minimum_required(VERSION 3.16)
set(PET ${CMAKE_CURRENT_LIST_DIR}/../../components/esp_pet)
set(SDKCONFIG_DEFAULTS "${PET}/sdkconfig.pet.defaults;${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")
set(PROJECT_VER "1.0.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(pet-minimal)
include(${PET}/app_last.cmake)
