cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to vitasdk or vitasdk-softfp")
  endif()
endif()

project(VitaRender C)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -fsigned-char -mcpu=cortex-a9 -mtune=cortex-a9 -Wall -Wextra")
set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")

option(VITARENDER_DEV_TOOLS "Enable Dev Tools tab in overlay (AI perf recorder, GPU overrides)" OFF)

# --- libVitaRender.a (independent SceGxm runtime, public domain / Unlicense) ---
add_library(VitaRender STATIC
  src/vren_log.c
  src/vren_input.c
  src/vren_mem.c
  src/vren_gxm.c
  src/vren_shader.c
  src/vren_texture.c
  src/vren_fbo.c
  src/vren_state.c
  src/vren_ffp.c
  src/vren_overlay.c
  src/vren_jpeg.c
  src/vren_splash.c
)

if(VITARENDER_DEV_TOOLS)
  target_compile_definitions(VitaRender PRIVATE VREN_DEV_TOOLS=1)
endif()

target_include_directories(VitaRender
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_options(VitaRender PRIVATE -O3 -mfpu=neon)

# Link only VitaSDK system stubs
target_link_libraries(VitaRender PUBLIC
  SceGxm_stub
  SceDisplay_stub
  SceShaccCg_stub
  SceCommonDialog_stub
  SceIofilemgr_stub
  SceSysmodule_stub
  SceCtrl_stub
  SceTouch_stub
  SceAudio_stub
  SceRtc_stub
  ScePower_stub
  SceAppMgr_stub
  m
)

# Optional universal input interceptor (-Wl,--wrap=sceCtrl*/sceTouch*) for 100% in-game control blocking
add_library(VitaRenderInputWrap STATIC src/vren_input_wrap.c)
target_include_directories(VitaRenderInputWrap PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(VitaRenderInputWrap PUBLIC VitaRender SceCtrl_stub SceTouch_stub)

function(vren_enable_input_intercept target_name)
  set(_scope ${ARGN})
  target_link_libraries(${target_name} ${_scope} VitaRenderInputWrap)
  target_link_options(${target_name} PRIVATE
    -Wl,--wrap=sceCtrlPeekBufferPositive
    -Wl,--wrap=sceCtrlPeekBufferPositive2
    -Wl,--wrap=sceCtrlReadBufferPositive
    -Wl,--wrap=sceCtrlReadBufferPositive2
    -Wl,--wrap=sceTouchPeek
    -Wl,--wrap=sceTouchRead
  )
endfunction()
