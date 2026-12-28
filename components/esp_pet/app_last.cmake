# Puts the app behind the framework and ESP-IDF in the image, so that a change of
# the app does not move everything else. `espet ota` only sends the 4 KB sectors
# that changed. The app is main (src with PlatformIO) and all in the project's
# components folder.
#
# The app starts on a sector of its own. Its constants end on a 64 KB boundary,
# because ESP-IDF has more behind them: tables, and text that is not in the image
# but has addresses, which code all over the WiFi libraries refers to. Without
# the room to grow, each 4 KB more of constants would change all that code.

# Runs once every component has its target.
function(pet_keep_strings_apart)
    foreach(lib ${ARGN})
        get_target_property(type ${lib} TYPE)
        if(NOT type STREQUAL "INTERFACE_LIBRARY")
            # Or the linker puts the app's strings among all others.
            target_compile_options(${lib} PRIVATE -fno-merge-constants)
        endif()
    endforeach()
endfunction()

function(pet_app_last fragment)
    idf_build_get_property(project_dir PROJECT_DIR)
    idf_build_get_property(components BUILD_COMPONENTS)
    set(archives "")
    set(libs "")
    foreach(component ${components})
        idf_component_get_property(dir ${component} COMPONENT_DIR)
        idf_component_get_property(name ${component} COMPONENT_NAME)
        string(FIND "${dir}/" "${project_dir}/components/" at)
        if(name STREQUAL COMPONENT_NAME OR NOT (name STREQUAL "main" OR dir STREQUAL "${project_dir}/src" OR at EQUAL 0))
            continue()
        endif()
        idf_component_get_property(lib ${component} COMPONENT_LIB)
        list(APPEND libs ${lib})
        list(APPEND archives "lib${name}.a")
    endforeach()
    # The linker script has the archives in this order, so the first and the last
    # one are the ends of the app.
    list(SORT archives)
    list(LENGTH archives count)
    set(text "")
    set(n 0)
    foreach(archive ${archives})
        math(EXPR n "${n} + 1")
        # Every entry needs a flag, or it is not placed apart from the framework.
        set(text_flags "ALIGN(4, pre)")
        set(rodata_flags "ALIGN(4, pre)")
        if(n EQUAL 1)
            set(text_flags "ALIGN(4096, pre)")
            set(rodata_flags "ALIGN(4096, pre)")
        endif()
        if(n EQUAL count)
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
    file(CONFIGURE OUTPUT ${fragment} CONTENT "${text}" @ONLY)
    # Deferred arguments are read later, when ${libs} is gone, so put its value in the code.
    cmake_language(EVAL CODE
        "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]] CALL pet_keep_strings_apart ${libs})")
endfunction()
