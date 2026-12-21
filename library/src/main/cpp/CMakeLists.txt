cmake_minimum_required(VERSION 3.22.1)
project(ghostty_android CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(ghostty-vt STATIC IMPORTED)
set_target_properties(ghostty-vt PROPERTIES
    IMPORTED_LOCATION ${GHOSTTY_VT_DIR}/${ANDROID_ABI}/libghostty-vt.a)

add_library(ghostty_android SHARED
    jni_onload.cpp
    jni_util.cpp
    byte_ring.cpp
    output_queue.cpp
    session_native.cpp
    session_frame.cpp
    session_jni.cpp
    android_compat.cpp
    render_thread.cpp
    render_jni.cpp
    gl_pipeline.cpp
    glyph_atlas.cpp
    glyph_cache.cpp
    sprite_gen.cpp
    kitty_textures.cpp)

target_include_directories(ghostty_android PRIVATE
    ${GHOSTTY_VT_DIR}/include)
target_compile_definitions(ghostty_android PRIVATE GHOSTTY_STATIC)
target_compile_options(ghostty_android PRIVATE -Wall -Wextra -Wthread-safety -fvisibility=hidden -fno-exceptions -fno-rtti)
target_link_options(ghostty_android PRIVATE -Wl,-z,max-page-size=16384 -Wl,--exclude-libs,libghostty-vt.a)

target_link_libraries(ghostty_android ghostty-vt EGL GLESv3 android jnigraphics log)
