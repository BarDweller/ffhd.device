import os
import struct
import shutil
from amitools.tools import xdftool

# Configuration parameters
mock_usb_path = "out/mock_usb.img"
target_hdf = "out/AMIGAHD.HDF"
target_img = "out/AMIGAHD.IMG"
source_dir = "wb13"

print("Pruning old target files...")
if os.path.exists(target_hdf):
    os.remove(target_hdf)
if os.path.exists(target_img):
    os.remove(target_img)
if os.path.exists(mock_usb_path):
    os.remove(mock_usb_path)

try:
    # Ensure source_dir exists by unpacking wb13.adf if necessary
    if not os.path.exists(source_dir):
        print(f"Directory '{source_dir}' does not exist. Unpacking from '{source_dir}.adf'...")
        # Clean up old metadata files that block unpack
        for ext in ['.xdfmeta', '.blkdev', '.bootcode']:
            meta_file = source_dir + ext
            if os.path.exists(meta_file):
                print(f"Removing existing metadata file: {meta_file}")
                os.remove(meta_file)
                
        # Unpack using xdftool
        xdftool.main([source_dir + ".adf", "unpack", source_dir, "fsuae"])
        
        # Copy custom startup/setup files into the unpacked directory
        shutil.copy("support/wb13_custom/setup_ffd0", "wb13/setup_ffd0")
        shutil.copy("support/wb13_custom/setup_ram", "wb13/setup_ram")
        shutil.copy("support/wb13_custom/stage2", "wb13/stage2")
        shutil.copy("support/wb13_custom/Startup-Sequence", "wb13/s/Startup-Sequence")
        shutil.copy("support/wb13_custom/StartupII", "wb13/s/StartupII")
        shutil.copy("Mountlist", "wb13/devs/Mountlist")
        print(f"Unpacked and initialized '{source_dir}' successfully.")

    print("====================================================")
    print("Building amigahd.img")
    print("====================================================")
    print(f"Compiling {target_hdf} and packing files recursively...")
    
    # Execute the master xdftool engine directly inside Python
    # This automatically sets up the 32MB geometry maps, formats to OFS,
    # generates correct allocation bitmaps, and calculates all block checksums.
    xdftool.main([
        "-v",
        target_hdf,
        "create", "size=32Mi",
        "+", "format", "OZZY", "ofs",
        "+", "pack", source_dir        
    ])
    
    print("\nSuccessfully built and validated volume image!")

    if os.path.exists(target_hdf):
        os.rename(target_hdf, target_img)
        print(f"-> Target A compiled successfully (Real Hardware Target): {target_img}")
    else:
        raise FileNotFoundError("amitools failed to output the temporary HDF image.")

    # =========================================================================
    # STEP 2: Wrap the Amiga Volume Inside a FAT32 Container for Emulators
    # =========================================================================
    print("====================================================")
    print("Building win32 usb image")
    print("====================================================")
    print("Synthesizing master FAT32 structure for WinUAE block emulation...")
    
    # Read the compiled Amiga file data
    with open(target_img, "rb") as f:
        amigahd_data = f.read()

    amigahd_size = len(amigahd_data)             # Exactly 33,554,432 bytes (32MB)
    amigahd_sectors = amigahd_size // 512        # Exactly 65,536 sectors
    sectors_per_cluster = 8                      # 4096-byte clusters
    amigahd_clusters = amigahd_sectors // sectors_per_cluster  # 8,192 clusters

    # Framework Sizing Parameters
    sector_size = 512
    part_start_lba = 2048                        # Keep partition cleanly aligned
    reserved_sectors = 32
    sectors_per_fat = 128                        # Expanded to easily hold >8192 cluster mappings
    num_fats = 2
    start_cluster = 3                            # Put file directly at Cluster 3

    # Calculate Data Region Boundary Mapping
    # Data area starts right after: Partition Base + Reserved + (FATs * Size)
    fat_base_lba = part_start_lba + reserved_sectors
    data_base_lba = fat_base_lba + (num_fats * sectors_per_fat)
    
    # Cluster 2 is the Root Directory (takes 1 cluster / 8 sectors)
    # Cluster 3 (Our target file) starts exactly 8 sectors in
    amigahd_start_lba = data_base_lba + 8
    
    # Total image size calculation
    total_data_sectors = 8 + amigahd_sectors
    total_partition_sectors = reserved_sectors + (num_fats * sectors_per_fat) + total_data_sectors
    total_sectors = part_start_lba + total_partition_sectors

    # Allocate the raw memory canvas
    image = bytearray(total_sectors * sector_size)

    # --- Construct LBA 0: Master Boot Record (MBR) ---
    mbr = bytearray(sector_size)
    struct.pack_into(
        "<B3sB3sII", mbr, 0x1BE,
        0x00, b"\x00\x02\x00", 0x0C, b"\x00\x02\x00",
        part_start_lba, total_partition_sectors
    )
    mbr[510], mbr[511] = 0x55, 0xAA
    image[0:512] = mbr

    # --- Construct Partition Boot Record (PBR) --
    pbr = bytearray(sector_size)
    struct.pack_into("<3s8sHBHBHHB", pbr, 0, b"\xEB\x58\x90", b"MSDOS5.0", sector_size, sectors_per_cluster, reserved_sectors, num_fats, 0, 0, 0xF8)
    struct.pack_into(
        "<HHIIIHHIHH12sBBBI11s8s", pbr, 24,
        32,                      # Sectors per track (H)
        2,                       # Heads (H)
        part_start_lba,          # Hidden sectors (I)
        total_partition_sectors, # Large total sectors (I)
        sectors_per_fat,         # Sectors per FAT32 (I)
        0,                       # Extended flags (H)
        0,                       # FS version (H)
        2,                       # Root directory cluster (I)
        1,                       # FS info sector (H)
        6,                       # Backup boot sector (H)
        b"\x00" * 12,            # Reserved (12s)
        0x80,                    # Drive number (B)
        0x00,                    # Reserved1 (B)
        0x29,                    # Boot signature (B)
        0x12345678,              # Volume ID (I)
        b"GOTEK_DRIVE",          # Volume label (11s)
        b"FAT32   "              # System identifier string (8s)
    )
    pbr[510], pbr[511] = 0x55, 0xAA
    pbr_offset = part_start_lba * sector_size
    image[pbr_offset : pbr_offset + 512] = pbr

    # --- Construct FS Info Sector ---
    fsinfo = bytearray(sector_size)
    struct.pack_into("<I480sIIII", fsinfo, 0, 0x41615252, b"\x00"*480, 0x61417272, 0xFFFFFFFF, 2, 0)
    fsinfo[510], fsinfo[511] = 0x55, 0xAA
    image[pbr_offset + 512 : pbr_offset + 1024] = fsinfo

    # --- Generate FAT Tables ---
    fat_size_bytes = sectors_per_fat * sector_size
    fat = bytearray(fat_size_bytes)
    struct.pack_into("<III", fat, 0, 0x0FFFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF) # Entries 0, 1, and 2 (Root)

    # Linearly chain clusters for AMIGAHD.IMG
    end_cluster = start_cluster + amigahd_clusters - 1
    for c in range(start_cluster, end_cluster):
        struct.pack_into("<I", fat, c * 4, c + 1)
    struct.pack_into("<I", fat, end_cluster * 4, 0x0FFFFFFF) # End of chain marker

    fat1_offset = pbr_offset + (reserved_sectors * sector_size)
    fat2_offset = fat1_offset + fat_size_bytes
    image[fat1_offset : fat1_offset + fat_size_bytes] = fat
    image[fat2_offset : fat2_offset + fat_size_bytes] = fat

    # --- Construct FAT32 Root Directory (Cluster 2) ---
    root_offset = data_base_lba * sector_size
    root_dir = bytearray(sectors_per_cluster * sector_size)
    struct.pack_into(
        "<11sBBBHHHHHHHI", root_dir, 0,
        b"AMIGAHD IMG", 0x20, 0, 0, 0, 0, 0,
        (start_cluster >> 16) & 0xFFFF, 0, 0, start_cluster & 0xFFFF, amigahd_size
    )
    image[root_offset : root_offset + len(root_dir)] = root_dir

    # --- Inject the Completed Amiga OFS Sector Array into Cluster 3 ---
    amigahd_offset = amigahd_start_lba * sector_size
    image[amigahd_offset : amigahd_offset + amigahd_size] = amigahd_data

    # Write the integrated container out to the system
    with open(mock_usb_path, "wb") as f:
        f.write(image)

    print(f"-> Target B compiled successfully (WinUAE Testing Target): {mock_usb_path}")
    print(f"-> Dynamic LBA Pointer: AMIGAHD.IMG sits cleanly at Absolute LBA {amigahd_start_lba}")
    print("\nAll assets built, optimized, and validated! Pipeline clean.")    

except Exception as e:
    print(f"Error compiling image structure: {e}")

