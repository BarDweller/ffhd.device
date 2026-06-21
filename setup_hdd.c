#include "support/gcc8_c_support.h"
#include <devices/trackdisk.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <exec/ports.h>
#include <exec/resident.h>
#include <exec/types.h>
#include <libraries/dos.h>
#include <libraries/dosextens.h>
#include <libraries/expansion.h>
#include <libraries/expansionbase.h>
#include <libraries/filehandler.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/expansion.h>

#define MTOB(address) ((BPTR)((ULONG)(address) >> 2))

struct ExecBase *SysBase;
struct DosLibrary *DOSBase;
struct ExpansionBase *ExpansionBase;

extern void (*__fini_array_start[])() __attribute__((weak));
extern void (*__fini_array_end[])() __attribute__((weak));
extern void (*__preinit_array_start[])() __attribute__((weak));
extern void (*__preinit_array_end[])() __attribute__((weak));
extern void (*__init_array_start[])() __attribute__((weak));
extern void (*__init_array_end[])() __attribute__((weak));

int _argc;
char *_argv[16];
char _arg_copy[256];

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

static int my_strcasecmp(const char *s1, const char *s2) {
  while (*s1 && *s2) {
    char c1 = *s1;
    char c2 = *s2;
    if (c1 >= 'a' && c1 <= 'z')
      c1 -= 32;
    if (c2 >= 'a' && c2 <= 'z')
      c2 -= 32;
    if (c1 != c2)
      return c1 - c2;
    s1++;
    s2++;
  }
  return (unsigned char)*s1 - (unsigned char)*s2;
}

static long my_atol(const char *str) {
  long res = 0;
  long sign = 1;
  while (*str == ' ' || *str == '\t') {
    str++;
  }
  if (*str == '-') {
    sign = -1;
    str++;
  } else if (*str == '+') {
    str++;
  }
  if (*str == '0' && (*(str + 1) == 'x' || *(str + 1) == 'X')) {
    str += 2;
    while (*str) {
      char c = *str;
      int val = 0;
      if (c >= '0' && c <= '9')
        val = c - '0';
      else if (c >= 'a' && c <= 'f')
        val = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F')
        val = c - 'A' + 10;
      else
        break;
      res = res * 16 + val;
      str++;
    }
    return res * sign;
  }
  while (*str >= '0' && *str <= '9') {
    res = res * 10 + (*str - '0');
    str++;
  }
  return res * sign;
}

static char *my_strcpy(char *dest, const char *src) {
  char *temp = dest;
  while ((*dest++ = *src++))
    ;
  return temp;
}

static char *my_strcat(char *dest, const char *src) {
  char *temp = dest;
  while (*dest)
    dest++;
  while ((*dest++ = *src++))
    ;
  return temp;
}

static char *create_bcpl_str(const char *src) {
  int len = strlen(src);
  char *bstr = (char *)AllocMem(len + 2, MEMF_PUBLIC | MEMF_CLEAR);
  if (bstr) {
    bstr[0] = len;
    memcpy(&bstr[1], src, len);
    bstr[len + 1] = '\0';
  }
  return bstr;
}

struct PreloadedDevice {
  struct MsgPort *port;
  struct IOStdReq *ioreq;
  BPTR seglist;
  BOOL opened;
  BOOL resident_initialized;
};

static struct MsgPort *MyCreatePort(void) {
  LONG sigBit = AllocSignal(-1);
  if (sigBit == -1)
    return NULL;

  struct MsgPort *port = (struct MsgPort *)AllocMem(sizeof(struct MsgPort),
                                                    MEMF_PUBLIC | MEMF_CLEAR);
  if (!port) {
    FreeSignal(sigBit);
    return NULL;
  }

  port->mp_Node.ln_Type = NT_MSGPORT;
  port->mp_Flags = PA_SIGNAL;
  port->mp_SigBit = sigBit;
  port->mp_SigTask = FindTask(NULL);
  port->mp_MsgList.lh_Head = (struct Node *)&port->mp_MsgList.lh_Tail;
  port->mp_MsgList.lh_Tail = NULL;
  port->mp_MsgList.lh_TailPred = (struct Node *)&port->mp_MsgList.lh_Head;

  return port;
}

static void MyDeletePort(struct MsgPort *port) {
  if (port) {
    FreeSignal(port->mp_SigBit);
    FreeMem(port, sizeof(struct MsgPort));
  }
}

static struct IOStdReq *MyCreateStdIO(struct MsgPort *port) {
  struct IOStdReq *ioreq = (struct IOStdReq *)AllocMem(
      sizeof(struct IOStdReq), MEMF_PUBLIC | MEMF_CLEAR);
  if (!ioreq)
    return NULL;

  ioreq->io_Message.mn_Node.ln_Type = NT_REPLYMSG;
  ioreq->io_Message.mn_ReplyPort = port;
  ioreq->io_Message.mn_Length = sizeof(struct IOStdReq);
  return ioreq;
}

static struct IOStdReq *MyCreateTDIO(struct MsgPort *port) {
  struct IOExtTD *ioreq = (struct IOExtTD *)AllocMem(sizeof(struct IOExtTD),
                                                     MEMF_PUBLIC | MEMF_CLEAR);
  if (!ioreq)
    return NULL;

  ioreq->iotd_Req.io_Message.mn_Node.ln_Type = NT_REPLYMSG;
  ioreq->iotd_Req.io_Message.mn_ReplyPort = port;
  ioreq->iotd_Req.io_Message.mn_Length = sizeof(struct IOExtTD);
  return (struct IOStdReq *)ioreq;
}

static void MyDeleteStdIO(struct IOStdReq *ioreq) {
  if (ioreq) {
    FreeMem(ioreq, sizeof(struct IOStdReq));
  }
}

static struct Resident *find_resident_in_seglist(BPTR seglist) {
  if (!seglist)
    return NULL;

  ULONG *hunk = (ULONG *)(seglist << 2);
  struct Resident *res = (struct Resident *)(hunk + 1);
  if (res->rt_MatchWord == RTC_MATCHWORD) {
    return res;
  }

  for (int index = 1; index < 1024; index++) {
    struct Resident *possible_tag = (struct Resident *)&hunk[index];
    if (possible_tag->rt_MatchWord == RTC_MATCHWORD) {
      return possible_tag;
    }
  }

  return NULL;
}

static void release_preloaded_device(struct PreloadedDevice *ctx) {
  if (!ctx)
    return;

  if (ctx->opened) {
    KPrintF("setup_hdd: Closing preloaded exec device handle\n");
    CloseDevice((struct IORequest *)ctx->ioreq);
    ctx->opened = FALSE;
  }

  if (ctx->ioreq) {
    MyDeleteStdIO(ctx->ioreq);
    ctx->ioreq = NULL;
  }

  if (ctx->port) {
    MyDeletePort(ctx->port);
    ctx->port = NULL;
  }
}

static BOOL preload_exec_device(const char *device_name, ULONG unit,
                                struct PreloadedDevice *ctx) {
  char device_path[64];
  BYTE error;

  ctx->port = MyCreatePort();
  if (!ctx->port) {
    KPrintF("setup_hdd: preload_exec_device failed to create MsgPort\n");
    return FALSE;
  }

  ctx->ioreq = MyCreateStdIO(ctx->port);
  if (!ctx->ioreq) {
    KPrintF("setup_hdd: preload_exec_device failed to create IOStdReq\n");
    release_preloaded_device(ctx);
    return FALSE;
  }

  KPrintF("setup_hdd: Preloading exec device '%s' unit %ld\n", device_name,
          unit);
  KPrintF("setup_hdd: Trying direct OpenDevice('%s') before LoadSeg...\n",
          device_name);
  error = OpenDevice((CONST_STRPTR)device_name, unit,
                     (struct IORequest *)ctx->ioreq, 0);
  if (error == 0) {
    ctx->opened = TRUE;
    KPrintF("setup_hdd: Direct OpenDevice('%s') succeeded\n", device_name);
    return TRUE;
  }

  KPrintF("setup_hdd: Direct OpenDevice('%s') returned error %ld\n",
          device_name, (LONG)error);
  my_strcpy(device_path, "DEVS:");
  my_strcat(device_path, device_name);

  KPrintF("setup_hdd: LoadSeg('%s')...\n", device_path);
  ctx->seglist = LoadSeg((CONST_STRPTR)device_path);
  if (!ctx->seglist) {
    LONG loadseg_err = IoErr();
    KPrintF("setup_hdd: LoadSeg('%s') failed, IoErr=%ld\n", device_path,
            loadseg_err);
    release_preloaded_device(ctx);
    return FALSE;
  }

  struct Resident *res = find_resident_in_seglist(ctx->seglist);
  if (!res) {
    KPrintF("setup_hdd: Could not locate ROMTag in %s\n", device_path);
    UnLoadSeg(ctx->seglist);
    ctx->seglist = 0;
    release_preloaded_device(ctx);
    return FALSE;
  }

  KPrintF("setup_hdd: InitResident(res=0x%lx, seglist=0x%lx)...\n", (ULONG)res,
          (ULONG)ctx->seglist);
  if (!InitResident(res, (ULONG)ctx->seglist)) {
    KPrintF("setup_hdd: InitResident failed for %s\n", device_path);
    UnLoadSeg(ctx->seglist);
    ctx->seglist = 0;
    release_preloaded_device(ctx);
    return FALSE;
  }

  ctx->resident_initialized = TRUE;
  KPrintF("setup_hdd: InitResident succeeded, retrying OpenDevice('%s')...\n",
          device_name);
  error = OpenDevice((CONST_STRPTR)device_name, unit,
                     (struct IORequest *)ctx->ioreq, 0);
  if (error != 0) {
    KPrintF(
        "setup_hdd: OpenDevice('%s') after InitResident returned error %ld\n",
        device_name, (LONG)error);
    release_preloaded_device(ctx);
    return FALSE;
  }

  ctx->opened = TRUE;
  KPrintF("setup_hdd: Preload OpenDevice('%s') succeeded\n", device_name);
  return TRUE;
}

static void set_assign(const char *assign_name, const char *target_path) {
  KPrintF("setup_hdd: set_assign('%s', '%s')\n", assign_name, target_path);
  BPTR new_lock = Lock((CONST_STRPTR)target_path, ACCESS_READ);
  if (!new_lock) {
    ConsolePrintF("setup_hdd: Failed to lock %s (assign %s skipped)\n",
                  target_path, assign_name);
    KPrintF("setup_hdd: Failed to lock %s (assign %s skipped)\n", target_path,
            assign_name);
    return;
  }

  struct RootNode *rn = (struct RootNode *)DOSBase->dl_Root;
  struct DosInfo *di = (struct DosInfo *)BADDR(rn->rn_Info);

  Forbid();
  struct DeviceList *dl = (struct DeviceList *)BADDR(di->di_DevInfo);
  struct DeviceList *found = NULL;

  while (dl) {
    if (dl->dl_Type == 1) { // DLT_DIRECTORY (assign)
      if (dl->dl_Name) {
        char *dl_name_str = (char *)BADDR(dl->dl_Name);
        int len = dl_name_str[0];
        if (len == (int)strlen(assign_name)) {
          int match = 1;
          for (int j = 0; j < len; j++) {
            char c1 = dl_name_str[1 + j];
            char c2 = assign_name[j];
            if (c1 >= 'a' && c1 <= 'z')
              c1 -= 32;
            if (c2 >= 'a' && c2 <= 'z')
              c2 -= 32;
            if (c1 != c2) {
              match = 0;
              break;
            }
          }
          if (match) {
            found = dl;
            break;
          }
        }
      }
    }
    dl = (struct DeviceList *)BADDR(dl->dl_Next);
  }

  if (found) {
    BPTR old_lock = found->dl_Lock;
    found->dl_Lock = new_lock;
    Permit();
    KPrintF("  Updated existing assign '%s' (old_lock=0x%lx, new_lock=0x%lx)\n",
            assign_name, (ULONG)old_lock, (ULONG)new_lock);
    if (old_lock) {
      UnLock(old_lock);
    }
  } else {
    struct DeviceList *new_dl = (struct DeviceList *)AllocMem(
        sizeof(struct DeviceList), MEMF_PUBLIC | MEMF_CLEAR);
    new_dl->dl_Type = 1; // DLT_DIRECTORY
    new_dl->dl_Lock = new_lock;

    ULONG name_len = strlen(assign_name);
    UBYTE *bname = (UBYTE *)AllocMem(name_len + 2, MEMF_PUBLIC | MEMF_CLEAR);
    bname[0] = name_len;
    memcpy(&bname[1], assign_name, name_len);
    new_dl->dl_Name = MTOB(bname);

    new_dl->dl_Next = di->di_DevInfo;
    di->di_DevInfo = MTOB(new_dl);
    Permit();
    KPrintF("  Created new assign '%s' -> '%s' (new_lock=0x%lx)\n", assign_name,
            target_path, (ULONG)new_lock);
  }
}

/* ---- DF0 boot volume removal ----
 *
 * When KS 1.3 boots from DF0, trackdisk creates a volume node
 * (dl_Type = 2 / DLT_VOLUME) in the DOS device list with the disk's
 * volume name. This volume node persists after we've switched to FFD0
 * because trackdisk never detects a disk change (the Gotek is in DA
 * mode at cyl 255, no CHNG line toggles). The result: the DF0 boot
 * disk's volume name appears as an icon on the Workbench screen and
 * is accessible as VOLUMENAME: even though we've "left" DF0.
 *
 * `assign volumename: remove` fixes this manually. We automate it by:
 *   1. capture_df0_volume() — called BEFORE Lock("FFD0:") mounts the
 *      driver (and thus before the proxy swaps DF0's dl_Task). At
 *      this point, DF0's device entry dl_Task still points to
 *      trackdisk's real handler port. We find volume nodes with the
 *      same dl_Task and save a pointer.
 *   2. remove_df0_volume() — called AFTER CurrentDir(FFD0:) releases
 *      the DF0 current directory lock. At this point no active locks
 *      reference the volume, so it's safe to unlink. We don't free
 *      the node — trackdisk allocated it and might write to it
 *      (harmlessly) later. The unlinked node just sits in memory
 *      until reboot.
 */

static struct DeviceList *saved_df0_volume = NULL;

/* Walk di_DevInfo to find DF0's device entry, get its dl_Task
   (trackdisk's handler port), then find volume nodes (dl_Type == 2)
   with matching dl_Task. Save the first match. */
static void capture_df0_volume(void) {
  if (!DOSBase)
    return;

  struct RootNode *rn = (struct RootNode *)DOSBase->dl_Root;
  struct DosInfo *di = (struct DosInfo *)BADDR(rn->rn_Info);

  Forbid();

  /* Step 1: find DF0's device entry to get trackdisk's handler port. */
  struct MsgPort *df0_task = NULL;
  struct DeviceList *curr = (struct DeviceList *)BADDR(di->di_DevInfo);
  while (curr) {
    if (curr->dl_Type == 0 && curr->dl_Name) {
      char *name_str = (char *)BADDR(curr->dl_Name);
      if (name_str[0] == 3 && (name_str[1] == 'D' || name_str[1] == 'd') &&
          (name_str[2] == 'F' || name_str[2] == 'f') && name_str[3] == '0') {
        df0_task = curr->dl_Task;
        break;
      }
    }
    curr = (struct DeviceList *)BADDR(curr->dl_Next);
  }

  /* Step 2: find volume node(s) with matching dl_Task. */
  if (df0_task) {
    curr = (struct DeviceList *)BADDR(di->di_DevInfo);
    while (curr) {
      if (curr->dl_Type == 2 && curr->dl_Task == df0_task) {
        saved_df0_volume = curr;
        /* Log the volume name for debugging. */
        if (curr->dl_Name) {
          char *vol_name = (char *)BADDR(curr->dl_Name);
          int len = vol_name[0];
          char name_buf[32];
          if (len > 31)
            len = 31;
          memcpy(name_buf, vol_name + 1, len);
          name_buf[len] = '\0';
          KPrintF("capture_df0_volume: found DF0 volume '%s'\n", name_buf);
          ConsolePrintF("Captured DF0 volume: %s (will remove after switch)\n",
                        name_buf);
        }
        break;
      }
      curr = (struct DeviceList *)BADDR(curr->dl_Next);
    }
  }

  if (!saved_df0_volume) {
    KPrintF("capture_df0_volume: no DF0 volume found (already removed?)\n");
  }

  Permit();
}

/* Unlink the saved DF0 volume node from di_DevInfo. Called after
   CurrentDir has been switched to FFD0, so no active locks reference
   the volume. The node is unlinked but not freed — trackdisk owns
   the memory. */
static void remove_df0_volume(void) {
  if (!saved_df0_volume || !DOSBase)
    return;

  KPrintF("remove_df0_volume: unlinking DF0 volume node 0x%lx\n",
          (ULONG)saved_df0_volume);

  Forbid();
  struct RootNode *rn = (struct RootNode *)DOSBase->dl_Root;
  struct DosInfo *di = (struct DosInfo *)BADDR(rn->rn_Info);

  struct DeviceList *curr = (struct DeviceList *)BADDR(di->di_DevInfo);
  struct DeviceList *prev = NULL;
  while (curr) {
    if (curr == saved_df0_volume) {
      if (prev) {
        prev->dl_Next = curr->dl_Next;
      } else {
        di->di_DevInfo = curr->dl_Next;
      }
      KPrintF("remove_df0_volume: unlinked successfully\n");
      ConsolePrintF("Removed DF0 volume from device list\n");
      break;
    }
    prev = curr;
    curr = (struct DeviceList *)BADDR(curr->dl_Next);
  }
  Permit();

  /* Don't free saved_df0_volume — trackdisk allocated it and may
     still write to it (harmlessly, since it's unlinked). It'll be
     reclaimed on reboot. */
  saved_df0_volume = NULL;
}

int main(int argc, char **argv) {
  argc = _argc;
  argv = _argv;

  struct PreloadedDevice preloaded_device;
  preloaded_device.port = NULL;
  preloaded_device.ioreq = NULL;
  preloaded_device.seglist = 0;
  preloaded_device.opened = FALSE;
  preloaded_device.resident_initialized = FALSE;

  SysBase = *((struct ExecBase **)4UL);
  DOSBase = (struct DosLibrary *)OpenLibrary((CONST_STRPTR) "dos.library", 0);
  if (!DOSBase) {
    return 20;
  }

  ConsolePrintF("HDD Bootstrap 1.0 - 20-Jun-2026 - BarDweller\n");

  ExpansionBase = (struct ExpansionBase *)OpenLibrary(
      (CONST_STRPTR) "expansion.library", 0);
  if (!ExpansionBase) {
    ConsolePrintF("setup_hdd: Failed to open expansion.library!\n");
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }

  KPrintF("setup_hdd: main started. argc=%d\n", argc);
  for (int idx = 0; idx < argc; idx++) {
    KPrintF("  argv[%d] = '%s'\n", idx, argv[idx]);
  }

  // Parameter Defaults
  char *name = "FFD0";
  char *device = "ffhd.device";
  long unit = 0;
  /* Default: emulator mode. DF0 and DF1 both internal (swallowed),
     both lie "no disk", both suppress polling. = 0x3C
     See da.h DF_FLAG_* for bit definitions. */
  long flags = 0x0000003CL;
  long surfaces = 4;
  long blocks_per_track = 32;
  long reserved = 2;
  long pre_alloc = 0;
  long interleave = 0;
  long low_cyl = 0;
  long high_cyl = 511;
  long buffers = 20;
  long buf_mem_type = 2;
  long max_transfer = 0x7FFFFFFF;
  long mask = 0xFFFFFFFE;
  long boot_pri = -128;
  long dos_type = 0x444F5300;
  long stack_size = 4000;
  long priority = 5;
  long glob_vec = -1;
  char execute[128];
  long remove_df0 = 1;

  // Ensure name exists and won't overflow our target buffer
  if (name &&
      (strlen(name) + strlen(":s/startup-sequence") < sizeof(execute))) {
    my_strcpy(execute, name);
    my_strcat(execute, ":s/startup-sequence");
  } else {
    // Handle error: Name missing or path string layout is too long
    KPrintF("Error processing default execute parameter");
    return 10;
  }

  // KEY=VALUE parser
  for (int i = 1; i < argc; i++) {
    char *arg = argv[i];
    char *eq = arg;
    while (*eq && *eq != '=') {
      eq++;
    }
    if (*eq == '=') {
      *eq = '\0';
      char *key = arg;
      char *val = eq + 1;

      if (my_strcasecmp(key, "NAME") == 0) {
        name = val;
      } else if (my_strcasecmp(key, "DEVICE") == 0) {
        device = val;
      } else if (my_strcasecmp(key, "UNIT") == 0) {
        unit = my_atol(val);
      } else if (my_strcasecmp(key, "FLAGS") == 0) {
        flags = my_atol(val);
      } else if (my_strcasecmp(key, "SURFACES") == 0) {
        surfaces = my_atol(val);
      } else if (my_strcasecmp(key, "BLOCKSPERTRACK") == 0) {
        blocks_per_track = my_atol(val);
      } else if (my_strcasecmp(key, "RESERVED") == 0) {
        reserved = my_atol(val);
      } else if (my_strcasecmp(key, "PREALLOC") == 0) {
        pre_alloc = my_atol(val);
      } else if (my_strcasecmp(key, "INTERLEAVE") == 0) {
        interleave = my_atol(val);
      } else if (my_strcasecmp(key, "LOWCYL") == 0) {
        low_cyl = my_atol(val);
      } else if (my_strcasecmp(key, "HIGHCYL") == 0) {
        high_cyl = my_atol(val);
      } else if (my_strcasecmp(key, "BUFFERS") == 0) {
        buffers = my_atol(val);
      } else if (my_strcasecmp(key, "BUFMEMTYPE") == 0) {
        buf_mem_type = my_atol(val);
      } else if (my_strcasecmp(key, "MAXTRANSFER") == 0) {
        max_transfer = my_atol(val);
      } else if (my_strcasecmp(key, "MASK") == 0) {
        mask = my_atol(val);
      } else if (my_strcasecmp(key, "BOOTPRI") == 0) {
        boot_pri = my_atol(val);
      } else if (my_strcasecmp(key, "DOSTYPE") == 0) {
        dos_type = my_atol(val);
      } else if (my_strcasecmp(key, "STACKSIZE") == 0) {
        stack_size = my_atol(val);
      } else if (my_strcasecmp(key, "PRIORITY") == 0) {
        priority = my_atol(val);
      } else if (my_strcasecmp(key, "GLOBVEC") == 0) {
        glob_vec = my_atol(val);
      } else if (my_strcasecmp(key, "EXECUTE") == 0) {
        ConsolePrintF(" Execute='%s'\n", val);
        if (strlen(val) < sizeof(execute)) {
          my_strcpy(execute, val);
        } else {
          KPrintF("Error: execute string too long\n");
          return 10;
        }
      } else if (my_strcasecmp(key, "REMOVE_DF0") == 0) {
        ConsolePrintF(" RemoveDF0=%s\n", my_atol(val) ? "TRUE" : "FALSE");
        remove_df0 = my_atol(val);
      } else if (my_strcasecmp(key, "DF0_MODE") == 0) {
        /* DF0_MODE=INTERNAL (default): proxy swallows DF0 packets.
           DF0_MODE=FORWARD: proxy forwards DF0 to trackdisk. */
        if (my_strcasecmp(val, "forward") == 0) {
          flags |= 0x01; /* DF_FLAG_DF0_FORWARD */
        } else {
          flags &= ~0x01;
        }
        ConsolePrintF(" DF0_MODE=%s\n",
                      (flags & 0x01) ? "FORWARD" : "INTERNAL");
      } else if (my_strcasecmp(key, "DF1_MODE") == 0) {
        /* DF1_MODE=INTERNAL (default): proxy swallows DF1 packets.
           DF1_MODE=FORWARD: proxy forwards DF1 to trackdisk (real hw). */
        if (my_strcasecmp(val, "forward") == 0) {
          flags |= 0x02; /* DF_FLAG_DF1_FORWARD */
        } else {
          flags &= ~0x02;
        }
        ConsolePrintF(" DF1_MODE=%s\n",
                      (flags & 0x02) ? "FORWARD" : "INTERNAL");
      } else if (my_strcasecmp(key, "DF0_NODISK") == 0) {
        if (my_atol(val))
          flags |= 0x04;
        else
          flags &= ~0x04;
        ConsolePrintF(" DF0_NODISK=%ld\n", (long)((flags & 0x04) != 0));
      } else if (my_strcasecmp(key, "DF1_NODISK") == 0) {
        if (my_atol(val))
          flags |= 0x08;
        else
          flags &= ~0x08;
        ConsolePrintF(" DF1_NODISK=%ld\n", (long)((flags & 0x08) != 0));
      } else if (my_strcasecmp(key, "DF0_SUPPOL") == 0) {
        if (my_atol(val))
          flags |= 0x10;
        else
          flags &= ~0x10;
        ConsolePrintF(" DF0_SUPPOL=%ld\n", (long)((flags & 0x10) != 0));
      } else if (my_strcasecmp(key, "DF1_SUPPOL") == 0) {
        if (my_atol(val))
          flags |= 0x20;
        else
          flags &= ~0x20;
        ConsolePrintF(" DF1_SUPPOL=%ld\n", (long)((flags & 0x20) != 0));
      } else if (my_strcasecmp(key, "DEBUG") == 0) {
        if (my_atol(val))
          flags |= 0x80000000L;
        else
          flags &= ~0x80000000L;
        ConsolePrintF(" DEBUG_VERBOSE=%ld\n",
                      (long)((flags & 0x80000000L) != 0));
      } else if (my_strcasecmp(key, "FLAGS") == 0) {
        /* Raw flags override — sets any combination of bits directly.
           Useful for debugging or for configs not covered by the
           named args above. */
        flags = my_atol(val);
        ConsolePrintF(" FLAGS=0x%lx (raw override)\n", flags);
      }

      *eq = '='; // restore
    }
  }

  KPrintF("setup_hdd: parameters parsed:\n");
  KPrintF("  name='%s' device='%s' unit=%ld flags=0x%08lx\n", name, device,
          unit, flags);
  KPrintF("  DF0: MODE=%s NODISK=%ld SUPPOL=%ld\n",
          (flags & 0x01) ? "FORWARD" : "INTERNAL", (long)((flags & 0x04) != 0),
          (long)((flags & 0x10) != 0));
  KPrintF("  DF1: MODE=%s NODISK=%ld SUPPOL=%ld\n",
          (flags & 0x02) ? "FORWARD" : "INTERNAL", (long)((flags & 0x08) != 0),
          (long)((flags & 0x20) != 0));
  KPrintF("  DEBUG_VERBOSE=%ld\n", (long)((flags & 0x80000000L) != 0));
  KPrintF("  surfaces=%ld blocks_per_track=%ld reserved=%ld pre_alloc=%ld\n",
          surfaces, blocks_per_track, reserved, pre_alloc);
  KPrintF("  interleave=%ld low_cyl=%ld high_cyl=%ld buffers=%ld\n", interleave,
          low_cyl, high_cyl, buffers);
  KPrintF("  buf_mem_type=%ld max_transfer=0x%lx mask=0x%lx boot_pri=%ld\n",
          buf_mem_type, max_transfer, mask, boot_pri);
  KPrintF("  dos_type=0x%lx stack_size=%ld priority=%ld glob_vec=%ld\n",
          dos_type, stack_size, priority, glob_vec);
  KPrintF("  execute='%s' remove_df0=%ld\n", execute ? execute : "NULL",
          remove_df0);

  /* Capture the DF0 boot disk's volume node BEFORE mounting FFD0.
     Once FFD0 is mounted (via Lock below), the driver's da_mode_init
     runs and installs the proxy, which swaps DF0's dl_Task to the
     proxy port. The volume node's dl_Task still points to trackdisk's
     original port, so we can still find it later — but capturing now
     (while DF0's device entry still has trackdisk's real port) makes
     identification easier and more robust. */
  capture_df0_volume();

  ConsolePrintF("Preparing to load driver %s\n", device);

  if (ExpansionBase->LibNode.lib_Version < 37) {
    if (!preload_exec_device(device, unit, &preloaded_device)) {
      ConsolePrintF("setup_hdd: Failed to preload %s unit %ld\n", device, unit);
      KPrintF("setup_hdd: Failed to preload %s unit %ld\n", device, unit);
      release_preloaded_device(&preloaded_device);
      CloseLibrary((struct Library *)ExpansionBase);
      CloseLibrary((struct Library *)DOSBase);
      return 20;
    }
  }

  // Allocate parameter packet (4 longwords + DosEnvec size of 17)
  ULONG *packet =
      (ULONG *)AllocMem(21 * sizeof(ULONG), MEMF_PUBLIC | MEMF_CLEAR);
  if (!packet) {
    ConsolePrintF("setup_hdd: Out of memory for parameter packet!\n");
    KPrintF("setup_hdd: Out of memory for parameter packet!\n");
    release_preloaded_device(&preloaded_device);
    CloseLibrary((struct Library *)ExpansionBase);
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }

  packet[0] = (ULONG)name;
  packet[1] = (ULONG)device;
  packet[2] = unit;
  packet[3] = flags;

  // DosEnvec
  packet[4] = 16;               // de_TableSize
  packet[5] = 128;              // de_SizeBlock
  packet[6] = 0;                // de_SecOrg
  packet[7] = surfaces;         // de_Surfaces
  packet[8] = 1;                // de_SectorPerBlock
  packet[9] = blocks_per_track; // de_BlocksPerTrack
  packet[10] = reserved;        // de_Reserved
  packet[11] = pre_alloc;       // de_PreAlloc
  packet[12] = interleave;      // de_Interleave
  packet[13] = low_cyl;         // de_LowCyl
  packet[14] = high_cyl;        // de_HighCyl
  packet[15] = buffers;         // de_NumBuffers
  packet[16] = buf_mem_type;    // de_BufMemType
  packet[17] = max_transfer;    // de_MaxTransfer
  packet[18] = mask;            // de_Mask
  packet[19] = boot_pri;        // de_BootPri
  packet[20] = dos_type;        // de_DosType

  KPrintF("setup_hdd: allocated packet at 0x%lx\n", (ULONG)packet);
  KPrintF("  packet[0] (dos name C string) = 0x%lx -> '%s'\n", packet[0],
          (char *)packet[0]);
  KPrintF("  packet[1] (exec device C string) = 0x%lx -> '%s'\n", packet[1],
          (char *)packet[1]);

  ConsolePrintF("Creating Dos Node for %s\n", name);

  KPrintF("setup_hdd: Calling MakeDosNode...\n");
  struct DeviceNode *dn = (struct DeviceNode *)MakeDosNode(packet);
  KPrintF("setup_hdd: MakeDosNode returned 0x%lx\n", (ULONG)dn);
  if (!dn) {
    ConsolePrintF("setup_hdd: MakeDosNode failed!\n");
    KPrintF("setup_hdd: MakeDosNode failed!\n");
    FreeMem(packet, 21 * sizeof(ULONG));
    release_preloaded_device(&preloaded_device);
    CloseLibrary((struct Library *)ExpansionBase);
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }

  dn->dn_StackSize = stack_size;
  dn->dn_Priority = priority;
  dn->dn_GlobalVec = glob_vec;

  if (!dn->dn_Handler && !dn->dn_SegList) {
    struct RootNode *rn = (struct RootNode *)DOSBase->dl_Root;

    dn->dn_SegList = rn->rn_FileHandlerSegment;
    dn->dn_GlobalVec = 0;
    KPrintF("setup_hdd: Using ROM DOS file handler segment "
            "rn_FileHandlerSegment=0x%lx with dn_GlobalVec=0 for DOS\\0/OFS\n",
            (ULONG)dn->dn_SegList);
  }

  LONG add_dos_flags = ADNF_STARTPROC;
  if (ExpansionBase->LibNode.lib_Version < 37) {
    add_dos_flags = 0;
  }

  KPrintF("setup_hdd: dn_Name BPTR=0x%lx -> APTR=0x%lx, dn_Startup=0x%lx, "
          "dn_Task=0x%lx\n",
          (ULONG)dn->dn_Name, (ULONG)BADDR(dn->dn_Name), (ULONG)dn->dn_Startup,
          (ULONG)dn->dn_Task);
  KPrintF("setup_hdd: dn_Handler=0x%lx -> APTR=0x%lx, dn_SegList=0x%lx, "
          "dn_GlobalVec=0x%lx\n",
          (ULONG)dn->dn_Handler,
          dn->dn_Handler ? (ULONG)BADDR(dn->dn_Handler) : 0,
          (ULONG)dn->dn_SegList, (ULONG)dn->dn_GlobalVec);
  KPrintF("setup_hdd: expansion.library version=%ld, AddDosNode flags=0x%lx\n",
          ExpansionBase->LibNode.lib_Version, add_dos_flags);
  KPrintF("setup_hdd: Calling AddDosNode...\n");
  if (!AddDosNode(boot_pri, add_dos_flags, dn)) {
    ConsolePrintF("setup_hdd: AddDosNode failed!\n");
    KPrintF("setup_hdd: AddDosNode failed!\n");
    FreeMem(packet, 21 * sizeof(ULONG));
    release_preloaded_device(&preloaded_device);
    CloseLibrary((struct Library *)ExpansionBase);
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }
  KPrintF("setup_hdd: AddDosNode succeeded\n");

  // Force mount by locking the root device: "NAME:"
  char dev_colon[34];
  ULONG name_len = strlen(name);
  if (name_len > 30)
    name_len = 30;
  memcpy(dev_colon, name, name_len);
  dev_colon[name_len] = ':';
  dev_colon[name_len + 1] = '\0';

  if (ExpansionBase->LibNode.lib_Version < 37) {
    KPrintF("setup_hdd: KS1.3 path, skipping DeviceProc(%s); using Lock as "
            "the first filesystem reference instead\n",
            dev_colon);
  }

  ConsolePrintF("Mounting device %s\n", dev_colon);

  KPrintF("setup_hdd: Attempting to Lock %s to force mount...\n", dev_colon);
  BPTR root_lock = Lock((CONST_STRPTR)dev_colon, ACCESS_READ);
  LONG lock_err = IoErr();
  KPrintF("setup_hdd: Lock returned 0x%lx, IoErr=%ld\n", (ULONG)root_lock,
          lock_err);
  if (!root_lock) {
    ConsolePrintF("setup_hdd: Lock failed on %s\n", dev_colon);
    KPrintF("setup_hdd: Lock failed on %s\n", dev_colon);
    FreeMem(packet, 21 * sizeof(ULONG));
    release_preloaded_device(&preloaded_device);
    CloseLibrary((struct Library *)ExpansionBase);
    CloseLibrary((struct Library *)DOSBase);
    return 20;
  }

  KPrintF("setup_hdd: Configuring assigns for mounted drive");
  ConsolePrintF("Configuring system assigns\n", dev_colon);

  // Setup assignments
  char path_buf[64];

  // Assign SYS: -> FFD0:
  set_assign("SYS", dev_colon);

  // Assign C: -> FFD0:c
  my_strcpy(path_buf, dev_colon);
  my_strcat(path_buf, "c");
  set_assign("C", path_buf);

  // Assign L: -> FFD0:l
  my_strcpy(path_buf, dev_colon);
  my_strcat(path_buf, "l");
  set_assign("L", path_buf);

  // Assign FONTS: -> FFD0:fonts
  my_strcpy(path_buf, dev_colon);
  my_strcat(path_buf, "fonts");
  set_assign("FONTS", path_buf);

  // Assign S: -> FFD0:s
  my_strcpy(path_buf, dev_colon);
  my_strcat(path_buf, "s");
  set_assign("S", path_buf);

  // Assign DEVS: -> FFD0:devs
  my_strcpy(path_buf, dev_colon);
  my_strcat(path_buf, "devs");
  set_assign("DEVS", path_buf);

  // Assign LIBS: -> FFD0:libs
  my_strcpy(path_buf, dev_colon);
  my_strcat(path_buf, "libs");
  set_assign("LIBS", path_buf);

  // replace current shells file pointer with drive's startup-sequence
  // or what the user asked for via execute
  ConsolePrintF("Evaluating shell file handle rewrite...\n");
  // 1. Get our current Process pointer
  struct Process *my_pr = (struct Process *)FindTask(NULL);
  // Verify we are actually running inside an interactive or script Shell
  if (my_pr->pr_CLI) {
    struct CommandLineInterface *cli =
        (struct CommandLineInterface *)BADDR(my_pr->pr_CLI);

    // Detect if we are running from an active script file or raw interactive
    // CLI
    BOOL is_script = (cli->cli_CurrentInput != cli->cli_StandardInput);
    ConsolePrintF("We are running from %s\n",
                  is_script ? "a script" : "an interactive shell");

    KPrintF("setup_hdd: Opening continuation script on %s...\n", execute);
    BPTR new_fh = Open((CONST_STRPTR)execute, MODE_OLDFILE);

    if (new_fh) {
      if (is_script) {
        ConsolePrintF("Rewriting shell filehandle.\n");

        // rewrite the shell file pointer to the new script on the hdd.
        Forbid();
        cli->cli_CurrentInput = new_fh;
        Permit();

        KPrintF("setup_hdd: Shell input stream swapped to FFD0 "
                "(old DF0 handle orphaned, new_fh left for shell)\n");
      }
    } else {
      ConsolePrintF("ERROR: Could not open continuation script on %s!\n",
                    execute);
    }

    ConsolePrintF("Changing current dir to %s\n", dev_colon);
    // 2. SWAP THE CURRENT DIRECTORY
    // Lock the root of the new hard drive partition (ACCESS_READ is -2 in 1.3)
    BPTR new_dir_lock = Lock((CONST_STRPTR)dev_colon, ACCESS_READ);

    if (new_dir_lock) {
      // CurrentDir switches the process/shell to the new drive and hands us the
      // old DF0: lock
      BPTR old_dir_lock = CurrentDir(new_dir_lock);

      if (old_dir_lock) {
        // CRITICAL: Release the lock on DF0: so the file system can die
        // peacefully!
        UnLock(old_dir_lock);
        KPrintF("setup_hdd: Unlocked original DF0: current directory lock\n");
      }
      KPrintF("setup_hdd: Process and Shell current directory successfully "
              "moved to %s\n",
              dev_colon);
    } else {
      ConsolePrintF("ERROR: Cannot lock %s to switch current directory!\n",
                    dev_colon);
      KPrintF("setup_hdd: Critical failure locking %s\n", dev_colon);
    }

    /* Now that CurrentDir has moved to FFD0 and the old DF0 directory
       lock has been UnLock()'d, no active locks reference the DF0
       volume. Safe to unlink it from the device list so Workbench
       doesn't show it as a disk icon. */
    remove_df0_volume();
  }

  ConsolePrintF("Releasing Locks\n");

  // Release the root lock
  UnLock(root_lock);
  release_preloaded_device(&preloaded_device);

  ConsolePrintF("All done!!\n");
  CloseLibrary((struct Library *)ExpansionBase);
  CloseLibrary((struct Library *)DOSBase);
  KPrintF("setup_hdd: main returning 0\n");
  return 0;
}

__attribute__((used)) void _start_c(char *argstr, int arglen) {
  SysBase = *((struct ExecBase **)4UL);

  int i, count;
  count = __preinit_array_end - __preinit_array_start;
  for (i = 0; i < count; i++)
    __preinit_array_start[i]();

  count = __init_array_end - __init_array_start;
  for (i = 0; i < count; i++)
    __init_array_start[i]();

  _argc = 0;
  _argv[_argc++] = "setup_hdd.exe";

  struct Process *me = (struct Process *)FindTask(NULL);
  int is_cli = (me->pr_Task.tc_Node.ln_Type == NT_PROCESS && me->pr_CLI);

  KPrintF("setup_hdd: _start_c entered. arglen=%d, is_cli=%d\n", arglen,
          is_cli);

  if (is_cli && is_valid_ram(argstr) && arglen >= 0 && arglen < 256) {
    int copy_len = arglen;
    for (int j = 0; j < copy_len; j++)
      _arg_copy[j] = argstr[j];
    _arg_copy[copy_len] = '\0';

    while (copy_len > 0 &&
           (_arg_copy[copy_len - 1] == ' ' || _arg_copy[copy_len - 1] == '\t' ||
            _arg_copy[copy_len - 1] == '\n' ||
            _arg_copy[copy_len - 1] == '\r')) {
      _arg_copy[--copy_len] = '\0';
    }

    KPrintF("setup_hdd: raw CLI args '%s'\n", _arg_copy);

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
  } else {
    KPrintF("setup_hdd: not CLI or invalid argstr (is_cli=%d, is_valid_ram=%d, "
            "arglen=%d)\n",
            is_cli, is_valid_ram(argstr), arglen);
  }

  main(_argc, _argv);

  count = __fini_array_end - __fini_array_start;
  for (i = count; i > 0; i--)
    __fini_array_start[i - 1]();
}
