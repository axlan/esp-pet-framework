# Puts the app behind the framework and ESP-IDF in the image, so that a change of
# the app does not move everything else. `espet ota` only sends the 4 KB sectors
# that changed. The app is main (src with PlatformIO) and all in the project's
# components folder.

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
    set(text "")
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
        string(MAKE_C_IDENTIFIER ${name} id)
        string(APPEND text "[mapping:pet_app_${id}]\narchive: lib${name}.a\nentries:\n    * (default);\n"
               "        text->flash_text ALIGN(4096, pre, post),\n"
               "        rodata->flash_rodata ALIGN(4096, pre, post),\n"
               "        data->dram0_data ALIGN(4, pre),\n"
               "        bss->dram0_bss ALIGN(4, pre)\n\n")
    endforeach()
    file(CONFIGURE OUTPUT ${fragment} CONTENT "${text}" @ONLY)
    # Deferred arguments are read later, when ${libs} is gone, so put its value in the code.
    cmake_language(EVAL CODE
        "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]] CALL pet_keep_strings_apart ${libs})")
endfunction()
