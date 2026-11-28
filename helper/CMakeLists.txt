cmake_minimum_required(VERSION 3.20)
project(JoyShockMapper-dongle-stack C)

# Static C runtime: nothing to install next to the helper
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# The stack: plain C, no operating system calls
add_library(jsmbt STATIC src/hci.c src/realtek.c src/intel.c src/le.c src/classic.c)
target_include_directories(jsmbt PUBLIC src)

if(WIN32)
	add_executable(JoyShockMapper-dongle src/main.c src/joycon2.c src/hid.c src/inject.c src/usb_win.c)
	target_link_libraries(JoyShockMapper-dongle PRIVATE jsmbt setupapi winusb user32)

	add_executable(fwtest tools/fwtest.c src/realtek.c) # offline check of the patch parser
	target_include_directories(fwtest PRIVATE src)

	add_executable(JoyShockMapper-dongle-driver tools/driver.c)
	target_link_libraries(JoyShockMapper-dongle-driver PRIVATE setupapi newdev cfgmgr32 shell32 advapi32)
	target_compile_definitions(JoyShockMapper-dongle-driver PRIVATE UNICODE _UNICODE)
endif()

if(MSVC)
	foreach(t jsmbt JoyShockMapper-dongle JoyShockMapper-dongle-driver)
		if(TARGET ${t})
			target_compile_options(${t} PRIVATE /W4 /wd4100 /D_CRT_SECURE_NO_WARNINGS)
		endif()
	endforeach()
endif()
