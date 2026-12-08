# Mesa Honeykrisp (`vulkan_asahi`) Windows 11 ARM64 Port Guide

This document describes how to integrate the `agx_device_win32` winsys layer into a **copied** Mesa build tree (`/Volumes/w11-dev/mesa-win/`) to compile the full Mesa **Honeykrisp** Vulkan 1.3/1.4 ICD (`vulkan_asahi.dll`) for Windows 11 ARM64 targeting `AppleAgx.sys`.

> **Read-Only Source Rule:** NEVER modify `<repo-root>/source/mesa-main/`. Always copy it to `/Volumes/w11-dev/mesa-win/` (or run `scripts/build_mesa_honeykrisp_win.py`, which enforces this automatically).

---

## Architecture Overview

```text
  CS:GO / CS2 / Steam / DX11-12 Apps
                 │
    DXVK (d3d11/dxgi) / vkd3d-proton (d3d12)
                 │
      Khronos Vulkan Loader (vulkan-1.dll)
                 │
   ┌─────────────┴───────────────────────────────────────────┐
   │ Option A: AppleAgxVkIcd.dll (Standalone bring-up ICD)   │
   │ Option B: vulkan_asahi.dll  (Full Mesa Honeykrisp ICD)  │
   └─────────────┬───────────────────────────────────────────┘
                 │  DRM_IOCTL_ASAHI_* (agx_win32_drm_ioctl)
   ┌─────────────▼───────────────────────────────────────────┐
   │ winsys/agx_device_win32.c  +  asahi_drm_win32_uapi.h    │
   │  - Dynamic gdi32.dll D3DKMTEscape (primary)             │
   │  - \\.\AppleAgx0 / \\.\AppleAgxWddm0 IOCTL (fallback)   │
   │  - M2 (T8112/APG28112) & M4 (T8132/T6040/T6041 APG2*)   │
   └─────────────┬───────────────────────────────────────────┘
                 │  ASI_AGX_ESC_MAGIC = 0x58474153 ('SAGX')
   ┌─────────────▼───────────────────────────────────────────┐
   │ AppleAgx.sys (WDDM 3.x KMDOD / AGX GPU Miniport)        │
   │  - UAT VMID Page Tables, RTKit/ASC FW Queues, DCP Flip  │
   └─────────────────────────────────────────────────────────┘
```

---

## Step 1: Copy Mesa & Overlay Winsys Files

Run our automated script (safe dry-run first):

```bash
python3 drivers/apple-agx-vk/scripts/build_mesa_honeykrisp_win.py --dry-run
python3 drivers/apple-agx-vk/scripts/build_mesa_honeykrisp_win.py --dest /Volumes/w11-dev/mesa-win
```

Or copy manually:

```bash
rsync -a --exclude='.git' source/mesa-main/ /Volumes/w11-dev/mesa-win/
cp drivers/apple-agx-vk/winsys/asahi_drm_win32_uapi.h /Volumes/w11-dev/mesa-win/src/asahi/lib/
cp drivers/apple-agx-vk/winsys/agx_device_win32.h     /Volumes/w11-dev/mesa-win/src/asahi/lib/
cp drivers/apple-agx-vk/winsys/agx_device_win32.c     /Volumes/w11-dev/mesa-win/src/asahi/lib/
```

---

## Step 2: Exact Drop-In Patch Points in `/Volumes/w11-dev/mesa-win/`

### 2.1 `src/asahi/lib/agx_device.h`

1. Guard Linux-only `#include <xf86drm.h>` and `#include "vdrm.h"`:
   ```c
   #ifndef _WIN32
   #include <xf86drm.h>
   #include "vdrm.h"
   #else
   #include "agx_device_win32.h"
   #endif
   ```
2. Add Win32 winsys state fields to `struct agx_device`:
   ```c
   #ifdef _WIN32
      bool is_win32;
      agx_win32_device_t win32;
   #endif
   ```

### 2.2 `src/asahi/lib/agx_device.c`

1. Route `asahi_simple_ioctl()` to `agx_win32_drm_ioctl()` when `_WIN32` is active:
   ```c
   static inline int
   asahi_simple_ioctl(struct agx_device *dev, unsigned cmd, void *req)
   {
   #ifdef _WIN32
      if (dev->is_win32) {
         return agx_win32_drm_ioctl(&dev->win32, cmd, req);
      }
   #endif
      if (dev->is_virtio) {
         return agx_virtio_simple_ioctl(dev, cmd, req);
      } else {
         return drmIoctl(dev->fd, cmd, req);
      }
   }
   ```
2. Replace direct `drmIoctl(dev->fd, ...)` calls inside `agx_bo_alloc()`, `agx_bo_free()`, `agx_drm_bo_bind()`, and `agx_bo_mmap()` with `asahi_simple_ioctl()` (and on `_WIN32`, map/unmap BOs using `agx_win32_bo_map(&dev->win32, bo->uapi_handle, bo->size)` and `agx_win32_bo_unmap(&dev->win32, bo->uapi_handle)`).
3. In `agx_open_device()`:
   ```c
   #ifdef _WIN32
   if (agx_win32_device_open(&dev->win32, NULL, NULL) != 0)
      return false;
   dev->is_win32 = true;
   dev->params   = dev->win32.params;
   /* Populate dev->ops with agx_win32_* callbacks */
   #endif
   ```
4. In `agx_close_device()`:
   ```c
   #ifdef _WIN32
   if (dev->is_win32) {
      agx_win32_device_close(&dev->win32);
      dev->is_win32 = false;
   }
   #endif
   ```

### 2.3 `src/asahi/lib/meson.build`

1. Conditionally add `'agx_device_win32.c'` on `host_machine.system() == 'windows'` and omit `'agx_device_virtio.c'` + `dep_libdrm` + `libvdrm` on Windows:
   ```meson
   if host_machine.system() == 'windows'
     libasahi_lib_files += files('agx_device_win32.c')
     asahi_winsys_deps = []
     asahi_winsys_libs = []
   else
     libasahi_lib_files += files('agx_device_virtio.c')
     asahi_winsys_deps = [dep_libdrm]
     asahi_winsys_libs = [libvdrm]
   endif
   ```

### 2.4 `src/asahi/vulkan/hk_physical_device.c` & `hk_wsi.c`

1. On `_WIN32`, bypass `drmDevicePtr` PCI/platform enumeration in `hk_physical_device_try_create()` and instantiate the single `AppleAgx.sys` adapter directly via `agx_win32_device_open()`.
2. In `hk_wsi.c`, enable Mesa's existing `wsi_common_win32.c` (`VK_KHR_win32_surface` + `VK_KHR_swapchain`) and wire swapchain presentation (`wsi_swapchain_queue_present`) to `agx_win32_present()` for zero-copy DirectFlip onto the Apple DCP framebuffer.
3. In `src/asahi/vulkan/meson.build`, add `dep_gdi32 = cc.find_library('gdi32')` on Windows and pass `vs_module_defs` for `vk_icdNegotiateLoaderICDInterfaceVersion` / `vk_icdGetInstanceProcAddr` / `vk_icdGetPhysicalDeviceProcAddr`.

### 2.5 Top-Level `meson.build`

1. Allow `with_asahi_vk` on `host_machine.system() == 'windows'` when `host_machine.cpu_family() == 'aarch64'`.
2. Ensure `-Dplatforms=windows` and `-Dvulkan-drivers=asahi` disable `with_dri` / `dep_libdrm` checks cleanly.

---

## Step 3: Meson Configure & Build (Windows 11 ARM64 MSVC / clang-cl)

From an **ARM64 Native Tools Command Prompt for VS 2022** (or cross-build using the generated `win-arm64-clang-cl-cross.ini`):

```powershell
meson setup build-win-arm64 `
  -Dbuildtype=release `
  -Dvulkan-drivers=asahi `
  -Dgallium-drivers= `
  -Dplatforms=windows `
  -Dglx=disabled `
  -Degl=disabled `
  -Dllvm=disabled `
  -Dshader-cache=enabled `
  -Dcpp_rtti=false

ninja -C build-win-arm64 src/asahi/vulkan/vulkan_asahi.dll
```

---

## Step 4: Register ICD & Stage DXVK / vkd3d-proton

```powershell
# Register standalone AppleAgxVkIcd.dll OR full Mesa Honeykrisp vulkan_asahi.dll:
.\drivers\apple-agx-vk\scripts\install_vulkan_dxvk.ps1 -IcdDir C:\AppleAgxVk -UseHoneykrisp

# Stage DXVK (DX9/10/11) + vkd3d-proton (DX12) for CS2 / Steam:
.\drivers\apple-agx-vk\scripts\install_vulkan_dxvk.ps1 `
  -DxvkArchive C:\Downloads\dxvk-arm64.tar.gz `
  -Vkd3dArchive C:\Downloads\vkd3d-proton-arm64.tar.zst `
  -GameDir "C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive\game\bin\win64"
```
