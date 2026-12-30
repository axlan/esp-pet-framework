# Optional: links the app behind everything else, so that a small change of the app
# does not move the framework and ESP-IDF around it. `espet ota` only sends the 4 KB
# sectors that differ, so updates get much faster while developing. Takes up to
# 70 KB of flash. In the project's CMakeLists.txt, behind project():
#
#   include(<path to>/components/esp_pet/app_last.cmake)
#
# The app is main (src with PlatformIO) and all in the project's components folder.
# It takes both of these. Either one alone hardly helps:
# - Sections of its own. The app starts on a sector boundary, and its constants end
#   on a 64 KB boundary, because ESP-IDF has more behind them: tables, and text that
#   is not in the image but has addresses, which code all over the WiFi libraries
#   refers to. Without the room to grow, each 4 KB more would change all that code.
# - Strings of its own. The linker otherwise sorts the app's strings in among all others.
idf_build_get_property(project_dir PROJECT_DIR)
idf_build_get_property(build_dir BUILD_DIR)
idf_build_get_property(components BUILD_COMPONENTS)
set(archives "")
foreach(component ${components})
    idf_component_get_property(dir ${component} COMPONENT_DIR)
    idf_component_get_property(name ${component} COMPONENT_NAME)
    idf_component_get_property(lib ${component} COMPONENT_LIB)
    string(FIND "${dir}/" "${project_dir}/components/" at)
    get_target_property(type ${lib} TYPE)
    if((name STREQUAL "main" OR dir STREQUAL "${project_dir}/src" OR at EQUAL 0)
       AND NOT name STREQUAL "esp_pet" AND NOT type STREQUAL "INTERFACE_LIBRARY")
        target_compile_options(${lib} PRIVATE -fno-merge-constants)
        list(APPEND archives "lib${name}.a")
    endif()
endforeach()

# The linker script has the archives in this order, so the first and the last one
# are the ends of the app.
list(SORT archives)
list(GET archives 0 first)
list(GET archives -1 last)
set(text "")
foreach(archive ${archives})
    # Every entry needs a flag, or it is not placed apart from the framework.
    set(text_flags "ALIGN(4, pre)")
    set(rodata_flags "ALIGN(4, pre)")
    if(archive STREQUAL first)
        set(text_flags "ALIGN(4096, pre)")
        set(rodata_flags "ALIGN(4096, pre)")
    endif()
    if(archive STREQUAL last)
        string(APPEND text_flags " ALIGN(4096, post)")
        string(APPEND rodata_flags " ALIGN(65536, post)")
    endif()
    string(MAKE_C_IDENTIFIER ${archive} id)
    string(APPEND text "[mapping:pet_app_${id}]\narchive: ${archive}\nentries:\n    * (default);\n"
           "        text->flash_text ${text_flags},\n"
           "        rodata->flash_rodata ${rodata_flags},\n"
           "        data->dram0_data ALIGN(4, pre),\n"
           "        bss->dram0_bss ALIGN(4, pre)\n\n")
endforeach()
file(CONFIGURE OUTPUT ${build_dir}/pet_app_last.lf CONTENT "${text}" @ONLY)
# As LDFRAGMENTS of a component does. ESP-IDF reads the list after this file.
idf_build_set_property(__LDGEN_FRAGMENT_FILES "${build_dir}/pet_app_last.lf" APPEND)
