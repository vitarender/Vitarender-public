cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to vitasdk or vitasdk-softfp")
  endif()
endif()

project(VitaRender C ASM)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -fsigned-char -mcpu=cortex-a9 -mtune=cortex-a9 -Wall -Wextra")
set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")

option(VITARENDER_DEV_TOOLS   "Enable Dev Tools tab in overlay (AI perf recorder, GPU overrides)" OFF)
option(VITARENDER_ADDON_MEDIA       "Build optional VitaRenderMedia addon (mixer, HW MP4 video, VLZ4, ScePvf screen, IME)" OFF)
option(VITARENDER_ADDON_DX          "Build optional VitaRenderDX addon (COM, DInput8, XInput, DSound8 3D, DShow, D3DX9, GDI Font, Steam, IO cache, Fibers, Win32)" OFF)
option(VITARENDER_ADDON_GXM_OVERLAY "Build standalone VitaRenderGxmOverlay addon (raw SceGxm splash & overlay)" OFF)
set(VITARENDER_PCRECOMP_DIR "" CACHE PATH "Path to pcrecomp (required when VITARENDER_ADDON_DX=ON)")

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

# --- Optional Addon: VitaRenderMedia (no pcrecomp/win32hle dependency) ---
if(VITARENDER_ADDON_MEDIA OR VITARENDER_ADDON_DX)
  add_library(VitaRenderMedia STATIC
    addons/media/src/vren_mixer.c
    addons/media/src/vren_video.c
    addons/media/src/vren_vlz4.c
    addons/media/src/vren_screen.c
    addons/media/src/vren_ime.c
  )
  target_include_directories(VitaRenderMedia
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/addons/media/include
  )
  target_compile_options(VitaRenderMedia PRIVATE -O3 -mfpu=neon)
  target_link_libraries(VitaRenderMedia PUBLIC
    VitaRender
    SceAudio_stub
    SceVideodec_stub
    SceAudiodec_stub
    SceIofilemgr_stub
    SceSysmodule_stub
    ScePvf_stub
    SceCommonDialog_stub
    m
  )
endif()

# --- Optional Addon: VitaRenderDX (generic DirectX 8/9, DirectShow & Win32 HLE for pcrecomp ports) ---
if(VITARENDER_ADDON_DX)
  if(NOT EXISTS "${VITARENDER_PCRECOMP_DIR}/win32hle/win32hle.h")
    message(FATAL_ERROR "VITARENDER_ADDON_DX=ON requires VITARENDER_PCRECOMP_DIR pointing to pcrecomp")
  endif()
  add_library(VitaRenderDX STATIC
    addons/dx/src/vren_dx_com.c
    addons/dx/src/vren_dx_dinput8.c
    addons/dx/src/vren_dx_xinput.c
    addons/dx/src/vren_dx_dsound8.c
    addons/dx/src/vren_dx_dshow.c
    addons/dx/src/vren_dx_d3dx9.c
    addons/dx/src/vren_dx_gdi_font.c
    addons/dx/src/vren_dx_steam.c
    addons/dx/src/vren_dx_iocache.c
    addons/dx/src/vren_dx_fiber.c
    addons/dx/src/vren_dx_fiber_arm.S
    addons/dx/src/vren_dx_prof.c
    addons/dx/src/vren_dx_win32.c
  )
  target_include_directories(VitaRenderDX
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/addons/dx/include
    PRIVATE ${VITARENDER_PCRECOMP_DIR}/recomp32 ${VITARENDER_PCRECOMP_DIR}/win32hle
  )
  target_compile_options(VitaRenderDX PRIVATE $<$<COMPILE_LANGUAGE:C>:-O3 -mfpu=neon -fno-strict-aliasing -fwrapv>)
  target_link_libraries(VitaRenderDX PUBLIC
    VitaRender
    VitaRenderMedia
    SceCtrl_stub
    SceTouch_stub
    SceIofilemgr_stub
    SceAppUtil_stub
    m
  )
endif()

# --- Optional Standalone Addon: VitaRenderGxmOverlay (raw SceGxm, no GL ES 2.0 dependency) ---
if(VITARENDER_ADDON_GXM_OVERLAY)
  add_library(VitaRenderGxmOverlay STATIC
    addons/gxm_overlay/src/vren_gxm_overlay.c
    src/vren_jpeg.c
  )
  target_include_directories(VitaRenderGxmOverlay
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/addons/gxm_overlay/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_compile_options(VitaRenderGxmOverlay PRIVATE -O3 -mfpu=neon)
  target_link_libraries(VitaRenderGxmOverlay PUBLIC
    SceGxm_stub
    SceShaccCg_stub
    SceCtrl_stub
    SceTouch_stub
    SceRtc_stub
    ScePower_stub
    SceAudio_stub
    SceAppMgr_stub
    SceIofilemgr_stub
    SceSysmodule_stub
    m
  )
endif()
