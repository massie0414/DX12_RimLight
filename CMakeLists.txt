cmake_minimum_required(VERSION 3.20)
project(DX12_RimLight LANGUAGES CXX)

add_executable(DX12_RimLight WIN32
    src/main.cpp
    src/Glb.h
    src/Animation.h
    shaders/RimLight.hlsl
)

# HLSL は実行時にコンパイルするので、ビルド対象からは外す
set_source_files_properties(shaders/RimLight.hlsl PROPERTIES HEADER_FILE_ONLY ON)

target_compile_features(DX12_RimLight PRIVATE cxx_std_17)
target_compile_definitions(DX12_RimLight PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(DX12_RimLight PRIVATE /W4 /utf-8 /permissive-)
target_link_libraries(DX12_RimLight PRIVATE d3d12 dxgi d3dcompiler user32 ole32 windowscodecs)

# シェーダーと 3D モデルを exe と同じ場所へコピーする。
# HLSL だけを変更したときも確実にコピーされるよう、独立したターゲットにしている。
add_custom_target(CopyRuntimeFiles
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/shaders" "$<TARGET_FILE_DIR:DX12_RimLight>/shaders"
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:DX12_RimLight>/assets"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/assets/hero.glb" "$<TARGET_FILE_DIR:DX12_RimLight>/assets/hero.glb"
)
add_dependencies(DX12_RimLight CopyRuntimeFiles)

set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT DX12_RimLight)
