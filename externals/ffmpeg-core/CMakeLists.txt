# FFmpeg static libraries for Windows x64 (prebuilt/ffmpeg-windows-x64.zip, LGPL; see copyright).
if (NOT DEFINED FFMPEG_CORE_NAME)
	set(FFMPEG_CORE_NAME ffmpeg)
endif()

add_library(${FFMPEG_CORE_NAME} INTERFACE)

target_include_directories(${FFMPEG_CORE_NAME} INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")

if (NOT WIN32 OR MINGW OR NOT ARCHITECTURE STREQUAL "x86_64")
	message(FATAL_ERROR "The bundled FFmpeg libraries are for Windows x64 (MSVC ABI) only.")
endif()

set(FFMPEG_LIB_PATH "${CMAKE_BINARY_DIR}/externals/ffmpeg/lib")
if(NOT EXISTS "${FFMPEG_LIB_PATH}/avcodec.lib")
	file(MAKE_DIRECTORY "${FFMPEG_LIB_PATH}")
	execute_process(COMMAND ${CMAKE_COMMAND} -E tar xzf "${CMAKE_CURRENT_SOURCE_DIR}/prebuilt/ffmpeg-windows-x64.zip"
		WORKING_DIRECTORY "${FFMPEG_LIB_PATH}")
endif()

target_link_libraries(${FFMPEG_CORE_NAME} INTERFACE
	"psapi;strmiids;uuid;oleaut32;shlwapi;ws2_32;ole32;user32;bcrypt")

target_link_libraries(${FFMPEG_CORE_NAME} INTERFACE
	"${FFMPEG_LIB_PATH}/avformat.lib"
	"${FFMPEG_LIB_PATH}/avcodec.lib"
	"${FFMPEG_LIB_PATH}/swscale.lib"
	"${FFMPEG_LIB_PATH}/avutil.lib"
	"${FFMPEG_LIB_PATH}/avfilter.lib"
	"${FFMPEG_LIB_PATH}/swresample.lib")
