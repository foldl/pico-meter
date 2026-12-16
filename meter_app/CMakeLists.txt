cmake_minimum_required(VERSION 3.20)

project(pico_meter LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(IMGUI_ROOT "${CMAKE_CURRENT_LIST_DIR}/../imgui")

add_executable(pico_meter WIN32
    src/main.cpp
    src/pico_link.cpp
    src/measurement_model.cpp
    src/capture_file.cpp
    src/csv_export.cpp
    src/pico_meter.rc

    ${IMGUI_ROOT}/imgui.cpp
    ${IMGUI_ROOT}/imgui_draw.cpp
    ${IMGUI_ROOT}/imgui_tables.cpp
    ${IMGUI_ROOT}/imgui_widgets.cpp
    ${IMGUI_ROOT}/backends/imgui_impl_win32.cpp
    ${IMGUI_ROOT}/backends/imgui_impl_dx11.cpp
)

target_include_directories(pico_meter PRIVATE
    src
    ${CMAKE_CURRENT_LIST_DIR}/../shared
    ${IMGUI_ROOT}
    ${IMGUI_ROOT}/backends
)

target_compile_definitions(pico_meter PRIVATE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(pico_meter PRIVATE
        /W4
    )
    set_property(TARGET pico_meter PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
else()
    target_compile_options(pico_meter PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
endif()

target_link_libraries(pico_meter PRIVATE
    d3d11
    dxgi
    d3dcompiler
    advapi32
    comdlg32
    dwmapi
    setupapi
)

if(MSVC)
    target_link_options(pico_meter PRIVATE
        /ENTRY:mainCRTStartup
        /MANIFEST:NO
    )
else()
    target_link_options(pico_meter PRIVATE
        -static
        -static-libgcc
        -static-libstdc++
    )
endif()

include(CTest)

if (BUILD_TESTING)
    add_executable(measurement_model_smoke
        tests/measurement_model_smoke.cpp
        src/measurement_model.cpp
    )

    target_include_directories(measurement_model_smoke PRIVATE
        src
        ${CMAKE_CURRENT_LIST_DIR}/../shared
    )

    target_compile_definitions(measurement_model_smoke PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )

    if(MSVC)
        target_compile_options(measurement_model_smoke PRIVATE /W4)
        set_property(TARGET measurement_model_smoke PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    else()
        target_compile_options(measurement_model_smoke PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
    endif()

    add_test(NAME measurement_model_smoke
        COMMAND measurement_model_smoke
    )

    add_executable(capture_file_smoke
        tests/capture_file_smoke.cpp
        src/measurement_model.cpp
        src/capture_file.cpp
    )

    target_include_directories(capture_file_smoke PRIVATE
        src
        ${CMAKE_CURRENT_LIST_DIR}/../shared
    )

    target_compile_definitions(capture_file_smoke PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )

    if(MSVC)
        target_compile_options(capture_file_smoke PRIVATE /W4)
        set_property(TARGET capture_file_smoke PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    else()
        target_compile_options(capture_file_smoke PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
    endif()

    add_test(NAME capture_file_smoke
        COMMAND capture_file_smoke
    )

    add_executable(csv_export_smoke
        tests/csv_export_smoke.cpp
        src/measurement_model.cpp
        src/csv_export.cpp
    )

    target_include_directories(csv_export_smoke PRIVATE
        src
        ${CMAKE_CURRENT_LIST_DIR}/../shared
    )

    target_compile_definitions(csv_export_smoke PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )

    if(MSVC)
        target_compile_options(csv_export_smoke PRIVATE /W4)
        set_property(TARGET csv_export_smoke PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    else()
        target_compile_options(csv_export_smoke PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
    endif()

    add_test(NAME csv_export_smoke
        COMMAND csv_export_smoke
    )
endif()
