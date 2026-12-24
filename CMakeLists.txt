#=====================================================================
#
# MushIMTip - Win32 IME status tip that follows the text caret
#
# Directory layout:
#   src/     Source code
#   scripts/ Build scripts
#   bin/     Build artifacts (executables)
#   build/   CMake build directory
#
#=====================================================================
cmake_minimum_required(VERSION 3.20)

project(MushIMTip VERSION 0.1.0 LANGUAGES CXX)

#---------------------------------------------------------------------
# Global settings
#---------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Source files are UTF-8; MSVC requires this to be specified explicitly
if(MSVC)
	add_compile_options(/utf-8 /W4)
endif()

set(MUSHIMTIP_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# Executables go to bin/
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${MUSHIMTIP_ROOT}/bin)

#---------------------------------------------------------------------
# Targets
#---------------------------------------------------------------------
add_executable(MushIMTip WIN32
	src/main.cpp
	src/ime.cpp
	src/caps_lock.cpp
	src/caret_uia.cpp
	src/caret_msaa.cpp
	src/caret_helper.cpp
	src/input_monitor.cpp
	src/debug_log.cpp
	src/config.cpp
	src/settings_dialog.cpp
	src/tip_window.cpp
)

add_library(MushIMTipCaret SHARED src/caret_probe.cpp src/caret_weixin.cpp)
target_compile_definitions(MushIMTipCaret PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(MushIMTipCaret PRIVATE ole32 oleaut32 oleacc uiautomationcore imm32)
add_dependencies(MushIMTip MushIMTipCaret)

# helper.ps1 随 exe 部署（caret_helper 运行时在 exe 旁查找）。
add_custom_command(TARGET MushIMTip POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		${MUSHIMTIP_ROOT}/scripts/helper.ps1
		$<TARGET_FILE_DIR:MushIMTip>/helper.ps1
)

target_compile_definitions(MushIMTip PRIVATE
	UNICODE
	_UNICODE
	WIN32_LEAN_AND_MEAN
	NOMINMAX
)

target_link_libraries(MushIMTip PRIVATE imm32 oleacc comdlg32 comctl32)
