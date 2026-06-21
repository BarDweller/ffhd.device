#include "test_mount.h"
#include "da.h"
#include "support/gcc8_c_support.h"
#include "version.h"
#include <devices/trackdisk.h>
#include <exec/execbase.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <hardware/custom.h>
#include <hardware/intbits.h>

// Global state definitions
struct ExecBase *SysBase;
struct DosLibrary *DOSBase;

extern void (*__fini_array_start[])() __attribute__((weak));
extern void (*__fini_array_end[])() __attribute__((weak));
extern void (*__preinit_array_start[])() __attribute__((weak));
extern void (*__preinit_array_end[])() __attribute__((weak));
extern void (*__init_array_start[])() __attribute__((weak));
extern void (*__init_array_end[])() __attribute__((weak));

static int is_valid_ram(void *ptr) {
  unsigned long addr = (unsigned long)ptr;
  if (addr >= 0x00000400 && addr < 0x200000)
    return 1;
  if (addr >= 0xC00000 && addr < 0xD00000)
    return 1;
  if (addr >= 0x200000 && addr < 0xA00000)
    return 1;
  return 0;
}

int _argc;
char *_argv[16];
char _arg_copy[256];

void CleanUp() {
  if (DOSBase)
    CloseLibrary((struct Library *)DOSBase);
}

struct MsgPort *MyCreatePort(STRPTR name, LONG pri) {
  LONG sigBit = AllocSignal(-1);
  if (sigBit == -1)
    return NULL;

  struct MsgPort *port = (struct MsgPort *)AllocMem(sizeof(struct MsgPort),
                                                    MEMF_PUBLIC | MEMF_CLEAR);
  if (!port) {
    FreeSignal(sigBit);
    return NULL;
  }

  port->mp_Node.ln_Name = name;
  port->mp_Node.ln_Pri = pri;
  port->mp_Node.ln_Type = NT_MSGPORT;
  port->mp_Flags = PA_SIGNAL;
  port->mp_SigBit = sigBit;
  port->mp_SigTask = FindTask(NULL);

  port->mp_MsgList.lh_Head = (struct Node *)&port->mp_MsgList.lh_Tail;
  port->mp_MsgList.lh_Tail = NULL;
  port->mp_MsgList.lh_TailPred = (struct Node *)&port->mp_MsgList.lh_Head;

  return port;
}

void MyDeletePort(struct MsgPort *port) {
  if (port) {
    FreeSignal(port->mp_SigBit);
    FreeMem(port, sizeof(struct MsgPort));
  }
}

static inline UWORD read_le16(const UBYTE *p) {
  return (UWORD)p[0] | ((UWORD)p[1] << 8);
}

static inline ULONG read_le32(const UBYTE *p) {
  return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) |
         ((ULONG)p[3] << 24);
}

static BOOL dump_fat32_root(void) {
  static UBYTE sector_buf[512];

  ConsolePrintF("Initializing FAT32 filesystem...\n");

  // Read MBR (LBA 0)
  if (!da_read_sector(NULL, 0, sector_buf, 1)) {
    ConsolePrintF("Failed to read MBR.\n");
    return FALSE;
  }

  // Verify signature 0xAA55
  if (read_le16(&sector_buf[510]) != 0xAA55) {
    ConsolePrintF("test_mount: MBR signature is invalid: %lx\n",
                  (long)read_le16(&sector_buf[510]));
    return FALSE;
  }

  // Partition 1 entry starts at offset 0x1BE
  UBYTE part_type = sector_buf[0x1BE + 4];
  ULONG part_start_lba = read_le32(&sector_buf[0x1BE + 8]);
  ULONG part_sectors = read_le32(&sector_buf[0x1BE + 12]);

  ConsolePrintF(
      "test_mount: Partition 1 Type: %lx, Start LBA: %ld, Sectors: %ld\n",
      (long)part_type, (long)part_start_lba, (long)part_sectors);

  if (part_type != 0x0C && part_type != 0x0B) {
    ConsolePrintF(
        "test_mount: Warning: partition type 0x%lx is not typical FAT32\n",
        (long)part_type);
  }

  // Read Partition Boot Record (PBR)
  if (!da_read_sector(NULL, part_start_lba, sector_buf, 1)) {
    ConsolePrintF("test_mount: failed to read PBR at LBA %ld\n",
                  (long)part_start_lba);
    return FALSE;
  }

  if (read_le16(&sector_buf[510]) != 0xAA55) {
    ConsolePrintF("test_mount: PBR signature invalid: %lx\n",
                  (long)read_le16(&sector_buf[510]));
    return FALSE;
  }

  UBYTE sectors_per_cluster = sector_buf[13];
  ULONG reserved_sectors = read_le16(&sector_buf[14]);
  UBYTE number_of_fats = sector_buf[16];
  ULONG sectors_per_fat = read_le32(&sector_buf[36]);

  ConsolePrintF("test_mount: SectorsPerCluster: %ld, Reserved: %ld, FATs: %ld, "
                "SectorsPerFAT: %ld\n",
                (long)sectors_per_cluster, (long)reserved_sectors,
                (long)number_of_fats, (long)sectors_per_fat);

  ULONG root_lba =
      part_start_lba + reserved_sectors + (number_of_fats * sectors_per_fat);
  ConsolePrintF("Root Directory LBA: %ld. Scanning...\n", (long)root_lba);

  // Scan root directory
  for (UBYTE sec = 0; sec < sectors_per_cluster; sec++) {
    if (!da_read_sector(NULL, root_lba + sec, sector_buf, 1)) {
      ConsolePrintF("test_mount: failed to read root dir sector %ld\n",
                    (long)(root_lba + sec));
      return FALSE;
    }

    for (int entry = 0; entry < 16; entry++) {
      UBYTE *ent_ptr = &sector_buf[entry * 32];

      if (ent_ptr[0] == 0x00) {
        // End of directory
        ConsolePrintF("test_mount: End of root directory reached.\n");
        return TRUE;
      }

      if (ent_ptr[0] == 0xE5) {
        // Deleted entry
        continue;
      }

      // Check for Long File Name (LFN) entry: Attribute is 0x0F
      if (ent_ptr[11] == 0x0F) {
        continue;
      }

      // Extract file name
      char name_buf[13];
      int name_len = 0;
      for (int i = 0; i < 8; i++) {
        if (ent_ptr[i] != ' ') {
          name_buf[name_len++] = ent_ptr[i];
        }
      }
      if (ent_ptr[8] != ' ') {
        name_buf[name_len++] = '.';
        for (int i = 8; i < 11; i++) {
          if (ent_ptr[i] != ' ') {
            name_buf[name_len++] = ent_ptr[i];
          }
        }
      }
      name_buf[name_len] = '\0';

      UBYTE attr = ent_ptr[11];
      UWORD clus_hi = read_le16(&ent_ptr[20]);
      UWORD clus_lo = read_le16(&ent_ptr[26]);
      ULONG first_cluster = ((ULONG)clus_hi << 16) | clus_lo;
      ULONG size = read_le32(&ent_ptr[28]);

      char *type_str = (attr & 0x10) ? "<DIR>" : "     ";

      ConsolePrintF("  %s  %s  Size: %ld bytes  Cluster: %ld\n", name_buf,
                    type_str, (long)size, (long)first_cluster);
    }
  }

  return TRUE;
}

static int my_strncmp(const char *s1, const char *s2, int n) {
  while (n > 0 && *s1 && (*s1 == *s2)) {
    s1++;
    s2++;
    n--;
  }
  if (n == 0)
    return 0;
  return *(unsigned char *)s1 - *(unsigned char *)s2;
}

int main(int argc, char **argv) {
  argc = _argc;
  argv = _argv;

  KPrintF("test_mount: Entering main()\n");

  SysBase = *((struct ExecBase **)4UL);
  DOSBase = (struct DosLibrary *)OpenLibrary((CONST_STRPTR) "dos.library", 0);

  ConsolePrintF(" Test Harness v" VERSION_STRING " :: " BUILD_DATE "\n");
  KPrintF(" Test Harness v" VERSION_STRING " :: " BUILD_DATE "\n");

  if (argc < 2) {
    ConsolePrintF("Usage: test_mount <filename> [delay=<ms>]\n");
    return 1;
  }

  const char *filename_hw = NULL;
  for (int i = 1; i < argc; i++) {
    if (my_strncmp(argv[i], "delay=", 6) != 0) {
      filename_hw = argv[i];
    }
  }

  if (filename_hw) {
    ConsolePrintF("Target Image (arg): %s\n", filename_hw);
  }

  struct DeviceUnit unit;
  memset(&unit, 0, sizeof(struct DeviceUnit));

  ConsolePrintF("Opening direct access mode...\n");
  KPrintF("test_mount: Opening direct access mode...\n");

  if (!da_mode_init(&unit)) {
    ConsolePrintF("Failed to initialize direct access mode!\n");
    KPrintF("test_mount: Failed to initialize direct access mode!\n");
    CleanUp();
    return 20;
  }

  dump_fat32_root();

  ConsolePrintF("Closing direct access mode...\n");
  KPrintF("test_mount: Closing direct access mode...\n");
  da_mode_exit(&unit);

  KPrintF("test_mount: Exiting test harness...\n");
  CleanUp();
  return 0;
}

__attribute__((used)) void _start_c(char *argstr, int arglen) {
  SysBase = *((struct ExecBase **)4UL);

  unsigned long count;
  unsigned long i;

  count = __preinit_array_end - __preinit_array_start;
  for (i = 0; i < count; i++)
    __preinit_array_start[i]();

  count = __init_array_end - __init_array_start;
  for (i = 0; i < count; i++)
    __init_array_start[i]();

  _argc = 0;
  _argv[_argc++] = "test_mount.exe";

  struct Process *me = (struct Process *)FindTask(NULL);
  int is_cli = (me->pr_Task.tc_Node.ln_Type == NT_PROCESS && me->pr_CLI);

  if (is_cli && is_valid_ram(argstr) && arglen > 0 && arglen < 256 &&
      argstr[arglen - 1] == '\n') {
    for (int j = 0; j < arglen; j++)
      _arg_copy[j] = argstr[j];
    _arg_copy[arglen] = '\0';

    char *p = _arg_copy;
    while (*p && _argc < 16) {
      while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
        p++;
      if (!*p)
        break;
      _argv[_argc++] = p;
      while (*p && !(*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
        p++;
      if (*p)
        *p++ = '\0';
    }
  }

  main(_argc, _argv);

  count = __fini_array_end - __fini_array_start;
  for (i = count; i > 0; i--)
    __fini_array_start[i - 1]();
}
