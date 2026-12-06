# Xbox D3D8 Compatibility Layer
#   _WIN32 -> backed by Direct3D 11 (d3d8_*.c, d3d8_combiners.c, d3d8_vsh.c)
#   POSIX  -> backed by OpenGL 3.3 core via SDL2 + libepoxy (d3d8_gl.c)

if(WIN32)
    # The Mods menu's lettering: unmodified Liberation fonts (fonts/OFL.txt),
    # turned into byte arrays at build time.
    set(XBOX_D3D8_FONT_SRCS)
    foreach(font LiberationSerif-Bold LiberationSans-Regular)
        string(REPLACE "-" "_" sym "${font}")
        string(TOLOWER "${sym}" sym)
        set(out "${CMAKE_CURRENT_BINARY_DIR}/font_${sym}.c")
        add_custom_command(OUTPUT "${out}"
            COMMAND "${CMAKE_COMMAND}" "-DIN=${CMAKE_CURRENT_SOURCE_DIR}/fonts/${font}.ttf"
                    "-DOUT=${out}" "-DNAME=k_font_${sym}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/fonts/embed.cmake"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fonts/${font}.ttf"
                    "${CMAKE_CURRENT_SOURCE_DIR}/fonts/embed.cmake"
            VERBATIM)
        list(APPEND XBOX_D3D8_FONT_SRCS "${out}")
    endforeach()
    add_library(xbox_d3d8 STATIC
        d3d8_device.c
        d3d8_resources.c
        d3d8_shaders.c
        d3d8_states.c
        d3d8_combiners.c
        d3d8_vsh.c
        d3d8_mods.c
        ${XBOX_D3D8_FONT_SRCS}
    )
    target_link_libraries(xbox_d3d8 PUBLIC platform d3d11 dxgi dxguid d3dcompiler)
else()
    add_library(xbox_d3d8 STATIC
        d3d8_gl.c
    )
    find_package(SDL2 REQUIRED)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(EPOXY REQUIRED epoxy)
    target_include_directories(xbox_d3d8 PRIVATE ${EPOXY_INCLUDE_DIRS})
    target_link_libraries(xbox_d3d8 PUBLIC platform SDL2::SDL2 ${EPOXY_LIBRARIES})
endif()

target_include_directories(xbox_d3d8 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

if(MSVC)
    target_compile_options(xbox_d3d8 PRIVATE /W4 /O2)
else()
    target_compile_options(xbox_d3d8 PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()
