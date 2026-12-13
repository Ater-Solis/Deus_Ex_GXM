set(DEUSEX_WARNINGS
  -Wall -Wextra -Wpedantic -Walloca -Wcast-qual
  -Wconversion -Wdouble-promotion -Wformat=2
  -Wimplicit-fallthrough -Winit-self -Wnon-virtual-dtor
  -Wold-style-cast -Woverloaded-virtual
  -Wredundant-decls -Wshadow -Wsign-conversion -Wsuggest-override
  -Wswitch-enum -Wundef -Wuninitialized -Wunused
)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
  list(APPEND DEUSEX_WARNINGS -Wno-restrict)
endif()

file(GLOB DX_ENGINE_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/core/*.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/engine/*.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/audio/*.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/extension/*.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/deusex/*.cc
)
add_library(dx-engine STATIC ${DX_ENGINE_SOURCES})
target_include_directories(dx-engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dx-engine PUBLIC miniaudio SDL2::SDL2-static)

file(GLOB DX_RENDER_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/render/*.cc)
add_library(dx-render STATIC ${DX_RENDER_SOURCES})
target_include_directories(dx-render PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(dx-render PUBLIC dx-engine vita_gxm stb_image)

file(GLOB DX_GAME_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/game/*.cc)
add_executable(deusex ${DX_GAME_SOURCES})
target_link_libraries(deusex PRIVATE dx-render SDL2::SDL2-static SDL2::SDL2main)
target_compile_definitions(deusex PRIVATE DEUSEX_GAME_DATA="ux0:data/DXV/game-data")

set_source_files_properties(
  ${CMAKE_CURRENT_SOURCE_DIR}/engine/bsp.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/extension/text_windows.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/engine/brush_builder.cc
  ${CMAKE_CURRENT_SOURCE_DIR}/engine/savegame.cc
  PROPERTIES COMPILE_OPTIONS "-Os"
)

foreach(tgt dx-engine dx-render deusex)
  target_compile_options(${tgt} PRIVATE
    ${DEUSEX_WARNINGS}
    -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
    -ffunction-sections -fdata-sections -flto=auto
    $<$<CONFIG:Debug>:-D_GLIBCXX_ASSERTIONS>
  )
endforeach()

target_link_options(deusex PRIVATE -Wl,--gc-sections -flto=auto)
set_target_properties(deusex PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")
vita_create_self(deusex.self deusex)
vita_create_vpk(DXV.vpk "DXGXM2000" deusex.self
  VERSION "01.00"
  NAME "Deus Ex"
  FILE "${CMAKE_SOURCE_DIR}/sce_sys/icon0.png" sce_sys/icon0.png
  FILE "${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/bg.png" sce_sys/livearea/contents/bg.png
  FILE "${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/startup.png" sce_sys/livearea/contents/startup.png
  FILE "${CMAKE_SOURCE_DIR}/sce_sys/livearea/contents/template.xml" sce_sys/livearea/contents/template.xml
)
