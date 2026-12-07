# Apple Silicon Hardware Media Engine Architecture (AVD / AVE2 / AJP / APR) for Native Windows 11 ARM64

**Target Primary Hardware:** Apple M2 (`T8112` / `Mac14,2` — 100% live ADT verified from `/Volumes/w11-dev/cache/mac14_2_adt_live.bin`)  
**Multi-SoC Extensibility:** Apple M1 (`T8103`), M2 Pro/Max (`T6020`/`T6021`), M4 (`T8132`), M4 Max (`T6041` / `Mac16,5` — live IODT verified)  
**Driver Stack:** `AppleMedia.sys` (KMDF 1.33, `ACPI\APM08112` / `ACPI\APPL000E`) + `AppleMediaMft.dll` (`IMFTransform`) + Phase-3 Zero-Copy AGX (`D3D12 Video` / `Vulkan Video`)

---

## 1. Executive Summary & Honest Capability Matrix

Apple Silicon's Media Engine is **not** a single monolithic block — it is a cluster of five independent hardware IP blocks, each with its own `DART-T8110` 16 KiB IOMMU, AIC2/AIC3 interrupts, and PMGR power-domain hierarchy.

Being 100% honest about silicon generations avoids wasted bring-up effort and sets accurate expectations for Windows 11 apps:

| Feature / Hardware IP | Apple M1 (`T8103`) | **Apple M2 (`T8112`, Live Target)** | Apple M3 (`T8122`) | Apple M4 Max (`T6041`, Live IODT) |
| :--- | :---: | :---: | :---: | :---: |
| **AVD** H.264 / AVC Decode (up to 4K/8K, NV12) | HW (`avd-v3`) | **HW (`avd-v4`, 112k sps)** | HW | HW (`avd-v6`) |
| **AVD** HEVC / H.265 Decode (8-bit NV12 & 10-bit P010) | HW | **HW (8-bit & 10-bit)** | HW | HW |
| **AVD** VP9 Decode (Profile 0 8-bit & Profile 2 10-bit) | HW | **HW (8-bit & 10-bit)** | HW | HW |
| **AVD** AV1 Decode | **NO (SW Fallback)** | **NO (SW Fallback via MFT/`dav1d`)** | **HW** | **HW** |
| **AVE** H.264 & HEVC Encode (`ave2` coprocessor) | HW (1× AVE) | **HW (1× `ave2`, 4K60, NV12/P010)** | HW (1× AVE) | **HW (2× `ave0`+`ave1`, 8K)** |
| **APR** Apple ProRes 422 / 4444 Codec (`apr`) | **NO** | **HW (1× `apr,c0`)** | HW | **HW (2× `apr0`+`apr1`)** |
| **AJP** Hardware Baseline JPEG Decode (`jpeg0/1`) | HW (2×) | **HW (2× `jpeg0`+`jpeg1`, `e0008`)** | HW (2×) | HW (2×) |
| **MSR** Media Scaler & Rotator (`scaler0`) | HW (1×) | **HW (1× `scaler0`, hw-ver 13)** | HW | **HW (2× `scaler0`+`scaler1`)** |
| **DART IOMMU Architecture** | `dart,t8020` | **`dart,t8110` (16 KiB, 44-bit PA)** | `dart,t8110` | `dart,t8110` |

> **Key Architectural Distinction (AVD vs. AVE2):**
> - **AVD (Decoder)** is programmed primarily through a **single sequential command-stream register** (`ctrl @ +0x1100000`) plus a lightweight embedded **ARM Cortex-M3 (`cm3`)** co-processor running open-source clean-room firmware (`AsahiLinux/avd-fw`, ~48–64 KiB unsigned code RAM) to report decode completion/error IRQs. **No proprietary macOS binary firmware blob is required for AVD!**
> - **AVE2 (Encoder)** (`compatible = "ave2"`) has `pre-loaded = 1` and `segment-names = "__TEXT;__DATA"` in live `Mac14,2` ADT. It runs an embedded RTKit/AKF-class coprocessor firmware pre-loaded into DRAM by iBoot (with `DART`, `CPUDART`, `SMMU`, and `CPU_DAPF`). Windows/EL2 must either preserve the iBoot pre-loaded `__TEXT;__DATA` DRAM reservations across UEFI boot OR load extracted firmware via EL2/KMDF before releasing `AVE2` from reset.

---

## 2. Live `Mac14,2` (`T8112`) Ground-Truth Hardware Media Map

All addresses, sizes, AIC2 interrupt numbers, DART Stream IDs, and PMGR power-state registers below were extracted directly from `/Volumes/w11-dev/cache/mac14_2_adt_live.bin` and cross-checked against upstream Asahi Linux `t8112.dtsi`.

### 2.1 MMIO Apertures & Sub-Regions (`T8112`)

| Node | `compatible` | Region | Physical Base | Size | Notes / Hardware Role |
| :--- | :--- | :--- | :---: | :---: | :--- |
| **`avd`** | `avd,t8103`, `avd,t8112` | `reg[0]` (Unified) | `0x0268000000` | `0x01404000` (20,496 KiB) | `avd-version=4`, `ads-present=1`, `h264-level=42` |
| ↳ `piodma` | *(sub-block `+0x1070000`)* | PIODMA | `0x0269070000` | `0x00004000` (16 KiB) | Command/descriptor PIO DMA (uses DART SID 1) |
| ↳ `code` | *(sub-block `+0x1080000`)* | CM3 Code RAM | `0x0269080000` | `0x00010000` (64 KiB) | Embedded ARM Cortex-M3 open firmware (`avd-fw`) |
| ↳ `sram` | *(sub-block `+0x1090000`)* | CM3 SRAM | `0x0269090000` | `0x00010000` (64 KiB) | CM3 internal scratchpad & ring state |
| ↳ `mbox` | *(sub-block `+0x10A0000`)* | CM3 Mailbox | `0x02690A0000` | `0x00004000` (16 KiB) | Doorbell TX/RX & `mbox0..3`/`flag0..1` IRQ ctrl |
| ↳ `ctrl` | *(sub-block `+0x1100000`)* | Decode Control | `0x0269100000` | `0x00010000` (64 KiB) | Single-register sequential `cm3_*` command FIFO |
| **`dart-avd`** | `dart,t8110` | `reg[0]` | `0x0269010000` | `0x00004000` (16 KiB) | `dart-id=20`, SIDs `0` (`avd`), `1` (`piodma`), `2` (`adsbuf`) |
| **`ave`** | `ave2` | `reg[0]` Core | `0x0267100000` | `0x0045C000` (4,464 KiB) | AVE2 video encoder pipes / motion estimation |
| | | `reg[1]` SRAM | `0x0267800000` | `0x00800000` (8,192 KiB) | AVE2 internal SRAM / command queue window |
| | | `reg[2]` ASC/AKF | `0x0267050000` | `0x00008000` (32 KiB) | AVE2 coprocessor CPU ctrl & RTKit mailbox |
| | | `reg[3]` VENC PMGR | `0x023B708000` | `0x00004000` (16 KiB) | Sub-PMGR (`VENC_DMA`, `PIPE4/5`, `ME0/1`) |
| | | `reg[4]` Fabric | `0x0266000000` | `0x01000000` (16,384 KiB) | AVE2 fabric / aux aperture |
| **`dart-ave`** | `dart,t8110` | `reg[0]` DART | `0x0267030000` | `0x00004000` (16 KiB) | `dart-id=19`, SIDs `0` (`mapper-ave`), `15` (`bypass-15`) |
| | | `reg[1]` CPUDART | `0x0267040000` | `0x00004000` (16 KiB) | AVE2 coprocessor CPU DART (`vm_base=0x800000000`) |
| | | `reg[2]` SMMU | `0x0267020000` | `0x00004000` (16 KiB) | AVE2 SMMU instance |
| | | `reg[3]` CPU_DAPF | `0x0267044000` | `0x00004000` (16 KiB) | Device Address Protection Filter |
| **`jpeg0`** | `jpeg,t8101`, `jpeg,s5l8920x` | `reg[0]` | `0x0265000000` | `0x00004000` (16 KiB) | HW JPEG unit 0 (`hw-type=e0008`) |
| **`dart-jpeg0`** | `dart,t8110` | `reg[0]` | `0x0265004000` | `0x00004000` (16 KiB) | `dart-id=17`, SID `0` |
| **`jpeg1`** | `jpeg,t8101`, `jpeg,s5l8920x` | `reg[0]` | `0x0265008000` | `0x00004000` (16 KiB) | HW JPEG unit 1 (`hw-type=e0008`) |
| **`dart-jpeg1`** | `dart,t8110` | `reg[0]` | `0x026500C000` | `0x00004000` (16 KiB) | `dart-id=18`, SID `0` |
| **`apr`** | `apr,c0` | `reg[0]` / `reg[1]` | `0x027D000000` / `0x027C000000` | `0x4000` / `0x4000` | Apple ProRes hardware accelerator |
| **`dart-apr`** | `dart,t8110` | `reg[0]` / `reg[1]` | `0x027D028000` / `0x027D024000` | `0x4000` / `0x4000` | `dart-id=21`, SID `0`, `real-time` |
| **`scaler0`** | `scaler,t8101`, `scaler,s5l8960x` | `reg[0..2]` | `0x0263000000` (`0x28000`), `0x0263210000`, `0x0263204000` | 160 / 16 / 16 KiB | Media Scaler & Rotator (`hw-ver=13`) |
| **`dart-scaler`** | `dart,t8110` | `reg[0]` | `0x0263200000` | `0x00004000` (16 KiB) | `dart-id=16`, SIDs `0` (`scaler`), `1` (`piodma`) |

### 2.2 Live `T8112` PMGR Power-Domain DAG (Parent-First Power-On Order)

Every media engine requires strict topological parent-first power-on (`PMGR_PS[3:0] = 0xF`, poll `PMGR_PS[7:4] == 0xF`) and child-first power-off:

| Engine | Power-Up Sequence (Parent → Child) | ADT Gate ID (`id2`) | Physical PMGR PS Reg | Reset Hook |
| :--- | :--- | :---: | :---: | :--- |
| **AVD + DART-AVD** | 1. `MMX` → 2. `AVD_SYS` | `0x05D` → `0x07C` (`124`) | `0x023B700368` → `0x023B700448` | `ARST(124)` (`AVD_SYS` bit 31) |
| **AVE2 + DART-AVE** | 1. `RMX1` → 2. `VENC_SYS` → 3. `VENC_DMA` → 4. `VENC_PIPE4` & `VENC_PIPE5` → 5. `VENC_ME0` & `VENC_ME1` | `0x05B` → `0x07B` → `0x0C0` → `0x0C1`/`0x0C2` → `0x0C3`/`0x0C4` | `0x023B700358` → `0x023B700440` → `0x023B708000` (`+0x08/+0x10/+0x18/+0x20`) | `VENC_SYS` / AVE Core soft reset |
| **AJP (`jpeg0/1`)** | 1. `CMX` → 2. `JPG` | `0x05C` → `0x072` | `0x023B700360` → `0x023B7003F8` | `AJP_REG_CTRL` bit 1 |
| **APR (ProRes)** | 1. `RMX0` → 2. `SCODEC` | `0x05A` → `0x089` (`137`) | `0x023B700350` → `0x023B7004B0` | `ARST(137)` |
| **MSR (`scaler0`)** | 1. `IMX` → 2. `MSR` → 3. `MSR_ASE_CORE` | `0x025` → `0x074` (`116`) → `0x077` | `0x023B7001A8` → `0x023B700408` → `0x023B700420` | `ARST(116)` |

### 2.3 AIC2 Interrupt Map & Critical GICv2m MSI Frame Collision Fix

In AsiWin's deterministic GICv3 SPI partition (`acpi/include/asi_acpi.h`), **SPIs `512..703` are exclusively reserved for the PCIe GICv2m MSI frame**, while **SPIs `704..767` are the remapped platform IRQ pool** (`704..717` currently assigned to `XHCI1/2`, `ANS0`, `COM0`, `AGX0=714`, `CAM0=715`, `GED0=716`, `VUART0=717`).

**CRITICAL FINDING FROM LIVE ADT:**
Both `T8112` `avd` (`667..674`) and `ave` (`685..692`) sit **squarely inside `[512..703]`**! Passing their raw AIC2 IRQs directly into ACPI DSDT would collide with PCIe Wi-Fi/BT/NVMe MSI vectors and trigger `verify_specs.py` Check 16 failure.

| Device | Live `T8112` AIC2 IRQs | Live `T6041` AIC3 IRQs | Collides w/ `[512..703]`? | **Wave 32 EL2 Remapped GICv3 SPI** |
| :--- | :--- | :--- | :---: | :---: |
| **`AVD0`** (`avd` + `dart-avd`) | `667..673` (`mbox0..3`, `flag0..1`, `piodma`), `674` (`dart-avd`) | `1442..1443`, `1449` | **YES** (and `>1019` on T6041) | **`ASI_GIC_PLAT_AVD0_SPI = 718`** |
| **`AVE0`** (`ave` + `dart-ave`) | `692, 686, 685, 688, 687`, `689` (`dart-ave`) | `1464, 1458, 1457, 1460, 1459, 1461` | **YES** (and `>1019` on T6041) | **`ASI_GIC_PLAT_AVE0_SPI = 719`** |
| **`AJP0`** (`jpeg0/1` + `dart-jpeg0/1`) | `725, 726, 728, 729` | `1538, 1539, 1543, 1544` | Inside `[704..767]` / `>1019` | **`ASI_GIC_PLAT_AJP0_SPI = 720`** |
| **`APR0`** (`apr` + `dart-apr`) | `906, 943, 905` | `1960, 1959` | No on T8112 / `>1019` on T6041 | **`ASI_GIC_PLAT_APR0_SPI = 721`** |

---

## 3. End-to-End Windows 11 ARM64 Media Stack Architecture

```mermaid
flowchart TD
    Apps["Windows 11 ARM64 Apps\n(Edge / Chromium, Movies & TV, VLC, OBS, Game Bar, WebRTC)"]
    MF["Windows Media Foundation Pipeline\n(MFTEnumEx: MFT_CATEGORY_VIDEO_DECODER / ENCODER)"]
    MFT["AppleMediaMft.dll (User-Mode COM IMFTransform)\napple_media_mft_core.c: Annex-B/AVCC, NV12/P010, Drain/Flush, SW AV1 Fallback"]
    ZeroCopy["Phase-3 Zero-Copy Path\nIMFDXGIDeviceManager / D3D12 Video / Vulkan Video\n(Shared NV12/P010 Surfaces via AppleAgxWddm + _CCA=1 UMA)"]
    IOCTL["Frozen IOCTL ABI (\\\\.\\AppleMedia)\nMAGIC=0x414D4544 ('AMED'), v1, Zero Userptrs, Opaque Handles"]
    KMD["AppleMedia.sys (KMDF 1.33, ACPI\\APM08112 / ACPI\\APPL000E)\napple_avd.c + apple_ave.c + apple_media_soc.c"]
    EL2["m1n1 EL2 Hypervisor (HV_WIN_FLAG_MEDIA)\nStage-2 MMIO Passthrough + AIC2->GICv3 SPI 718..721 Remap + AVE FW Reserve"]
    HW["Apple M2 T8112 Silicon\nAVD0 (0x0268000000) | AVE0 (0x0267100000) | AJP0/1 (0x0265000000) | DART-T8110 | PMGR"]

    Apps --> MF
    MF --> MFT
    MFT --> IOCTL
    MFT -. "Phase 3 Zero-Copy" .-> ZeroCopy
    ZeroCopy -.-> KMD
    IOCTL --> KMD
    KMD --> EL2
    EL2 --> HW
```

### 3.1 Layer 1: Kernel Driver (`AppleMedia.sys`) & Frozen IOCTL ABI

Located in `drivers/apple-media/`:
- **`include/apple_media_ioctl.h`**: Frozen versioned ABI (`MAGIC = 0x414D4544`, `VERSION = 1`), naturally 8-byte aligned structs verified with MSVC-safe `AMED_STATIC_ASSERT`, **zero raw user pointers**.
  - Opcodes: `QUERY_CAPS`, `CREATE_SESSION`, `DESTROY_SESSION`, `ALLOC_BUFFER`, `FREE_BUFFER`, `SUBMIT_DECODE`, `SUBMIT_ENCODE`, `WAIT_FENCE`, `GET_STATS`.
- **`core/apple_media_soc.{h,c}`**: Live-ADT-verified `T8112` + live-IODT `T6041` + reference `T8103` descriptors, honest capability flags, and bounded PMGR DAG sequencer.
- **`core/apple_avd.{h,c}`**:
  - Reusable `DART-T8110` / `DART-T8020` 16 KiB IOMMU mapper (exact DART2 PTE format: `bit 0 = VALID`, `bit 2 = NO_WRITE`, `bit 3 = NO_READ`, `PA[43:14]` in `bits [39:10]`, `SUBPAGE_END = 0xFFF << 40`; safe above 32 GiB and 1 TB up to 16 TB!).
  - Strict bounds-checked RBSP bitreader + H.264 (SPS/PPS/Slice), HEVC (Main/Main10 SPS + CTB), and VP9 (Profile 0 & Profile 2) parsers.
  - `cm3_h264` / `cm3_h265` / `cm3_vp9` sequential instruction stream builders.
  - 32-slot submission ring, monotonic 64-bit fences, IRQ handler, and 2000 ms watchdog self-healing recovery (with 5-reset storm guard matching `AppleAgx` TDR).
- **`core/apple_ave.{h,c}`**:
  - `AVE2` 7-domain PMGR DAG sequencer, pre-loaded `__TEXT;__DATA` segment verification, ASC/AKF RTKit-class mailbox handshake (`HELLO` + `EP_START`), strict `NV12`/`P010` 64-byte stride & overlap validator, integer-only (zero-FPU) `CQP`/`CBR`/`VBR` rate-control packer, 16-slot submission ring & watchdog recovery.
  - `AJP` dual-engine (`jpeg0`/`jpeg1`) round-robin hardware Baseline JPEG (`SOF0`) decoder control plane with strict header parser (`SOF2` progressive cleanly rejected for CPU fallback).
- **`win/apple_media_kmdf.c` & `win/AppleMedia.inf`**: DCH-compliant KMDF 1.33 scaffold (`PnpLockdown=1`, `DefaultDestDir=13`, `NTarm64.10.0...22000`, `.NT` DDInstall, `KmdfLibraryVersion=1.33`).

### 3.2 Layer 2: User-Mode Media Foundation Transforms (`AppleMediaMft.dll`)

`mft/apple_media_mft_core.{h,c}` implements the portable, zero-FPU `IMFTransform` engine ready to wrap in a thin ARM64 COM DLL registered under:
1. **`MFT_CATEGORY_VIDEO_DECODER`**:
   - Input subtypes: `MFVideoFormat_H264`, `MFVideoFormat_HEVC`, `MFVideoFormat_VP90` (plus optional `MFVideoFormat_AV1` routed transparently to CPU fallback on M1/M2).
   - Output subtypes: `MFVideoFormat_NV12` (8-bit 4:2:0) and `MFVideoFormat_P010` (10-bit 4:2:0 for HEVC Main10 / VP9 Profile 2 HDR).
   - Handles both Annex-B and MP4 AVCC/HVCC 4-byte length-prefixed framing, mid-stream dynamic resolution changes (`MF_E_TRANSFORM_STREAM_CHANGE`), `COMMAND_DRAIN`, `COMMAND_FLUSH` + discontinuity propagation, and `MFT_MESSAGE_SET_D3D_MANAGER`.
2. **`MFT_CATEGORY_VIDEO_ENCODER`**:
   - Input subtypes: `MFVideoFormat_NV12` (for H.264 & HEVC), `MFVideoFormat_P010` (for 10-bit HEVC; H.264+P010 strictly rejected).
   - Output subtypes: `MFVideoFormat_H264`, `MFVideoFormat_HEVC` with `ICodecAPI` rate-control (`CQP`/`CBR`/`VBR`, GOP, B-frames, low-latency mode for WebRTC/Game Bar/OBS).

### 3.3 Layer 3: Phase-3 Zero-Copy GPU Path (`AppleAgxWddm` / `Vulkan Video`)

Because Apple Silicon uses **cache-coherent Unified Memory (`_CCA = 1`)** shared across CPU, AGX GPU, DCP Display, and AVD/AVE:
1. `AppleMediaMft.dll` accepts `IMFDXGIDeviceManager` (`MFT_MESSAGE_SET_D3D_MANAGER`) and requests `NV12`/`P010` `ID3D11Texture2D` / `ID3D12Resource` surfaces allocated via `AppleAgxWddm` (64-byte row stride, 16 KiB backing pages).
2. `AppleMedia.sys` pins the same underlying physical pages (`APPLE_MEDIA_BUF_SHARED_GPU`) into `DART-AVD` (SID 0) or `DART-AVE` (SID 0) — **zero CPU memcpy, zero PCIe readback**.
3. `AppleAgxVkIcd` exposes `VK_KHR_video_decode_queue`, `VK_KHR_video_decode_h264`, and `VK_KHR_video_decode_h265` (and D3D12 `ID3D12VideoDecoder`) backed by the same `\\.\AppleMedia` session/fence primitives, feeding decoded `NV12`/`P010` surfaces straight into DWM / DirectComposition / DCP overlay planes!

---

## 4. Wave 32 EL2 (`m1n1`) & ACPI Integration Contract

When the coordinator integrates Phase-2 into `m1n1`, `acpi/`, `specs/hardware_contracts.json`, and `tools/wdk_build/AsiWinDrivers.sln`:

1. **`m1n1` (`src/hv/hv_win.h`, `hv_win_msi.h`, `hv_win_media.c`):**
   - Add opt-in feature flag `HV_WIN_FLAG_MEDIA` (default off until Gate M0 passes live!).
   - Define `HV_WIN_PLAT_AVD0_SPI = 718`, `HV_WIN_PLAT_AVE0_SPI = 719`, `HV_WIN_PLAT_AJP0_SPI = 720`, `HV_WIN_PLAT_APR0_SPI = 721` (matching `acpi/include/asi_acpi.h`).
   - Map Stage-2 MMIO passthrough ONLY for `avd` (`0x0268000000+0x1404000`), `dart-avd` (`0x0269010000+0x4000`), `ave` (`0x0267050000`, `0x0267100000`, `0x0267800000`), `dart-ave` (`0x0267030000`), `jpeg0/1` (`0x0265000000+0x10000`), and PMGR media PS pages (never expose unrelated PMU/SPM registers!).
   - Preserve AVE2's iBoot pre-loaded `__TEXT;__DATA` physical ranges in UEFI memory map as `EfiReservedMemoryType` and expose their boot-time PAs via ACPI `_DSM` or EL2 SMC/HVC query.
2. **ACPI (`acpi/src/profiles.c` & `acpi/include/asi_acpi.h`):**
   - Add `Device (MED0)` with `_HID = "APM08112"` (`_CID = "APPL000E"`), `_CCA = 1`, `_CRS` containing the exact MMIO windows above and remapped GICv3 SPIs `718, 719, 720`.
   - Zero overlap with existing 133 MMIO windows and zero IRQ collision with `[512..703]` GICv2m MSI frame.
3. **Build & SSOT (`AsiWinDrivers.sln` & `specs/hardware_contracts.json`):**
   - Add `AppleMedia.vcxproj` (`Release|ARM64`), register `AppleMedia` in `specs/hardware_contracts.json` (7 HIDs, DCH `PnpLockdown=1`, `KmdfLibraryVersion=1.33`, IOCTL ABI contract `MAGIC=0x414D4544`).

---

## 5. Step-by-Step Hardware Bring-Up Gates (M0 → M4)

| Gate | Objective | Exact Verification & Pass Criteria |
| :---: | :--- | :--- |
| **M0** | **Live EL2 Read-Only Hardware Probe (`m2_media_probe.py`)** | Power on `MMX -> AVD_SYS` via m1n1 proxy, read `dart-avd` `PARAMS1..4` (`16 KiB`, `16 SIDs`, `T8110`), read `avd` `ctrl` version & `jpeg0` ID registers with **zero SError / zero bus hang**; verify AVE2 `__TEXT;__DATA` pre-loaded DRAM signature. |
| **M1** | **AVD Single-Frame H.264 Decode (Bare-Metal / KMDF)** | Load clean-room `avd-fw` into CM3 `code @ 0x0269080000`, submit 1080p IDR `cm3_h264` instruction stream over `DART-AVD` SID 0/1/2, receive `SPI 718` (`flag0`), dump decoded `NV12` Y/UV planes and verify MD5/PSNR >= 40 dB against reference `ffmpeg` software decode! |
| **M2** | **Windows 11 MFT Video Playback (Edge / Movies & TV / VLC)** | Register `AppleMediaMft.dll` (`MFT_CATEGORY_VIDEO_DECODER`), play 4K60 H.264, HEVC 10-bit (`P010`), and VP9 YouTube/local streams on Windows 11 ARM64 with `<15%` CPU utilization, zero dropped frames, smooth seek (`COMMAND_FLUSH`) & resolution switches (`STREAM_CHANGE`), and clean CPU fallback on AV1! |
| **M3** | **AVE2 Hardware H.264 / HEVC Encode + AJP JPEG** | Boot `AVE2` pre-loaded firmware over RTKit mailbox, encode 1080p60 NV12 -> H.264 CBR/VBR and HEVC 10-bit via `MFT_CATEGORY_VIDEO_ENCODER` (OBS Studio / Windows Game Bar / WebRTC); verify decodable compliant Annex-B output + dual `jpeg0/1` throughput. |
| **M4** | **Phase-3 Zero-Copy WDDM / Vulkan Video** | Enable `IMFDXGIDeviceManager` + `AppleAgxWddm` shared `NV12`/`P010` surfaces (`_CCA=1`) and `VK_KHR_video_decode_h264`/`h265` in `AppleAgxVkIcd`; verify 0 CPU frame copies in 4K60 playback and <5 W total SoC media power. |
