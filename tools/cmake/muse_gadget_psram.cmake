# The Muse BLE player keeps two PCM buffers (5.7 KB) in static internal RAM. On this board that is
# the DMA-capable RAM that the camera's descriptors and Wi-Fi need too, and the SDK doesn't allow
# external .bss, so build a copy of mg_ble.c that takes them from PSRAM. Only the player task uses
# them, never an ISR or DMA. Call after project().
function(pocket_muse_gadget_psram)
    idf_build_get_property(_components BUILD_COMPONENTS)
    if(NOT "muse_gadget_ble" IN_LIST _components)
        return()
    endif()
    idf_component_get_property(_dir muse_gadget_ble COMPONENT_DIR)
    idf_component_get_property(_lib muse_gadget_ble COMPONENT_LIB)
    get_target_property(_sources ${_lib} SOURCES)
    set(_kept ${_sources})
    list(FILTER _kept EXCLUDE REGEX "(^|/)mg_ble\\.c$")
    if(_kept STREQUAL _sources)
        return()   # the component is configured off
    endif()

    set(_original "${_dir}/mg_ble.c")
    set(_generated "${CMAKE_BINARY_DIR}/muse_gadget_psram/mg_ble.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_original}")
    file(READ "${_original}" _text)
    foreach(_buffer "fifo[MG_PLAY_MAX_OUT + MG_PLAY_CHUNK]" "rewind[MG_REWIND_MAX]")
        string(REGEX REPLACE "^([a-z]+)\\[(.*)\\]$" "\\1;\\2" _parts "${_buffer}")
        list(GET _parts 0 _name)
        list(GET _parts 1 _count)
        set(_declaration "static int16_t ${_name}[${_count}];")
        string(FIND "${_text}" "${_declaration}" _at)
        string(FIND "${_text}" "sizeof(${_name})" _sizeof_at)
        if(_at EQUAL -1 OR NOT _sizeof_at EQUAL -1)
            message(FATAL_ERROR "mg_ble.c changed upstream; can't move ${_name} to PSRAM")
        endif()
        string(REPLACE "${_declaration}"
            "int16_t *const ${_name} = heap_caps_calloc(${_count}, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);\n    assert(${_name});"
            _text "${_text}")
    endforeach()
    # Its worker's stack does no DMA either; the LP RAM is mostly free and can't serve the camera.
    set(_create "xTaskCreate(worker, \"mg_ble\", WORKER_STACK, NULL, 5, &s_worker) != pdPASS")
    string(FIND "${_text}" "${_create}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "mg_ble.c changed upstream; can't move its worker's stack to LP RAM")
    endif()
    string(REPLACE "${_create}"
        "xTaskCreateWithCaps(worker, \"mg_ble\", WORKER_STACK, NULL, 5, &s_worker, MALLOC_CAP_RTCRAM | MALLOC_CAP_8BIT) != pdPASS && ${_create}"
        _text "${_text}")
    string(PREPEND _text "#include <assert.h>\n#include \"freertos/FreeRTOS.h\"\n#include \"freertos/idf_additions.h\"\n")
    file(CONFIGURE OUTPUT "${_generated}" CONTENT "@_text@" @ONLY)
    set_property(TARGET ${_lib} PROPERTY SOURCES ${_kept} "${_generated}")
endfunction()
