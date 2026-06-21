#include "test_driver.h"
#include "support/gcc8_c_support.h"
#include "version.h"
#include <exec/io.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <exec/resident.h>
#include <libraries/dosextens.h>

#define MTOB(address) ((BPTR)((ULONG)(address) >> 2))

// Global state definitions
struct ExecBase *SysBase;
struct DosLibrary *DOSBase;

extern void (*__fini_array_start[])() __attribute__((weak));
extern void (*__fini_array_end[])() __attribute__((weak));
#include <dos/dosextens.h>

static int is_valid_ram(void *ptr) {
  unsigned long addr = (unsigned long)ptr;
  // Chip RAM: 0x00000400 to 0x200000
  if (addr >= 0x00000400 && addr < 0x200000)
    return 1;
  // Slow RAM: 0xC00000 to 0xD00000
  if (addr >= 0xC00000 && addr < 0xD00000)
    return 1;
  // Fast RAM: 0x200000 to 0xA00000
  if (addr >= 0x200000 && addr < 0xA00000)
    return 1;
  return 0;
}

int _argc;
char *_argv[16];
char _arg_copy[256];
extern void (*__preinit_array_start[])() __attribute__((weak));
extern void (*__preinit_array_end[])() __attribute__((weak));
extern void (*__init_array_start[])() __attribute__((weak));
extern void (*__init_array_end[])() __attribute__((weak));

// Helper functions for AmigaOS 1.3 compatibility
struct MsgPort *MyCreatePort(void) {
  UBYTE sigBit = AllocSignal(-1);
  if (sigBit == 255)
    return NULL;

  struct MsgPort *port =
      AllocMem(sizeof(struct MsgPort), MEMF_PUBLIC | MEMF_CLEAR);
  if (!port) {
    FreeSignal(sigBit);
    return NULL;
  }

  port->mp_Node.ln_Type = NT_MSGPORT;
  port->mp_Flags = PA_SIGNAL;
  port->mp_SigBit = sigBit;
  port->mp_SigTask = FindTask(NULL);

  // Initialize the list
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

struct IOStdReq *MyCreateStdIO(struct MsgPort *port) {
  struct IOStdReq *ioreq =
      AllocMem(sizeof(struct IOStdReq), MEMF_PUBLIC | MEMF_CLEAR);
  if (!ioreq)
    return NULL;

  ioreq->io_Message.mn_Node.ln_Type = NT_REPLYMSG;
  ioreq->io_Message.mn_ReplyPort = port;
  ioreq->io_Message.mn_Length = sizeof(struct IOStdReq);

  return ioreq;
}

void MyDeleteStdIO(struct IOStdReq *ioreq) {
  if (ioreq) {
    FreeMem(ioreq, sizeof(struct IOStdReq));
  }
}

void DumpCurrentDirectory(void) {
  BPTR lock = Lock((CONST_STRPTR) "", ACCESS_READ);
  if (!lock) {
    ConsolePrintF("Failed to lock current directory.\n");
    return;
  }

  struct FileInfoBlock *fib =
      AllocMem(sizeof(struct FileInfoBlock), MEMF_PUBLIC | MEMF_CLEAR);
  if (!fib) {
    UnLock(lock);
    return;
  }

  ConsolePrintF("Contents of current directory:\n");
  if (Examine(lock, fib)) {
    while (ExNext(lock, fib)) {
      ConsolePrintF("  %s size: %ld %s\n", fib->fib_FileName, fib->fib_Size,
                    (fib->fib_DirEntryType >= 0) ? "[DIR]" : "");
    }
  } else {
    ConsolePrintF("Examine failed.\n");
  }

  FreeMem(fib, sizeof(struct FileInfoBlock));
  UnLock(lock);
}

static BOOL driver_read_sector(struct IOStdReq *ioreq, ULONG lba, UBYTE *buf) {
  ioreq->io_Command = CMD_READ;
  ioreq->io_Data = (APTR)buf;
  ioreq->io_Length = 512;
  ioreq->io_Offset = lba * 512;
  ioreq->io_Flags = 0;

  DoIO((struct IORequest *)ioreq);

  return (ioreq->io_Error == 0);
}

static BOOL dump_amiga_root(struct IOStdReq *ioreq) {
  static ULONG sector_buf[128];
  static ULONG child_buf[128];

  ConsolePrintF("Checking for Amiga FFS/OFS filesystem...\n");

  // Read boot block (LBA 0) to determine OFS vs FFS filesystem type
  if (driver_read_sector(ioreq, 0, (UBYTE *)child_buf)) {
    UBYTE *disk_type = (UBYTE *)child_buf;
    if (disk_type[0] == 'D' && disk_type[1] == 'O' && disk_type[2] == 'S') {
      UBYTE flags = disk_type[3];
      const char *fs_type =
          (flags & 1) ? "FFS (Fast File System)" : "OFS (Old File System)";
      const char *intl = (flags & 2) ? ", International" : "";
      const char *dirc = (flags & 4) ? ", Directory Cache" : "";
      ConsolePrintF("Detected Filesystem: DOS\\%ld -> %s%s%s\n", (int)flags,
                    fs_type, intl, dirc);
    } else {
      ConsolePrintF("Boot block signature is not standard DOS (found: "
                    "%02x%02x%02x%02x)\n",
                    disk_type[0], disk_type[1], disk_type[2], disk_type[3]);
    }
  } else {
    ConsolePrintF("Failed to read Boot Block (LBA 0)\n");
  }

  ConsolePrintF("Searching for root block\n");
  ULONG highkey = 65536 - 1;
  ULONG reserved = 2;
  ULONG middle = (reserved + highkey) / 2;
  ConsolePrintF("Expecting rootblock at %ld\n", middle);

  // Search for root block around the middle of the partition.
  // For FFD0: 61,440 blocks. Root is at (2 + 61439) / 2 = 30720.
  // We check 30720, 30719, 32767, 32768 to handle any rounding/geometry
  // variations.
  ULONG root_lba = 0;
  for (ULONG i = (middle - 32); i < (middle + 32); i++) {
    ConsolePrintF(".");
    if (driver_read_sector(ioreq, i, (UBYTE *)sector_buf)) {
      // Check primary type = 2 (T_SHORT), secondary type = 1 (ST_ROOT), and
      // valid checksum.
      if (sector_buf[0] == 2 && sector_buf[127] == 1) {
        ULONG sum = 0;
        for (int j = 0; j < 128; j++) {
          sum += sector_buf[j];
        }
        if (sum == 0) {
          root_lba = i;
          break;
        }
      }
    }
  }
  ConsolePrintF("\n");
  if (root_lba == 0) {
    ConsolePrintF("Failed to find a valid Amiga root block.\n");
    return FALSE;
  }

  // Extract Volume/Disk Name from offset 432 (length byte) and 433 (characters)
  UBYTE *name_ptr = (UBYTE *)sector_buf + 432;
  int name_len = name_ptr[0];
  if (name_len > 30)
    name_len = 30;
  char name_str[32];
  for (int i = 0; i < name_len; i++) {
    name_str[i] = name_ptr[1 + i];
  }
  name_str[name_len] = '\0';

  ConsolePrintF("Found valid Amiga Root Block at LBA %ld, (expected: %ld)\n",
                (long)root_lba, (long)middle);
  ConsolePrintF("Volume Name: %s\n", name_str);
  ConsolePrintF("Scanning Root Directory...\n");

  // Hash table is from index 6 to 77 (72 slots)
  for (int slot = 6; slot <= 77; slot++) {
    ULONG child_block = sector_buf[slot];
    while (child_block != 0) {
      if (!driver_read_sector(ioreq, child_block, (UBYTE *)child_buf)) {
        ConsolePrintF("Failed to read child block %ld\n", (long)child_block);
        break;
      }

      // Verify checksum and primary type (must be 2 / T_SHORT)
      if (child_buf[0] != 2) {
        ConsolePrintF("Child block %ld has invalid primary type %ld\n",
                      (long)child_block, (long)child_buf[0]);
        break;
      }
      ULONG sum = 0;
      for (int j = 0; j < 128; j++) {
        sum += child_buf[j];
      }
      if (sum != 0) {
        ConsolePrintF("Child block %ld has invalid checksum\n",
                      (long)child_block);
        break;
      }

      // Extract entry Name from offset 432 (length byte) and 433 (characters)
      UBYTE *c_name_ptr = (UBYTE *)child_buf + 432;
      int c_name_len = c_name_ptr[0];
      if (c_name_len > 30)
        c_name_len = 30;
      char c_name_str[32];
      for (int i = 0; i < c_name_len; i++) {
        c_name_str[i] = c_name_ptr[1 + i];
      }
      c_name_str[c_name_len] = '\0';

      int c_sec_type = (int)child_buf[127];

      if (c_sec_type == 2) {
        ConsolePrintF("  %s  <DIR>  Block: %ld\n", c_name_str,
                      (long)child_block);
      } else if (c_sec_type == -3) {
        // file size is at offset 324 (index 81)
        ULONG file_size = child_buf[81];
        ConsolePrintF("  %s  Size: %ld bytes  Block: %ld\n", c_name_str,
                      (long)file_size, (long)child_block);
      } else {
        ConsolePrintF("  %s  <UNKNOWN:%ld>  Block: %ld\n", c_name_str,
                      (long)c_sec_type, (long)child_block);
      }

      // Go to the next entry in the hash chain (offset 496, index 124)
      child_block = child_buf[124];
    }
  }

  ConsolePrintF("End of Amiga root directory reached.\n");
  return TRUE;
}

void CleanUp() {
  if (DOSBase)
    CloseLibrary((struct Library *)DOSBase);
}

extern int _argc;
extern char *_argv[];

int main(int argc, char **argv) {
  argc = _argc;
  argv = _argv;

  KPrintF("Kprintf channel.\n");

  SysBase = *((struct ExecBase **)4UL);
  DOSBase = (struct DosLibrary *)OpenLibrary((CONST_STRPTR) "dos.library", 0);

  // eyecatcher
  ConsolePrintF(" Test Driver v" VERSION_STRING " :: " BUILD_DATE "\n");
  KPrintF(" Test Driver v" VERSION_STRING " :: " BUILD_DATE "\n");
  DumpCurrentDirectory();

  struct MsgPort *port = MyCreatePort();
  if (!port) {
    ConsolePrintF("Failed to create message port.\n");
    CleanUp();
    return 20;
  }

  struct IOStdReq *ioreq = MyCreateStdIO(port);
  if (!ioreq) {
    ConsolePrintF("Failed to create IORequest.\n");
    MyDeletePort(port);
    CleanUp();
    return 20;
  }

  ConsolePrintF("Attempting load via loadseg");
  // 1. MANUALLY LOAD THE SEGMENT FROM DISK (Just like the Mount command)
  BPTR seglist = LoadSeg((CONST_STRPTR) "DEVS:ffhd.device");
  if (!seglist) {
    ConsolePrintF("Catastrophic Error: Could not LoadSeg DEVS:ffhd.device\n");
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }
  ConsolePrintF("1. File successfully loaded into memory segment.\n");

  // 2. LOCATE THE RESIDENT ROMTAG STRUCTURE
  // Convert the BCPL pointer to a standard C pointer alignment
  ULONG *hunk = (ULONG *)(seglist << 2);
  ConsolePrintF("Hunk: 0x%08lx\n", (ULONG)hunk);

  // Print the first 8 longwords (32 bytes) of your actual running code segment
  for (int i = 0; i < 8; i++) {
    ConsolePrintF("Hunk Offset +%02ld: 0x%08lx\n", i * 4, hunk[i]);
  }

  // If your ROMTag is at the absolute apex of your code section, it sits right
  // here:
  struct Resident *res = (struct Resident *)(hunk + 1);

  // Safety Scan: If it's not the first structure, scan the memory hunk for the
  // magic 0x4AFC cookie
  if (res->rt_MatchWord != RTC_MATCHWORD) {
    ConsolePrintF("ROMTag not found at offset +4.\n");
    res = NULL;
    for (int i = 1; i < 1024; i++) { // Scan the first few kilobytes
      struct Resident *possible_tag = (struct Resident *)&hunk[i];
      if (possible_tag->rt_MatchWord == RTC_MATCHWORD) {
        res = possible_tag;
        ConsolePrintF("Found ROMTag at offset +%02ld: 0x%08lx\n", i * 4,
                      (ULONG)possible_tag);
        break;
      }
    }
  }
  if (!res) {
    ConsolePrintF(
        "Catastrophic Error: Could not locate ROMTag structure in memory.");
    UnLoadSeg(seglist); // Clean up the code
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }
  ConsolePrintF("2. Located Resident structure at address: %lx\n", (ULONG)res);
  ConsolePrintF("2. Found ROMTag: %s\n", (char *)res->rt_IdString);

  // 3. INITIALIZE THE RESIDENT DRIVER (The Ultimate Litmus Test)
  // This calls your driver's Init function using bare-metal CPU registers (D0,
  // A0, A6) and automatically anchors it into the system's global DeviceList on
  // success.
  ConsolePrintF("3. Triggering InitResident... (Watch for crash here!)\n");

  struct Library *devBase = InitResident(res, (ULONG)seglist);
  if (!devBase) {
    ConsolePrintF("Error: InitResident returned failure!\n");
    UnLoadSeg(seglist);
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }
  ConsolePrintF(
      "Successfully instantiated DeviceBase at memory location: 0x%08lx\n",
      devBase);

  ConsolePrintF("Opening ffhd.device...\n");
  BYTE error =
      OpenDevice((CONST_STRPTR) "ffhd.device", 0, (struct IORequest *)ioreq, 0);
  if (error == 0) {
    ConsolePrintF("Successfully opened ffhd.device!\n");

    ConsolePrintF("Dumping amiga fs information\n");
    // Initialize and run the Amiga FFS/OFS directory dump via the device driver
    dump_amiga_root(ioreq);

    CloseDevice((struct IORequest *)ioreq);
    ConsolePrintF("Closed ffhd.device.\n");
  } else {
    ConsolePrintF("Failed to open ffhd.device with error: %d\n", error);
  }

  MyDeleteStdIO(ioreq);
  MyDeletePort(port);

  KPrintF("Exiting test harness...");
  CleanUp();
  return 0;
}

__attribute__((used)) void _start_c(char *argstr, int arglen) {
  SysBase = *((struct ExecBase **)4UL);

  // initialize globals, ctors etc.
  unsigned long count;
  unsigned long i;

  count = __preinit_array_end - __preinit_array_start;
  for (i = 0; i < count; i++)
    __preinit_array_start[i]();

  count = __init_array_end - __init_array_start;
  for (i = 0; i < count; i++)
    __init_array_start[i]();

  // Simple CLI argument parsing
  _argc = 0;
  _argv[_argc++] = "test_driver.exe";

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

  // call dtors
  count = __fini_array_end - __fini_array_start;
  for (i = count; i > 0; i--)
    __fini_array_start[i - 1]();
}
