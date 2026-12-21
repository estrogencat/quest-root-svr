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

option(QB_PLANES "Fit local planes to stable passthrough points (experimental)" OFF)
option(QB_WORLD_PLANES "Keep passthrough planes fixed in the room (experimental)" OFF)
if(QB_WORLD_PLANES)
    target_compile_definitions(passthrough_nr PRIVATE QB_PLANES QB_WORLD_PLANES)
elseif(QB_PLANES)
    target_compile_definitions(passthrough_nr PRIVATE QB_PLANES)
endif()

option(QB_DEPTH_EDGES "Preserve depth changes around furniture (experimental)" OFF)
if(QB_DEPTH_EDGES)
    target_compile_definitions(passthrough_nr PRIVATE QB_DEPTH_EDGES)
endif()

option(QB_TRANSLATION_TIMING "Estimate camera timing when leaning (experimental)" OFF)
if(QB_TRANSLATION_TIMING)
    target_compile_definitions(passthrough_nr PRIVATE QB_TRANSLATION_TIMING)
endif()

option(QB_SMOOTH_TIMING "Ease sudden passthrough timing corrections (experimental)" OFF)
if(QB_SMOOTH_TIMING)
    target_compile_definitions(passthrough_nr PRIVATE QB_SMOOTH_TIMING)
endif()

option(QB_DEFER_REDRAW "Let incoming pictures finish before extra redraws" OFF)
if(QB_DEFER_REDRAW)
    target_compile_definitions(driver_quest_brightness PRIVATE QB_DEFER_REDRAW)
endif()

option(QB_VIEW_BUFFER "Even out fresh picture delivery (experimental)" OFF)
if(QB_VIEW_BUFFER)
    target_compile_definitions(driver_quest_brightness PRIVATE QB_VIEW_BUFFER)
endif()

option(QB_PACING "Collect local passthrough timings" OFF)
if(QB_PACING)
    target_compile_definitions(driver_quest_brightness PRIVATE QB_PACING)
    target_compile_definitions(passthrough_nr PRIVATE QB_PACING)
endif()

# drop the dlls straight into the driver folder steamvr loads
set(OUT_DIR ${CMAKE_SOURCE_DIR}/quest_brightness/bin/win64)
set_target_properties(driver_quest_brightness passthrough_nr PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${OUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${OUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY_DEBUG ${OUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${OUT_DIR}
)
