> [!CAUTION]
> **Disclaimer:** The developer has no idea what they are doing. This project works for their own ports and is maintained purely for personal use — anyone is free to use it at their own risk and modify it however they want.
>
> **All of the code and architecture in this repository was designed and written by LLMs, and the vast majority of future updates will also be made by LLMs.** Whether you choose to use it is completely up to you *(honestly, you probably shouldn't)* — for serious projects, use an established, community-adopted alternative instead.

<p align="center">
  <img src="vitarender.png" alt="VitaRender" width="600">
</p>

# VitaRender

A small PlayStation Vita (`SceGxm` / PowerVR SGX543MP4+) graphics runtime and OpenGL ES 2.0 subset built directly over VitaSDK system stubs (`SceGxm` and `SceShaccCg`).

Released into the **public domain ([The Unlicense](LICENSE))**: use it in open-source, closed-source, personal, or commercial projects with no restrictions.

---

## Scope & Known Limitations

VitaRender is a **focused OpenGL ES 2.0 + Cg subset** built around the specific needs of personal Vita ports — **not** a complete or fully conformant OpenGL ES 2.0 driver:

- **Shaders are Cg / `.gxp` only:** Runtime compilation expects Sony Cg source (via `libshacccg.suprx`) or precompiled `.gxp` binaries (`glShaderBinary`). There is no GLSL parser or translator.
- **Partial GLES 2.0 coverage:** Many APIs are intentionally omitted or simplified — including VAOs, cubemaps, floating-point/depth textures, multiple color attachments (MRT), `glStencilFuncSeparate`, `glCopyTexSubImage2D`, `glCompressedTexSubImage2D`, NPOT mipmaps, and OpenGL ES 1.1 fixed-function pipelines.
- **Testing scope:** Behavior is verified primarily against the specific ports this runtime was built for; other engines or edge cases may hit missing entry points or spec differences.

---

## Key Features

### Core Graphics & `SceGxm` Runtime
- **Direct `SceGxm` Lifecycle (`src/vren_gxm.c`):** Immediate context, configurable VDM/vertex/fragment/USSE ring buffers, double or triple buffered swapchain, tiled `S8D24` depth/stencil, display queue callback, `SceCommonDialog` integration, and multi-target FBO scene switching.
- **Live Hardware Anti-Aliasing (`MSAA 1x / 2x / 4x`):** Runtime switchable hardware MSAA (`SCE_GXM_MULTISAMPLE_NONE`, `2X`, `4X`) with automatic color downscale resolve, hardware-accurate `1×2` / `2×2` depth-stencil sample layouts, automatic VRAM pool fallback, and per-MSAA patched fragment program caching.
- **Off-Pool GPU Memory Manager (`src/vren_mem.c`):** 24-bin segregated free-list allocator with slab-recycled metadata, `SceKernelLwMutex` thread safety, alignment and coalescing across `CDRAM`, GPU-mapped uncached `LPDDR`, cached `LPDDR`, and `USSE` pools, plus a per-frame bump scratch ring (`vrenAllocScratch`) and typed frame-delayed garbage collector (`vrenDeferredFree` / patched programs / shaders / render targets).
- **Runtime Cg Compiler (`src/vren_shader.c`):** Direct wrapper over Sony's `SceShaccCg_stub` (`ur0:data/libshacccg.suprx`), precompiled `.gxp` loader (`glShaderBinary`), `SceGxmShaderPatcher` integration, dynamic uniform array & sampler reflection, and built-in fullscreen clear pipeline.
- **Textures & Hardware Compression (`src/vren_texture.c`):** Linear, strided, and Morton-swizzled textures (`RGBA8`, `RGB8`, `RGB565`, `RGBA4444`, `RGBA5551`, `L8`, `A8`), hardware S3TC `DXT1`/`DXT3`/`DXT5` block-swizzled textures (`glCompressedTexImage2D` → `UBC1`/`UBC2`/`UBC3`, POT & NPOT), filtering overrides, and automatic VRAM → RAM spillover.
- **Framebuffers & Renderbuffers (`src/vren_fbo.c`):** Offscreen `SceGxmRenderTarget` color attachments and tiled `S8D24` depth/stencil renderbuffers (`glFramebufferTexture2D`, `glFramebufferRenderbuffer`, `glCheckFramebufferStatus`, `glReadPixels`).
- **Fast GLES2 Draw Core (`src/vren_state.c`):** VBOs/IBOs, zero-copy external GPU buffers (`vrenBufferDataExternal`), interleaved vertex stream coalescing, NEON-accelerated uniform buffer uploads, zero-copy sequential index buffer for `glDrawArrays`, MRU cached `SceGxmVertexProgram` / `SceGxmFragmentProgram` variants, optional client-array auto-batcher, and FBO-aware Y-orientation & culling.
- **Automatic Core 3 Offloading (`vrenHasCore3()`):** Automatically detects the 4th Cortex-A9 core (when `CapUnlocker` is installed) and offloads background threads (JPEG screenshots, live support log, splash audio, and optional media threads) off Cores 0–2.
- **Optional Addons (`addons/`, `OFF` by default):**
  - `VitaRenderMedia` (`VITARENDER_ADDON_MEDIA=ON`): 48 kHz stereo `SceAudio` mixer, hardware H.264/AAC `.mp4` player (`SceAvcdec`/`SceAudiodec`), and seekable `.vlz4` container + `mods/` overlay.
  - `VitaRenderDX` (`VITARENDER_ADDON_DX=ON`): Reusable DirectX 8/9 COM vtable builder, DirectInput 8, DirectSound 8 3D, DirectShow/VMR-9, RAM LRU I/O cache + single-file VLZ4, and Win32 HLE helpers for `pcrecomp` ports (see [addons/README.md](addons/README.md)).

### Built-In Overlay, In-Game Menu & Branding
- **Universal In-Game Menu (`L + R + SELECT`):** Clean 4-tab overlay (`Cheats`, `Performance`, `Game Options`, `Dev Tools`) with automatic input blocking via `vren_enable_input_intercept()` (`-Wl,--wrap=sceCtrl*/sceTouch*`) so menu navigation never leaks into the game.
- **Telemetry Report Export (`Dev Tools → Save Logs.txt`):** Exports a compact diagnostic report (`ux0:data/vitarender/logs/<TITLEID>_logs.txt`) containing live FPS + 30-second FPS history, CPU/GPU clocks & per-core load, VRAM/RAM usage, temperature/battery, and numeric event codes (`vrenReportEvent`).
- **Performance Telemetry HUDs (`src/vren_overlay.c`):**
  - `Compact` (fixed-width top/bottom bar with FPS, min/max, frametime sparkline, CPU, GPU/temp, VRAM & RAM)
  - `Compact Plus` (adds a second row with per-core `C0..C3` usage, battery %, wattage, voltage & remaining time)
  - `Full Telemetry` (detailed card with frametime graph, draws/tris/FBO/shader switches, live object counts & clocks)
  - `FPS Only`
- **One-Tap JPG Screenshots (`src/vren_jpeg.c`):** Tap anywhere on the visible Performance HUD on the PS Vita front touchscreen (or trigger from `Performance → Take Screenshot Now (JPG)`) to capture a compact baseline JPEG (encoded asynchronously on a background thread with zero gameplay stutter) saved to `ux0:data/vitarender/screenshot/<TITLEID>/`.
- **Customizable UI Theme Color:** Set a per-game default accent color (`cfg.theme_color_rgb` / `vrenSetThemeColor(0xRRGGBB)`), or let the user pick live in `Performance → UI Theme Color` (`Game Default`, `Vita Blue`, `Crimson`, `Gold`, `Violet`, `Emerald`, `Amber`, `Platinum`), persisted per Title ID.
- **Minimalist 2D Engine Card Splash & QOA Boot Sound (`src/vren_splash.c`):** Optional 3.0-second 60 FPS OLED boot card displaying the 2×-supersampled `Inter.ttf` **`VitaRender`** wordmark tinted with the active theme color, paired with an embedded QOA-compressed 48 kHz stereo boot chime (`src/vren_splash_audio.h`, decoded in RAM on Core 1 and played via `SceAudioOut`; releases 100% of GPU and audio resources cleanly before handing off to the game).
- **Developer Tools (`Dev Tools` tab):** Includes 600-frame CSV/summary performance recorder, `Null-GPU` draw skip, resource inspector dump, single-frame draw-call trace, wireframe/cull/depth/opaque overrides, persistent dev settings toggle, and an active dev status indicator.

---

## Repository Layout

```text
VitaRender/
├── CMakeLists.txt              # Static libraries (VitaRender, VitaRenderInputWrap, optional addons)
├── LICENSE                     # The Unlicense (Public Domain)
├── README.md                   # This documentation
├── vitarender.png              # Repository header logo banner
├── addons/                     # Optional VitaRenderMedia & VitaRenderDX libraries (OFF by default)
├── include/
│   ├── vitarender.h            # Core public C API (init, memory, MSAA, themes, menu registration)
│   └── vren_gl.h               # OpenGL ES 2.0 / GL compatibility API
├── src/
│   ├── vren_gxm.c              # SceGxm context, swapchain, live MSAA, frame presentation
│   ├── vren_mem.c              # GPU pools, per-frame scratch ring, deferred GC
│   ├── vren_shader.c           # SceShaccCg runtime compiler, .gxp loader, disk cache, reflection
│   ├── vren_texture.c          # Texture, mipmaps & S3TC DXT1/3/5 swizzling & sampling
│   ├── vren_fbo.c              # Offscreen FBOs (with optional MSAA) & depth/stencil RBOs
│   ├── vren_state.c            # GLES2 pipeline state machine & NEON draw core
│   ├── vren_overlay.c          # Performance HUDs, L+R+SELECT menu, themes, touch screenshots, Dev Tools
│   ├── vren_jpeg.c             # Self-contained baseline 4:2:0 JFIF JPEG encoder (zero external deps)
│   ├── vren_splash.c           # 3.0s minimalist 2D Engine Card intro
│   ├── vren_input.c            # Raw controller polling & menu grace window
│   ├── vren_input_wrap.c       # Optional --wrap input blocker library
│   ├── vren_font_atlas.h       # Generated 256x128 4-bit anti-aliased UI font atlas
│   ├── vren_splash_logo.h      # Generated 512x128 4-bit supersampled wordmark texture
│   └── vren_splash_audio.h     # Generated QOA-compressed 48 kHz stereo boot chime
└── tools/
    ├── fonts/Inter.ttf         # Inter variable font (SIL OFL 1.1)
    ├── fonts/OFL.txt           # SIL Open Font License 1.1
    ├── gen_font_atlas.py       # Regenerates src/vren_font_atlas.h
    ├── gen_splash_logo.py      # Regenerates src/vren_splash_logo.h
    └── gen_splash_audio.py     # Regenerates src/vren_splash_audio.h from an audio clip
```

---

## CMake Integration

Add `VitaRender` as a subdirectory in your Vita project's `CMakeLists.txt`:

```cmake
add_subdirectory(VitaRender)

target_link_libraries(my_vita_app PRIVATE VitaRender)

# Optional: automatically block game pad/touch input while the L+R+SELECT menu is open
vren_enable_input_intercept(my_vita_app PRIVATE)
```

> **Toolchain note:** Works with both stock `vitasdk` and `vitasdk-softfp`. Build directories must not contain spaces (`vita.cmake` splits packing arguments on spaces).

---

## Quick Start (C API)

### 1. Initialization & Per-Game Theme

```c
#include <vitarender.h>
#include <vren_gl.h>

VrenConfig cfg;
vrenDefaultConfig(&cfg);
cfg.width                  = 960;
cfg.height                 = 544;
cfg.display_buffers        = 3;
cfg.msaa                   = VREN_MSAA_NONE; /* or VREN_MSAA_2X / VREN_MSAA_4X */
cfg.wait_vblank            = true;
cfg.ram_pool_size          = 0;              /* 0 = auto-size from free memory */
cfg.cdram_pool_size        = 0;
cfg.ram_reserve_bytes      = 32u << 20;      /* Leave 32 MiB main RAM for the app */
cfg.cdram_reserve_bytes    = 8u  << 20;      /* Leave 8 MiB CDRAM free */
cfg.scratch_size_per_frame = 2u  << 20;      /* 2 MiB per-frame bump scratch */
cfg.show_splash            = true;           /* 3.0s 2D Engine Card on boot */
cfg.enable_overlay         = true;           /* L+R+SELECT menu & stats HUD */
cfg.theme_color_rgb        = 0x38B6FFu;      /* Default UI & splash accent color */

if (!vrenInit(&cfg)) {
    /* handle init failure */
}
```

### 2. Registering Per-Game Cheats, Options & Dev Toggles

```c
static bool g_god_mode = false;
static int  g_res_idx  = 0;
static const char *k_res_labels[] = { "960x544 (Native)", "720x408", "640x368" };

vrenRegisterCheatBool("God Mode", &g_god_mode, NULL, NULL);

vrenRegisterGameOptionSection("GRAPHICS");
vrenRegisterGameOptionInt("Resolution", &g_res_idx, 0, 2, 1, k_res_labels, on_save_cb, NULL);
vrenMarkLastItemRequiresRestart(); /* Opens informational "Restart Required" modal (OK) */

vrenRegisterDevBool("Game Log (log.txt)", &g_log_enabled, on_log_toggle_cb, NULL);
```

### 3. Live Anti-Aliasing (MSAA) & Theme Control

```c
/* Switch hardware MSAA live between frames (VREN_MSAA_NONE, VREN_MSAA_2X, VREN_MSAA_4X) */
vrenSetMsaaMode(VREN_MSAA_2X);
VrenMsaaMode active = vrenGetMsaaMode();

/* Update per-game default accent color or built-in preset at runtime */
vrenSetThemeColor(0xFF3B5Cu);                /* Custom RGB (e.g. Crimson) */
vrenSetThemePreset(VREN_THEME_GAME_DEFAULT); /* Or VREN_THEME_BLUE .. VREN_THEME_PLATINUM */
```

### 4. Main Loop & Shutdown

```c
while (running) {
    glClearColor(0.05f, 0.07f, 0.12f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    /* Standard OpenGL ES 2.0 draw calls ... */

    vrenSwapBuffers(true); /* Renders HUD/menu if active and presents frame */
}

vrenShutdown();
```

---

## In-Game Menu (`L + R + SELECT`) & Persistence

Press **`L + R + SELECT`** at any time to open or close the overlay menu:

| Tab | Built-In Options |
|---|---|
| **Cheats** | Per-game toggles/actions registered via `vrenRegisterCheat*` |
| **Performance** | `Performance HUD` (`Off`, `Compact`, `Compact Plus`, `Full Telemetry`, `FPS Only`), `HUD Corner`, `Frametime Graph`, `CPU Telemetry`, `GPU & Temperature`, `VRAM & RAM Usage`, `Tap HUD for Screenshot (JPG)`, `Take Screenshot Now (JPG)`, `UI Theme Color`, `Reset Min / Max FPS` |
| **Game Options** | Categorized into **Display & Engine** (`Target FPS / V-Sync`, `Anti-Aliasing (MSAA)`, `Texture Filter`), **System & Boot** (`CPU / GPU Clocks`, `Boot Splash`, `Boot Splash Sound`), plus custom per-game categories via `vrenRegisterGameOptionSection()` and automatic informational **Restart Required** modal notices via `vrenMarkLastItemRequiresRestart()` |
| **Dev Tools** | `Save Logs.txt`, `Remember Dev Settings`, `Record 10s Perf Report`, `Null-GPU`, `Dump Textures & Shaders`, `Dump Next Frame Trace`, `Wireframe Mode`, `Culling Override`, `Depth Test`, `Force Opaque`, plus per-game toggles via `vrenRegisterDev*` |

> **MSAA note:** Hardware MSAA applies directly to the main display backbuffer and (when `cfg.fbo_msaa` is enabled) to 3D offscreen scene FBOs (depth-attached targets ≥ `256×144`), resolving on-chip into 1× linear color textures with zero extra color VRAM and automatic fallback to 1× if CDRAM/VRAM is tight.

Settings are saved automatically per Title ID at `ux0:data/vitarender/<TITLEID>.ini`:

```ini
hud_mode=1
hud_corner=0
hud_graph=1
hud_cpu=1
hud_gpu=1
hud_mem=1
vsync=0
clock=0
tex_filter=0
msaa=0
splash=1
splash_sfx=1
touch_shot=1
ui_theme=0
```

---

## Building the Static Libraries

### Linux / macOS / MSYS2
```bash
cmake -S VitaRender -B build-vitarender -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-vitarender
```

### Windows (PowerShell + `vitasdk-softfp` + Ninja)
```powershell
$env:VITASDK = "C:\path\to\vitasdk-softfp"
cmake -S VitaRender -B C:\build-vitarender -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build C:\build-vitarender
```

### Runtime Requirement
For runtime Cg compilation (`glShaderSource` + `glCompileShader`), the target PS Vita or Vita3K instance must have Sony's `libshacccg.suprx` installed at `ur0:data/libshacccg.suprx` (never bundled). Precompiled `.gxp` binaries loaded via `glShaderBinary` do not require it.

---

## Roadmap / To-Do

Planned improvements to broaden engine and game-port compatibility:

- [x] **Persistent disk `.gxp` shader cache** (`ux0:data/vitarender/cache/`) to skip runtime Cg recompilation on repeat launches and eliminate shader-compile stutters.
- [ ] **Extended texture helpers:** `glCompressedTexSubImage2D`, `glGetTexImage`, and `glCopyTexSubImage2D`.
- [x] **Full mipmap support:** `glGenerateMipmap`, multi-level uploads (`level > 0`), and `GL_*_MIPMAP_*` sampler filtering.
- [ ] **Dynamic loader & batching support:** `vrenGetProcAddress`, `glMultiDrawArrays`, `glDrawRangeElements`, and VAOs (`glGenVertexArrays` / `glBindVertexArray`).
- [ ] **Optional OpenGL ES 1.1 Fixed-Function layer (`vren_ffp.c`):** Matrix stacks (`glMatrixMode`, `glPushMatrix`, `glLoadMatrixf`, `glOrthof`), legacy client pointers (`glVertexPointer`, `glTexCoordPointer`, `glColorPointer`, `glNormalPointer`), `glAlphaFunc`, `glTexEnv*`, `glFog*`, and `glLight*` backed by an internal Cg uber-shader.
- [ ] **Native PowerVR & mobile compressed formats:** Hardware `PVRTC` (2bpp / 4bpp) and `ETC1` decoding.
- [ ] **Optional lightweight GLSL ES 1.00 → Cg translator** for games/engines that supply raw GLSL shaders instead of Cg.
- [x] **Optional MSAA on offscreen scene FBOs** (in addition to the main display backbuffer).
- [ ] **Advanced texture targets:** Cubemaps (`GL_TEXTURE_CUBE_MAP`), floating-point textures (`RGBA16F`), and depth textures.
- [ ] **Overlay QoL:** Configurable menu hotkey combo.

---

## Contributions

Bug reports, pull requests, and real PS Vita hardware test feedback are always welcome.

---

## Credits & Optional Plugins

- **[CapUnlocker](https://github.com/GrapheneCt/CapUnlocker)** by GrapheneCt — optional kernel plugin that unlocks the 4th Cortex-A9 core (automatically detected by `vrenHasCore3()` to offload background threads).
- **[VitaSDK](https://vitasdk.org/)** — PlayStation Vita open-source toolchain and system stubs.
- **[Inter](https://rsms.me/inter/)** — UI/splash font (SIL OFL 1.1).

---

## License

**VitaRender** source code is released into the public domain under **[The Unlicense](LICENSE)** — do whatever you want with it (copy, modify, redistribute, close-source, sell, or embed in any project) with no attribution or license restrictions required.

- Third-party asset notice: `tools/fonts/Inter.ttf` (used to generate the embedded bitmap atlases `src/vren_font_atlas.h` and `src/vren_splash_logo.h`) is licensed under the **SIL Open Font License 1.1** (see [`tools/fonts/OFL.txt`](tools/fonts/OFL.txt)).
