#include "fat32.h"
#include "da.h"
#include "support/gcc8_c_support.h"

ULONG gd_StartLBA = 0;
ULONG gd_FileSize = 0;

static inline UWORD read_le16(const UBYTE *p) {
  return (UWORD)p[0] | ((UWORD)p[1] << 8);
}

static inline ULONG read_le32(const UBYTE *p) {
  return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) |
         ((ULONG)p[3] << 24);
}

static BOOL my_memcmp(const void *s1, const void *s2, ULONG n) {
  const UBYTE *p1 = s1;
  const UBYTE *p2 = s2;
  for (ULONG i = 0; i < n; i++) {
    if (p1[i] != p2[i])
      return FALSE;
  }
  return TRUE;
}

BOOL fat32_init(BPTR file) {
  KPrintF("fat32_init, entry: file=%lx\n", (ULONG)file);
  static UBYTE sector_buf[512];

  // Step 1: Read MBR (LBA 0)
  if (!da_read_sector(file, 0, sector_buf, 1)) {
    KPrintF("fat32_init, failed to read MBR\n");
    KPrintF("fat32_init, exit: FALSE\n");
    return FALSE;
  }

  // Verify partition 1 type at offset 446 + 4 (0x1BE + 4 = 0x1C2)
  UBYTE part_type = sector_buf[0x1BE + 4];
  if (part_type != 0x0C) {
    KPrintF("fat32_init, incorrect partition type %ld\n", (ULONG)part_type);
    KPrintF("fat32_init, exit: FALSE\n");
    return FALSE;
  }

  // Get Partition_Start (offset 446 + 8)
  ULONG Partition_Start = read_le32(&sector_buf[0x1BE + 8]);
  KPrintF("fat32_init, Partition_Start: %ld\n", Partition_Start);

  // Step 2: Read Volume ID (Boot Sector) at Partition_Start
  if (!da_read_sector(file, Partition_Start, sector_buf, 1)) {
    KPrintF("fat32_init, failed to read Volume ID\n");
    KPrintF("fat32_init, exit: FALSE\n");
    return FALSE;
  }

  // Verify signature 0xAA55 at offset 510
  if (read_le16(&sector_buf[510]) != 0xAA55) {
    KPrintF("fat32_init, incorrect signature\n");
    KPrintF("fat32_init, exit: FALSE\n");
    return FALSE;
  }

  UBYTE SectorsPerCluster = sector_buf[13];
  ULONG ReservedSectors = read_le16(&sector_buf[14]);
  UBYTE NumberOfFATs = sector_buf[16];
  ULONG SectorsPerFAT = read_le32(&sector_buf[36]);
  KPrintF("fat32_init, SectorsPerCluster: %ld, ReservedSectors: %ld, NumberOfFATs: %ld, SectorsPerFAT: %ld\n",
          (ULONG)SectorsPerCluster, ReservedSectors, (ULONG)NumberOfFATs, SectorsPerFAT);

  // Step 3: Calculate Root_LBA
  ULONG Root_LBA =
      Partition_Start + ReservedSectors + (NumberOfFATs * SectorsPerFAT);
  KPrintF("fat32_init, Root_LBA: %ld\n", Root_LBA);

  // Step 4: Scan directory entries in the root directory.
  // Read the first cluster of root directory
  KPrintF("fat32_init, scanning root dir for image\n");
  for (UBYTE sec = 0; sec < SectorsPerCluster; sec++) {
    if (!da_read_sector(file, Root_LBA + sec, sector_buf, 1)) {
      KPrintF("fat32_init, failed to read root directory cluster\n");
      KPrintF("fat32_init, exit: FALSE\n");
      return FALSE;
    }

    // Scan 512 bytes / 32 bytes = 16 entries per sector
    for (int entry = 0; entry < 16; entry++) {
      UBYTE *ent_ptr = &sector_buf[entry * 32];

      // Check if directory entry is free or end-of-directory
      if (ent_ptr[0] == 0xE5)
        continue; // Deleted entry
      if (ent_ptr[0] == 0x00)
        break; // No more entries

      // Check if entry matches "AMIGAHD IMG"
      if (my_memcmp(ent_ptr, "AMIGAHD IMG", 11)) {
        // Extract First_Cluster high/low bits
        UWORD clus_hi = read_le16(&ent_ptr[20]);
        UWORD clus_lo = read_le16(&ent_ptr[26]);
        ULONG First_Cluster = ((ULONG)clus_hi << 16) | clus_lo;

        gd_FileSize = read_le32(&ent_ptr[28]);
        KPrintF("fat32_init, found AMIGAHD.IMG: First_Cluster=%ld, FileSize=%ld\n", First_Cluster, gd_FileSize);

        // Step 5: Calculate starting LBA of the cluster
        gd_StartLBA = Partition_Start + ReservedSectors +
                      (NumberOfFATs * SectorsPerFAT) +
                      (First_Cluster - 2) * SectorsPerCluster;
        KPrintF("fat32_init, gd_StartLBA: %ld\n", gd_StartLBA);

        // Step 6: Verify that the file is contiguous in FAT32
        ULONG cluster_size_bytes = SectorsPerCluster * 512;
        ULONG expected_clusters =
            (gd_FileSize + cluster_size_bytes - 1) / cluster_size_bytes;

        KPrintF("fat32_init, checking contiguity for %ld clusters\n",
                expected_clusters);

        ULONG FAT_Start_LBA = Partition_Start + ReservedSectors;
        ULONG current_cluster = First_Cluster;
        ULONG cached_fat_sector = 0xFFFFFFFF;

        for (ULONG i = 1; i < expected_clusters; i++) {
          ULONG fat_offset_bytes = current_cluster * 4;
          ULONG fat_sector = fat_offset_bytes / 512;
          ULONG fat_sector_offset = fat_offset_bytes % 512;

          if (fat_sector != cached_fat_sector) {
            if (!da_read_sector(file, FAT_Start_LBA + fat_sector, sector_buf,
                                1)) {
              KPrintF("fat32_init, failed to read FAT sector %ld\n", fat_sector);
              KPrintF("fat32_init, exit: FALSE\n");
              return FALSE;
            }
            cached_fat_sector = fat_sector;
          }

          ULONG next_cluster =
              read_le32(&sector_buf[fat_sector_offset]) & 0x0FFFFFFF;
          if (next_cluster != current_cluster + 1) {
            KPrintF("fat32_init, File is fragmented! Cluster %ld -> %ld (expected %ld)\n",
                    current_cluster, next_cluster, current_cluster + 1);
            KPrintF("fat32_init, exit: FALSE\n");
            return FALSE;
          }
          current_cluster = next_cluster;
        }

        KPrintF("fat32_init, found AMIGAHD IMG and verified contiguous\n");
        KPrintF("fat32_init, exit: TRUE\n");
        return TRUE;
      }
    }
  }

  KPrintF("fat32_init, failed to find AMIGAHD IMG\n");
  KPrintF("fat32_init, exit: FALSE\n");
  return FALSE;
}
