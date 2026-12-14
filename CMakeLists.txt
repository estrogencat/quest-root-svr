cmake_minimum_required(VERSION 3.20)
project(quest_brightness CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# static runtime, so people don't need the vc++ redistributable
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(driver_quest_brightness SHARED
    src/driver.cpp
    src/adb.cpp
    src/address_dialog.cpp
    src/headset_finder.cpp
    src/util.cpp
    src/guardian.cpp
    src/quest_camera.cpp
    src/vd_hook.cpp
    src/hand_model.cpp
)
target_include_directories(driver_quest_brightness SYSTEM PRIVATE third_party/openvr)
target_compile_definitions(driver_quest_brightness PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(driver_quest_brightness PRIVATE /W4 /utf-8 /permissive-)
target_link_libraries(driver_quest_brightness PRIVATE iphlpapi ws2_32 shell32 ole32 user32 winmm)

# passthrough noise reduction, its own dll so it can be swapped while steamvr runs
add_library(passthrough_nr SHARED src/nr/nr.cpp)
target_compile_definitions(passthrough_nr PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(passthrough_nr PRIVATE /W4 /utf-8 /permissive- /O2)

# drop the dlls straight into the driver folder steamvr loads
set(OUT_DIR ${CMAKE_SOURCE_DIR}/quest_brightness/bin/win64)
set_target_properties(driver_quest_brightness passthrough_nr PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${OUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${OUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY_DEBUG ${OUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${OUT_DIR}
)
