# VitaRender Optional Addons (`addons/`)

Optional static libraries built only when explicitly enabled in CMake (`OFF` by default). Ports that only link `VitaRender` compile zero addon code.

## `VitaRenderMedia` (`VITARENDER_ADDON_MEDIA=ON`)

Standalone PS Vita media/storage helpers (no `pcrecomp`/`win32hle` dependency):

- **`vren_mixer.h`** — 48 kHz stereo PCM audio mixer on Core 3 (`vrenHasCore3()`, Core 1 fallback) with soft-clipper, up to 512 voices, and 8 music rings.
- **`vren_video.h`** — Hardware H.264 + AAC `.mp4` player (`SceAvcdec` + `SceAudiodec`, Core 3 audio thread, loop/pause/volume, automatic Vita3K YUV420P2 fallback).
- **`vren_lz4.h` / `vren_vlz4.h`** — Seekable 64 KiB block-LZ4 (`.vlz4`) container reader with O(1) lookup, virtual directory queries, and optional `mods/` loose-file & `mods/*.vlz4` overrides.
- **`vren_screen.h`** — Fullscreen `ScePvf` message & fatal error screen over VitaRender with automatic `SceMsgDialog` fallback when `libshacccg.suprx` is absent.
- **`vren_ime.h`** — Native PS Vita on-screen keyboard (`SceImeDialog`) with UTF-8 ↔ UTF-16LE conversion and automatic `SceCommonDialog` presentation during `vrenSwapBuffers()`.

```cmake
set(VITARENDER_ADDON_MEDIA ON CACHE BOOL "" FORCE)
add_subdirectory(path/to/VitaRender VitaRender)
target_link_libraries(my_port PRIVATE VitaRender VitaRenderMedia)
```

## `VitaRenderDX` (`VITARENDER_ADDON_DX=ON`)

Generic DirectX 8/9, DirectShow & Win32 HLE building blocks for statically recompiled (`pcrecomp` + `win32hle`) PC ports (automatically enables `VitaRenderMedia`):

- **`vren_dx_com.h`** — COM vtable builder and automatic `stdcall` stub generator (D3D8, D3D9/9Ex, D3DX9, DInput8, DSound8, DS3D, DirectShow/VMR-9).
- **`vren_dx_dinput8.h`** — DirectInput 8 HLE (gamepad with optional radial/per-axis deadzone, reverse axis enumeration, rear touch, D-Pad override, POV hat, keyboard, mouse, and button/key/`filter_joy` callbacks).
- **`vren_dx_xinput.h`** — XInput 1.3 / 1.4 / 9.1.0 HLE (named exports + ordinals `#2..#8`, optional live rear-touch LT/RT toggle, deadzone, filter callback, automatic VitaRender menu input blocking).
- **`vren_dx_dsound8.h`** — DirectSound 8 + DirectSound3D HLE (static/streaming/duplicate buffers, 3D distance attenuation & stereo panning, backed by `vren_mixer`).
- **`vren_dx_dshow.h`** — DirectShow filter graph & VMR-9 renderless video HLE over `vren_video` (hardware MP4 playback with surface allocator and fullscreen presenter callbacks).
- **`vren_dx_d3dx9.h`** — Standard D3DX9 vector, quaternion, and LH/RH matrix math HLE shims.
- **`vren_dx_gdi_font.h`** — Dynamic GDI32 font rasterization (`CreateFontIndirectA/W`, `GetTextMetricsA/W`, `GetGlyphIndicesW`, `GetGlyphOutlineW`) backed by PS Vita `ScePvf` (Latin + Japanese) with optional persistent glyph bitmap cache (`vrenDxGdiFontSetCachePath` / `vrenDxGdiFontSaveCache`).
- **`vren_dx_steam.h`** — Configurable offline `steam_api.dll` HLE stubs with automatic PS Vita OS language detection.
- **`vren_dx_iocache.h`** — Win32 read-only RAM LRU read cache + transparent single-file 64 KiB block VLZ4 archive reader and host VFS (`vrenDxVfs*`).
- **`vren_dx_fiber.h`** — Win32 cooperative Fibers (`ConvertThreadToFiber`, `CreateFiber`, `SwitchToFiber`, `DeleteFiber`, `GetFiberData`) in ARMv7 assembly with kernel-stack pool support.
- **`vren_dx_prof.h`** — Lightweight 250 us Core 3 sampling profiler (per-phase breakdown + top-10 hot x86 function VAs for `pcrecomp` ports).
- **`vren_dx_win32.h`** — Common Win32 extras (`vren_dx_win32_shims`) plus optional Vista+/MSVC 2010+ shims (`vren_dx_win32_modern_shims`: FLS, SList, InitOnce, Pointer encode, `GetTickCount64`, `GetFileSizeEx`/`SetFilePointerEx`, processor info, offline IMM32/OLEAUT32/Crypt/WS2_32).

```cmake
set(VITARENDER_ADDON_DX ON CACHE BOOL "" FORCE)
set(VITARENDER_PCRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pcrecomp" CACHE PATH "" FORCE)
add_subdirectory(path/to/VitaRender VitaRender)
target_link_libraries(my_port PRIVATE VitaRender VitaRenderDX)
```

## `VitaRenderGxmOverlay` (`VITARENDER_ADDON_GXM_OVERLAY=ON`)

Standalone pure-C11 3.0s splash card & `L+R+SELECT` telemetry/options overlay rendered directly on an external `SceGxmContext` + `SceGxmShaderPatcher` (no OpenGL ES 2.0 layer required; works on both hard-float `vitasdk` and `vitasdk-softfp`):

- **`vren_gxm_overlay.h`** — 4-tab menu (`Cheats`, `Performance`, `Game Options`, `Tools`), per-game item registration, 5 HUD modes, INI persistence, Touch-HUD JPEG screenshots, crash-safe background live logs, and 3.0s studio intro card with QOA boot chime.

```cmake
set(VITARENDER_ADDON_GXM_OVERLAY ON CACHE BOOL "" FORCE)
add_subdirectory(path/to/Vitarender VitaRender)
target_link_libraries(my_port PRIVATE VitaRenderGxmOverlay)
```
