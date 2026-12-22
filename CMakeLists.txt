cmake_minimum_required(VERSION 3.20)
project(dod3_freecam LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static MinHook
add_library(minhook STATIC
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)

# Static Dear ImGui (Win32 + DX11)
add_library(imgui STATIC
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_win32.cpp
    third_party/imgui/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui PUBLIC
    third_party/imgui
    third_party/imgui/backends
)
target_compile_definitions(imgui PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)

# Main ASI mod (dod3_freecam.asi)
add_library(dod3_freecam SHARED
    src/dllmain.cpp
    src/log.cpp
    src/config.cpp
    src/ue3/scanner.cpp
    src/ue3/reflect.cpp
    src/ue3/time.cpp
    src/ue3/hud.cpp
    src/ue3/camera.cpp
    src/ue3/facefx_loader.cpp
    src/ue3/cutscene_anim.cpp
    src/ue3/face_rig.cpp
    src/ue3/face_editor.cpp
    src/ue3/pose_player.cpp
    src/ue3/face.cpp
    src/ue3/postprocess.cpp
    src/ue3/dof.cpp
    src/ue3/bloom.cpp
    src/ue3/color.cpp
    src/ue3/ue3.cpp
    src/input.cpp
    src/freecam.cpp
    src/overlay.cpp
    src/photomode_ui.cpp
)
target_include_directories(dod3_freecam PRIVATE src)
target_link_libraries(dod3_freecam PRIVATE minhook imgui user32 xinput9_1_0 d3d11 dxgi)
target_compile_definitions(dod3_freecam PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
set_target_properties(dod3_freecam PROPERTIES
    OUTPUT_NAME "dod3_freecam"
    SUFFIX ".asi"
    PREFIX ""
)
