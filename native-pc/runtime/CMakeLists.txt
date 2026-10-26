cmake_minimum_required(VERSION 3.24)
project(InfamousNativeRuntime LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The first runtime bootstrap targets Windows.")
endif()

add_executable(infamous_native_runtime WIN32 main.cpp xpps.cpp xpps.h world_stream.cpp world_stream.h scene_mesh.cpp scene_mesh.h textures.cpp textures.h character.cpp character.h renderer.cpp renderer.h player.cpp player.h game_shaders.cpp game_shaders.h light_probes.cpp light_probes.h sun_shadows.cpp sun_shadows.h)
target_compile_features(infamous_native_runtime PRIVATE cxx_std_20)
target_compile_definitions(infamous_native_runtime PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(infamous_native_runtime PRIVATE d3d11 dxgi d3dcompiler shell32)
