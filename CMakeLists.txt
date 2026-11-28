# MicroShock Dongle: MicroShock's dongle window as a program of its own. It compiles MicroShock's dongle plug-in
# (src/plugin, copied from MicroShock unchanged) and builds the dongle helper and its driver tool from helper/.
# The UI (ui/dongle.slint) was generated from MicroShock's ui/mapper.slint by make_ui.py.
cmake_minimum_required(VERSION 3.21)
project(MicroShockDongle C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PLUGIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/plugin" CACHE PATH "MicroShock's dongle plug-in (DonglePlugin.cpp and its headers)")
set(JSM_DONGLE_STACK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/helper" CACHE PATH "The dongle helper's source")

# Slint 1.18 for C++: from slint.dev's releases, found through CMAKE_PREFIX_PATH or this usual place
find_package(Slint 1.18 REQUIRED HINTS "$ENV{LOCALAPPDATA}/JSM-build-tools/slint-1.18.1")

add_executable(MicroShockDongle WIN32
    src/main.cpp
    src/stubs.cpp
    src/VirtualPads.cpp
    app.rc
    "${PLUGIN_DIR}/DonglePlugin.cpp"
)
target_include_directories(MicroShockDongle PRIVATE "${PLUGIN_DIR}")
target_compile_definitions(MicroShockDongle PRIVATE NOMINMAX UNICODE _UNICODE)
target_link_libraries(MicroShockDongle PRIVATE Slint::Slint setupapi comdlg32)

set_property(GLOBAL PROPERTY SLINT_STYLE fluent)
slint_target_sources(MicroShockDongle ui/dongle.slint)
set_property(TARGET MicroShockDongle PROPERTY SLINT_EMBED_RESOURCES embed-files)

add_custom_command(TARGET MicroShockDongle POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:slint_cpp-shared>" "$<TARGET_FILE_DIR:MicroShockDongle>/$<TARGET_FILE_NAME:slint_cpp-shared>"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/ui/fonts/OFL.txt" "$<TARGET_FILE_DIR:MicroShockDongle>/GeistMono-OFL.txt"
)

# The helper and its driver tool, in plugins\JoyShockMapper-dongle next to the exe, where the plug-in looks for them
if(EXISTS "${JSM_DONGLE_STACK_DIR}/src/hci.c")
    add_subdirectory("${JSM_DONGLE_STACK_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/JoyShockMapper-dongle" EXCLUDE_FROM_ALL)
    add_dependencies(MicroShockDongle JoyShockMapper-dongle JoyShockMapper-dongle-driver)
    add_custom_command(TARGET MicroShockDongle POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MicroShockDongle>/plugins/JoyShockMapper-dongle"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:JoyShockMapper-dongle>" "$<TARGET_FILE_DIR:MicroShockDongle>/plugins/JoyShockMapper-dongle/JoyShockMapper-dongle.exe"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:JoyShockMapper-dongle-driver>" "$<TARGET_FILE_DIR:MicroShockDongle>/plugins/JoyShockMapper-dongle/JoyShockMapper-dongle-driver.exe"
        # Intel's Bluetooth firmware and its licence: the helper looks in firmware\intel next to itself
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${JSM_DONGLE_STACK_DIR}/firmware/intel" "$<TARGET_FILE_DIR:MicroShockDongle>/plugins/JoyShockMapper-dongle/firmware/intel"
    )
else()
    message(WARNING "JoyShockMapper-dongle-stack isn't at ${JSM_DONGLE_STACK_DIR}: the helper won't be built")
endif()
