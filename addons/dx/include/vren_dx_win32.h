/* VitaRenderDX: Common Win32 HLE extras (kernel32/user32/shlwapi/shfolder/shell32). */
#ifndef VREN_DX_WIN32_H
#define VREN_DX_WIN32_H

#include <stdint.h>
#include <stdbool.h>
#include "win32hle.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*VrenDxIsDirFn)(const char *guest_path, void *user);

typedef struct VrenDxWin32Config {
    uint32_t      display_width;  /* Default 960 */
    uint32_t      display_height; /* Default 544 */
    const char   *save_folder;    /* Guest path returned by SHGetFolderPathA (default "C:\\Save") */
    VrenDxIsDirFn vfs_is_dir;     /* Optional virtual directory callback for PathIsDirectoryA */
    void         *user_data;
    const char   *exe_path;       /* Optional guest exe path for GetModuleFileNameW / GetCommandLineW */
} VrenDxWin32Config;

void vrenDxWin32DefaultConfig(VrenDxWin32Config *cfg);
void vrenDxWin32Configure(const VrenDxWin32Config *cfg);

extern const win32hle_shim vren_dx_win32_shims[];
/* Optional Vista+/MSVC 2010+ shims (FLS, SList, InitOnce, Pointer encode, GetTickCount64,
 * GetFileSizeEx/SetFilePointerEx, GetLogicalProcessorInformation, IMM32/OLEAUT32/WS2_32 stubs). */
extern const win32hle_shim vren_dx_win32_modern_shims[];

#ifdef __cplusplus
}
#endif

#endif /* VREN_DX_WIN32_H */
