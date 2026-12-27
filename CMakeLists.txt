cmake_minimum_required(VERSION 3.20)
project(DX12_RimLight LANGUAGES CXX)

add_executable(DX12_RimLight WIN32
    src/main.cpp
    shaders/RimLight.hlsl
)

# HLSL は実行時にコンパイルするので、ビルド対象からは外す
set_source_files_properties(shaders/RimLight.hlsl PROPERTIES HEADER_FILE_ONLY ON)

target_compile_features(DX12_RimLight PRIVATE cxx_std_17)
target_compile_definitions(DX12_RimLight PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(DX12_RimLight PRIVATE /W4 /utf-8 /permissive-)
target_link_libraries(DX12_RimLight PRIVATE d3d12 dxgi d3dcompiler user32)

# シェーダーを exe と同じ場所の shaders フォルダーへコピーする。
# HLSL だけを変更したときも確実にコピーされるよう、独立したターゲットにしている。
add_custom_target(CopyShaders
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/shaders" "$<TARGET_FILE_DIR:DX12_RimLight>/shaders"
)
add_dependencies(DX12_RimLight CopyShaders)

set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT DX12_RimLight)
