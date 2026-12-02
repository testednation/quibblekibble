# QuibbleKibble (QuibbleKeeper) — `2026_v1.2`

**QuibbleKibble** (`2026_v1.2`) is an open-source UEFI bootloader and kernel loader for modern Microsoft Windows operating systems. Building upon Mark Harmstone's original Quibble project, QuibbleKibble extends support to **Windows 11 (22H2 / 23H2 / 24H2)** and **Windows Server 2025 (Insider Preview Build 29706.1000)**, adds open-source **UDF 1.02 (`udf.efi`)** and **ReFS 3.x / 3.14 (`refs.efi`)** UEFI filesystem drivers, resolves critical legacy ISA DMA emulation triple-faults in hypervisors like VMware Workstation, and boots Windows **unattended all the way to the graphical desktop** directly from flat optical media (ISO / UDF) and GPT ReFS disks.

---

## What's New in `2026_v1.2`

- **ReFS 3.x Hard-Link Support (`refs.efi`)**:
  - Added full resolution of ReFS 3.x hard-linked files (used extensively by `dism /Apply-Image` and WinSxS in `Winre.wim` / full Windows images, e.g. `ntoskrnl.exe`, `c_1252.nls`) in `refs/src/refs.cpp` (`find_hardlink_rec_node` / `load_hardlink_file_record`).
  - Resolves `k0 == 0x20030` directory entries with non-zero `sub_id_hi` by looking up `Table[0]` object `(0, sub_id_lo)` and locating the `0x80000040` attribute B+ tree record matching `(sub_id_hi, sub_id_lo)`.
  - Verified booting a `dism /Apply-Image`-applied Windows Server 2025 Build `29706.1000` `Winre.wim` (`PECMD` -> `ExplorerExtended`) unattended from ReFS 3.14 to the graphical desktop in VMware Workstation.
- **Updated Prebuilt Binaries (`bin/`)**:
  - Updated `bin/quibble.efi` (`2026_v1.2`) and `bin/refs.efi` (with ReFS 3.x hard-link support).

### Highlights from `2026_v1.1`

- **ReFS 3.x (3.4–3.14) Direct Boot Support (`refs.efi`)**:
  - New read-only UEFI filesystem driver (`refs/src/refs.cpp`) implementing `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` and `EFI_QUIBBLE_PROTOCOL` (`"refs"`).
  - Parses ReFS 3.x VBR, Superblock (`SUPB`), Checkpoint (`CHKP`, highest virtual clock), Container Table (`Table[7]`), Object Table (`Table[0]`, multi-level `MSB+` B+ trees), directory B+ trees (`0x10030` / `0x20030`), and both resident (`0x80000001`) and non-resident (`0x80000002`, compact 24-byte extent rows) `$DATA` streams.
  - Verified booting Windows Server 2025 Build `29706.1000` unattended from a `< 1 GB` GPT ReFS 3.14 VHDX/VMDK all the way to the `ExplorerExtended` graphical desktop in VMware Workstation.
- **Unified `mountmgr.sys` Boot Drive Letter Scoping (`cdrom` + `udf(`)**:
  - Scoped the Build `26100+` `mountmgr.sys` `DO_SYSTEM_BOOT_PARTITION` patch in `src/boot.cpp` to `cdrom` and `udf(` ARC paths so flat optical media ISOs (including WinRE `PECMD` -> `ExplorerExtended`) boot cleanly without affecting GPT disk (`multi(...)`) boots on ReFS or NTFS.
- **Prebuilt Bootloader & Drivers (`bin/`)**:
  - Includes prebuilt `bin/quibble.efi` (`2026_v1.1`), `bin/refs.efi`, and `bin/udf.efi`.

### Highlights from `2026_v1.0`
- **Full End-to-End Boot to Graphical Desktop (Windows Server 2025 Build 29706)**:
  - Boots unattended from `quibble.efi` on both a flat UDF 1.02 ISO and a GPT ReFS 3.14 disk through `KiSystemStartup`, Phase 1/2 initialization, `smss.exe`, `csrss.exe`, `wininit.exe`, `winlogon.exe`, and `winpeshl.exe` directly into the graphical desktop (`ExplorerExtended`) on VMware Workstation.
- **Boot Layer Mounting (`IoMountBootLayer`)**:
  - Populates `_BOOT_LAYER` with `LayerType = 6` (`BOOT_LAYER_RAMDISK`) for CD-ROM/UDF boot paths and `LayerType = 1` (`BOOT_LAYER_BLOCK_IO`) for disk boot paths, fixing `INACCESSIBLE_BOOT_DEVICE (0x7B, 0xC00000BB)`.
- **ARC CD-ROM Checksum (`IopCreateArcNamesCd`)**:
  - Computes `ARC_DISK_SIGNATURE.CheckSum` over 2048 bytes at offset `0x8000` (LBA 16) using two's-complement negation (`~sum + 1`) for optical media, fixing `INACCESSIBLE_BOOT_DEVICE (0x7B, 0xC0000034)` on `\ArcName\cdrom(0)`.
- **`mountmgr.sys` Boot Drive Letter Assignment Fix**:
  - Resolves an infinite deadlock in `nt!IopStoreBootDriveLetter` on Build `26100+` flat CD-ROM/UDF boots (where `cdrom.sys` registers `MOUNTDEV_MOUNTED_DEVICE_GUID` before `IopMarkBootPartition` sets `DO_SYSTEM_BOOT_PARTITION`) via a targeted 5-byte in-memory patch in `MountMgrMountedDeviceArrival`, scoped specifically to `cdrom` ARC paths so GPT disk boots (NTFS / ReFS) are unaffected.
- **Code Integrity & Insider Flight-Signing (`_LOADER_PARAMETER_CI_EXTENSION`)**:
  - Populates `Extension->CodeIntegrityData` (`+0xb58`, size `0x90`) with `CodeIntegrityOptions = 0x208` (`CI_OPTION_FLIGHTING_ENABLED | CI_OPTION_TESTSIGN`) and `Flags = 2` (`IsWinPE`), preventing `PROCESS1_INITIALIZATION_FAILED (0x6B, 0xC0000428)` on Insider Preview / flight-signed system DLLs.
- **Build `28000+` `win32k.sys` Preload & API-Set Binding**:
  - Preloads `win32k.sys` and binds `ext-win-ntos-win32k.dll` imports to `win32k.sys` so `nt!PsWin32kDataTableEntry` is initialized cleanly for session startup (`NtSetSystemInformation`).
- **64-Bit Kernel Memory & PE Loader Hardening**:
  - Improved loader block virtual-address translation, relocation handling, and `EFI_MEMORY_DESCRIPTOR` / `MemoryDescriptorTree` construction for modern Windows builds.

---

## Key Features

- **Modern Windows 11 & Windows Server 2025 Architecture**:
  - Implements the complete `LOADER_PARAMETER_BLOCK_WIN11` structure (`0x170` bytes) with `MemoryDescriptorTree`.
  - Implements the full `LOADER_PARAMETER_EXTENSION_WIN11_22H2` structure (`0xf20` bytes), replacing legacy Windows 10 structures.
  - Dynamically detects build versions and sets `MajorRelease` to `NTDDI_WIN11_GA` (`0x0A00000F`) for builds 26100+ and 29706+.
- **Pure UEFI Legacy Service & DMA Fix**:
  - Corrects the 32-byte displacement of `InternalBootFlags` in Windows 11+ extension blocks.
  - Correctly asserts `DbgNoLegacyServices = 1`, preventing Windows HAL from attempting 4-byte I/O to legacy ISA 8237 DMA controller ports (`0x00`-`0x0F`, `0x80`-`0x8F`) on UEFI systems.
  - Completely eliminates the fatal VMware Workstation vCPU shutdown / triple fault dialog:
    ```text
    A fault has occurred causing a virtual CPU to enter the shutdown state...
    DMA port 2: bad 4 byte access (5)
    Triple fault.
    ```
- **Runtime List Initializations**:
  - Automatically initializes and translates virtual memory pointers for modern kernel lists:
    - `FirmwareDescriptorListHead`
    - `BootApplicationPersistentData`
    - `AttachedHives`
    - `HalExtensionModuleList`
    - `BootLoggersList`
    - `PrmUpdateModuleList`
    - `PrmFirmwareModuleList`
    - `HotPatchList`
    - `ApiSetSchemaExtensions`
- **ReFS 3.x Filesystem EFI Driver (`refs.efi`)**:
  - Read-only ReFS 3.4–3.14 UEFI filesystem driver supporting GPT disk boots (`multi(0)disk(0)rdisk(0)partition(2)\Windows`) with Windows `ReFS.sys` / `ReFSv1.sys` set to `Start = 0` in `SYSTEM`.
- **UDF 1.02 Filesystem EFI Driver (`udf.efi`)**:
  - Standards-compliant ISO 13346 / ECMA-167 UDF 1.02 filesystem driver written for UEFI.
  - Enables direct optical media booting using ARC device paths formatted as:
    `udf(<partition_start><logical_block_size><lvd_serial><fsd_serial>)\Windows`
- **Registry & Boot-Start Storage Handling**:
  - Corrects missing `HardwareConfig\LastId = 1` in SYSTEM hives to ensure clean hardware profile initialization.
  - Ensures boot-start drivers for optical media mounting (`udfs.sys`, `cdrom.sys`, `cdfs.sys` with `Start = 0`) are properly registered and staged.
- **Cross-Hypervisor Verified**:
  - Verified on **VMware Workstation 17.x / 26.x** (AHCI SATA CD-ROM, GOP 2048x1536 graphics mode, transition to runtime).
  - Verified on **QEMU / KVM + OVMF** (loading 104+ boot drivers, paging activation, ACPI mapping, and handoff to `KiSystemStartup`).

---

## Architecture Overview

```
Firmware (UEFI 64-bit)
   │
   ▼
\EFI\BOOT\BOOTX64.EFI (QuibbleKibble Bootloader)
   ├── Loads EFI Drivers: \EFI\BOOT\drivers\refs.efi, udf.efi, ntfs.efi, btrfs.efi
   ├── Reads \EFI\BOOT\freeldr.ini
   ├── Resolves ARC SystemPath: multi(0)disk(0)rdisk(0)partition(2) or udf(...)
   ├── Loads NTOSKRNL.EXE, HAL.DLL, and API Set Schema
   ├── Loads & parses SYSTEM hive (HardwareConfig, Services)
   ├── Loads all boot-start drivers (Classpnp, StorAHCI, ReFS/ReFSv1, CDROM, UDFS, etc.)
   ├── Populates LOADER_PARAMETER_BLOCK_WIN11 & EXTENSION_WIN11_22H2
   ├── Applies Virtual Address Translation & Enables Paging
   │
   ▼
KiSystemStartup (NT Kernel Entry Point)
   │
   ▼
Windows Server 2025 / Windows 11 Runtime
```

### Windows Loader Extension Comparison

| Field / Feature | Windows 10 21H1 | Windows 11 22H2 / Server 2025 |
| :--- | :--- | :--- |
| **Extension Block Size** | `0xdf0` bytes | `0xf20` bytes |
| **Loader Block Size** | `0x160` bytes | `0x170` bytes |
| **`InternalBootFlags` Offset** | `0xa40` | `0xa60` (+32 bytes) |
| **`DbgNoLegacyServices`** | bit 2 of `InternalBootFlags` | bit 2 of `InternalBootFlags` |
| **`HalVirtualAddress` Offset** | `0xb70` | `0xb90` |
| **`MajorRelease`** | `NTDDI_WIN10_20H1` | `NTDDI_WIN11_GA` (`0x0A00000F`) |
| **New Modern Lists** | None | `BootLoggersList`, `PrmUpdateModuleList`, `PrmFirmwareModuleList`, `HotPatchList` |

---

## Repository Layout

```
quibblekibble/
├── src/                    # QuibbleKibble core bootloader source (C++)
│   ├── boot.cpp            # Loader parameter block, paging, handoff
│   ├── win.h               # NT kernel data structures & static assertions
│   ├── peload.cpp          # PE image loader & relocations
│   ├── apiset.cpp          # Windows API Set schema resolution
│   ├── print.cpp           # Graphical text & console rendering
│   └── hw.cpp              # ACPI, disk, and hardware probing
├── refs/                   # ReFS 3.x (3.4–3.14) filesystem driver source
│   ├── src/                # Driver entry point, B+ tree & extent reader
│   └── CMakeLists.txt      # Build configuration for refs.efi
├── udf/                    # UDF 1.02 filesystem driver source
│   ├── src/                # Driver entry point, file handles, volume descriptors
│   └── CMakeLists.txt      # Build configuration for udf.efi
├── btrfs/                  # Btrfs filesystem driver
├── ntfs/                   # NTFS filesystem driver
├── freetype/               # FreeType rasterizer
├── harfbuzz/               # HarfBuzz text shaper
├── tools/                  # Automation scripts for ISO and testing
│   ├── build_quibble.ps1   # Compiles quibble.efi using LLVM-MinGW & Ninja
│   ├── make-fatimg.js      # Creates FAT16 El Torito ESP boot images
│   ├── udf-arcname.js      # Computes ARC device paths for UDF discs
│   ├── test_long_boot.ps1  # Automated QEMU boot test with screendumps
│   └── run_vmware_test.ps1 # Automated VMware Workstation test harness
├── CMakeLists.txt          # Root CMake build configuration
└── README.md               # Project documentation
```

---

## Building QuibbleKibble

### Prerequisites

- **Toolchain**: LLVM-MinGW (`clang++`, `lld`) or MinGW-w64 with POSIX threads & UCRT.
- **Build System**: CMake (>= 3.20) and Ninja.
- **Node.js**: Required for disk image and ARC naming scripts.
- **Windows ADK (Optional)**: `oscdimg.exe` for premastering UDF bootable ISOs.

### Step 1: Compile the Bootloader

Run the automated build script:
```powershell
powershell -ExecutionPolicy Bypass -File .\tools\build_quibble.ps1
```
Or manually with CMake:
```bash
mkdir build && cd build
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=../clang-amd64.cmake -DCMAKE_BUILD_TYPE=Release ..
ninja quibble.efi
```

### Step 2: Compile the UDF & ReFS Drivers

```bash
# UDF 1.02 driver
cd udf
mkdir build && cd build
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=../../clang-amd64.cmake -DCMAKE_BUILD_TYPE=Release ..
ninja udf.efi

# ReFS 3.x (3.4-3.14) driver
cd ../../refs
mkdir build && cd build
cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=../../clang-amd64.cmake -DCMAKE_BUILD_TYPE=Release ..
ninja refs.efi
```

---

## Boot Configuration (`freeldr.ini`)

Place `freeldr.ini` inside `\EFI\BOOT\` alongside `BOOTX64.EFI` and drivers in `\EFI\BOOT\drivers\`:

```ini
[FREELOADER]
DefaultOS=Windows 29706
TimeOut=0

[Operating Systems]
Windows 29706="Boot Windows Server 29706 via Quibble"
Windows 29706 Debug="Boot Windows Server 29706 via Quibble (Debug)"

[Windows 29706]
SystemPath=udf(08000130000000020000000055444700)\Windows
Options=/NOEXECUTE=OPTIN /MININT /SOS DISABLE_INTEGRITY_CHECKS TESTSIGNING FLIGHTSIGNING

[Windows 29706 Debug]
SystemPath=udf(08000130000000020000000055444700)\Windows
Options=/NOEXECUTE=OPTIN /MININT /SOS DISABLE_INTEGRITY_CHECKS TESTSIGNING FLIGHTSIGNING /DEBUG /DEBUGPORT=COM1 /BAUDRATE=115200 /BREAK

[Windows 29706 ReFS]
SystemPath=multi(0)disk(0)rdisk(0)partition(2)\Windows
Options=/NOEXECUTE=OPTIN /MININT /SOS DISABLE_INTEGRITY_CHECKS TESTSIGNING FLIGHTSIGNING
```

For GPT ReFS boot partitions, place `refs.efi` at `\EFI\BOOT\drivers\refs.efi` on the FAT32 ESP (partition 1), and set `Start = 0` on `ControlSet001\Services\ReFS` and `ControlSet001\Services\ReFSv1` in the target `Windows\System32\config\SYSTEM` hive.

---

## Creating Bootable Optical Media (UDF ISO)

1. **Stage the ESP**:
   Place `quibble.efi` at `\EFI\BOOT\BOOTX64.EFI`, `udf.efi` at `\EFI\BOOT\drivers\udf.efi`, `freeldr.ini`, and `font.ttf`.
2. **Check `CatRoot` Filename Lengths (`oscdimg` UDF 1.02 Limit)**:
   `oscdimg` encodes UDF File Identifier Descriptors in 16-bit OSTA Unicode (`1 + 2 * len` bytes), overflowing the 1-byte `L_FI` field for any filename `>= 128` characters and causing `udfs.sys` to fail directory enumeration with `STATUS_CRC_ERROR (0xC000003F)`. Ensure no `.cat` file under `Windows\System32\CatRoot\{F750E6C3-38EE-11D1-85E5-00C04FC295EE}` exceeds 126 characters.
3. **Generate El Torito FAT Boot Image**:
   ```powershell
   node .\tools\make-fatimg.js udf-esp.img <esp_staged_dir> 16777216
   ```
4. **Master the UDF ISO**:
   ```powershell
   oscdimg -m -o -u2 -udfver102 -bootdata:2#p0,e,b"<windows_root_dir>\boot\etfsboot.com"#pEF,e,b"udf-esp.img" -lQuibbleKeeper "<windows_root_dir>" "QuibbleKeeper-Boot.iso"
   ```
5. **Compute ARC Path**:
   ```powershell
   node .\tools\udf-arcname.js "QuibbleKeeper-Boot.iso"
   ```
   Ensure the output matches the `SystemPath` in `freeldr.ini`.

---

## Testing in Virtual Machines

### VMware Workstation
In your `.vmx` configuration file:
```ini
firmware = "efi"
guestOS = "windows11-64"
numvcpus = "2"
memsize = "4096"
sata0.present = "TRUE"
sata0:0.present = "TRUE"
sata0:0.deviceType = "cdrom-image"
sata0:0.fileName = "QuibbleKeeper-Boot.iso"
ide1:0.present = "FALSE"
serial0.present = "TRUE"
serial0.fileType = "file"
serial0.fileName = "vmware-serial.log"
msg.autoAnswer = "TRUE"
```

### QEMU / OVMF
```powershell
qemu-system-x86_64.exe `
  -m 4096 -smp 2 -no-reboot `
  -drive if=pflash,format=raw,readonly=on,file=ovmf.fd `
  -device ich9-ahci,id=ahci `
  -drive file=QuibbleKeeper-Boot.iso,if=none,id=cdrom,format=raw `
  -device ide-cd,bus=ahci.0,drive=cdrom `
  -serial file:qemu-serial.log
```

---

## License

- QuibbleKibble core is licensed under the **GNU Lesser General Public License v3.0** (LGPLv3).
- UDF and helper components are licensed under the MIT / BSD licenses.
- FreeType and HarfBuzz are licensed under their respective open-source licenses.
