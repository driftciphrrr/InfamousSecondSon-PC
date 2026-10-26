cmake_minimum_required(VERSION 3.24)
project(InfamousAssetInspector LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The first inspector prototype targets Windows.")
endif()

add_executable(infamous_asset_inspector WIN32 main.cpp)
target_compile_features(infamous_asset_inspector PRIVATE cxx_std_20)
target_compile_definitions(infamous_asset_inspector PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(infamous_asset_inspector PRIVATE comdlg32)
