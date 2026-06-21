#include "da.h"
#include "support/gcc8_c_support.h"
#include <devices/trackdisk.h>
#include <exec/execbase.h>
#include <hardware/custom.h>
#include <hardware/intbits.h>
#include <libraries/dosextens.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <resources/disk.h>

#ifndef BADDR
#define BADDR(bptr) ((APTR)((ULONG)(bptr) << 2))
#endif
#ifndef MTOB
#define MTOB(address) ((BPTR)((ULONG)(address) >> 2))
#endif

#define CIAA_PRA ((volatile UBYTE *)0xBFE001)
#define CIAB_PRB ((volatile UBYTE *)0xBFD100)

struct amiga_cia {
  volatile UBYTE pra;
  UBYTE pad[255];
  volatile UBYTE prb;
};

static volatile struct amiga_cia *const ciaa = (struct amiga_cia *)0xBFE001;
static volatile struct amiga_cia *const ciab = (struct amiga_cia *)0xBFD000;

static struct DeviceUnit *da_unit = NULL;
#define track_buffer ((UWORD *)da_unit->track_buffer_rd)

static UBYTE ciabprb = 0xff;
#define CIABPRB_STEP 0x01
#define CIABPRB_DIR 0x02
#define CIABPRB_SIDE 0x04
#define CIABPRB_SEL0 0x08
#define CIABPRB_SEL1 0x10
#define CIABPRB_SEL2 0x20
#define CIABPRB_SEL3 0x40
#define CIABPRB_MTR 0x80

#define CIAAPRA_CHNG 0x04
#define CIAAPRA_TK0 0x10
#define CIAAPRA_RDY 0x20

static BOOL my_AllocUnit(struct Library *diskBase, ULONG unitNum) {
  BOOL result;
  asm volatile("move.l %%a6,-(%%sp)\n\t"
               "move.l %1,%%a6\n\t"
               "move.l %2,%%d0\n\t"
               "jsr %%a6@(-6)\n\t"
               "move.l (%%sp)+,%%a6\n\t"
               "move.l %%d0,%0"
               : "=g"(result)
               : "g"(diskBase), "g"(unitNum)
               : "d0", "d1", "a0", "a1", "memory", "cc");
  return result;
}

static void my_FreeUnit(struct Library *diskBase, ULONG unitNum) {
  asm volatile("move.l %%a6,-(%%sp)\n\t"
               "move.l %0,%%a6\n\t"
               "move.l %1,%%d0\n\t"
               "jsr %%a6@(-12)\n\t"
               "move.l (%%sp)+,%%a6"
               :
               : "g"(diskBase), "g"(unitNum)
               : "d0", "d1", "a0", "a1", "memory", "cc");
}

static struct DiscResourceUnit *my_GetUnit(struct Library *diskBase,
                                           struct DiscResourceUnit *dru) {
  struct DiscResourceUnit *result;
  asm volatile("move.l %%a6,-(%%sp)\n\t"
               "move.l %1,%%a6\n\t"
               "move.l %2,%%a1\n\t"
               "jsr %%a6@(-18)\n\t"
               "move.l (%%sp)+,%%a6\n\t"
               "move.l %%d0,%0"
               : "=g"(result)
               : "g"(diskBase), "g"(dru)
               : "d0", "d1", "a0", "a1", "memory", "cc");
  return result;
}

static void my_GiveUnit(struct Library *diskBase) {
  asm volatile("move.l %%a6,-(%%sp)\n\t"
               "move.l %0,%%a6\n\t"
               "jsr %%a6@(-24)\n\t"
               "move.l (%%sp)+,%%a6"
               :
               : "g"(diskBase)
               : "d0", "d1", "a0", "a1", "memory", "cc");
}

extern struct MsgPort *MyCreatePort(STRPTR name, LONG pri);
extern void MyDeletePort(struct MsgPort *port);

static struct DiscResourceUnit da_dru;
static struct MsgPort *da_dru_port = NULL;
static BOOL da_dru_allocated = FALSE;

static BOOL init_da_dru(void) {
  if (da_dru_port)
    return TRUE;
  da_dru_port = MyCreatePort(0, 0);
  if (!da_dru_port)
    return FALSE;

  memset(&da_dru, 0, sizeof(struct DiscResourceUnit));
  da_dru.dru_Message.mn_Node.ln_Type = NT_MESSAGE;
  da_dru.dru_Message.mn_Length = sizeof(struct DiscResourceUnit);
  da_dru.dru_Message.mn_ReplyPort = da_dru_port;
  return TRUE;
}

static void free_da_dru(void) {
  if (da_dru_port) {
    MyDeletePort(da_dru_port);
    da_dru_port = NULL;
  }
}

static void da_lock_hardware(struct DeviceUnit *unit) {
  if (!unit || !unit->disk_resource || !da_dru_port)
    return;
  KPrintF("da_lock_hardware: Calling GetUnit\n");
  while (my_GetUnit(unit->disk_resource, &da_dru) == NULL) {
    KPrintF("da_lock_hardware: GetUnit returned NULL (busy), waiting for "
            "reply...\n");
    WaitPort(da_dru_port);
    GetMsg(da_dru_port);
  }
  da_dru_allocated = TRUE;
  KPrintF("da_lock_hardware: GetUnit acquired\n");
}

static void da_unlock_hardware(struct DeviceUnit *unit) {
  if (!unit || !unit->disk_resource || !da_dru_allocated)
    return;
  my_GiveUnit(unit->disk_resource);
  da_dru_allocated = FALSE;
  KPrintF("da_unlock_hardware: GiveUnit released\n");
}

static int my_strcmp(const char *s1, const char *s2);

struct ProxyInfo {
  struct Task *task;
  struct MsgPort *proxy_port;
  struct MsgPort *orig_task_port;
  struct MsgPort *reply_port;
  struct DeviceList *dev_entry;
  char name[4];
  BOOL active;
};

#define SIGB_EXIT 15
#define PROXY_STACK_SIZE 2048

static struct ProxyInfo proxy_df0;
static struct ProxyInfo proxy_df1;

static struct Task *MyCreateTask(STRPTR name, LONG pri, void (*initPC)(),
                                 ULONG stackSize) {
  ULONG totalSize = sizeof(struct Task) + stackSize;
  struct Task *task =
      (struct Task *)AllocMem(totalSize, MEMF_PUBLIC | MEMF_CLEAR);
  if (!task)
    return NULL;

  task->tc_Node.ln_Name = name;
  task->tc_Node.ln_Pri = pri;
  task->tc_Node.ln_Type = NT_TASK;

  task->tc_SPLower = (APTR)((ULONG)task + sizeof(struct Task));
  task->tc_SPUpper = (APTR)((ULONG)task + totalSize);
  task->tc_SPReg = task->tc_SPUpper;

  AddTask(task, initPC, NULL);
  return task;
}

/* Policy for how the proxy should handle a given DOS packet action. */
enum ProxyPolicy {
  POLICY_FORWARD,           /* log + pass through unchanged */
  POLICY_SWALLOW_OK,        /* log + reply DOSTRUE/0, never call orig */
  POLICY_SWALLOW_FAIL,      /* log + reply DOSFALSE/ERROR_DEVICE_NOT_MOUNTED,
                               never call orig. Used for ACTION_INFO on
                               DF0 so Workbench sees "no disk" cleanly
                               instead of getting DOSTRUE with stale
                               InfoData that it might dereference. */
  POLICY_FORWARD_AND_PATCH, /* log + pass through + maybe modify result */
};

/* Extract drive number from proxy name.
   "DF0".."DF3" → 0..3, anything else → -1. */
static int drive_number(struct ProxyInfo *info) {
  if (info->name[0] == 'D' && info->name[1] == 'F' && info->name[2] >= '0' &&
      info->name[2] <= '3' && info->name[3] == '\0') {
    return info->name[2] - '0';
  }
  return -1;
}

/* Decide policy for a packet arriving at the proxy for `info->name`.
   Behavior is gated by MountList flags (saved in da_unit->init_flags
   by do_open, see da.h for bit definitions).

   Per-drive flags (DF0 and DF1 only):
     FORWARD = 1: forward packets to trackdisk (real hardware)
     FORWARD = 0: handle internally at proxy (swallow)
     NODISK  = 1: if internal, ACTION_INFO replies DOSFALSE/NO_DISK
     NODISK  = 0: if internal, ACTION_INFO writes "no disk" to InfoData,
                  replies DOSTRUE
     SUPPOL  = 1: suppress trackdisk polling (handled in da_mode_init)

   DF2/DF3: always forward to trackdisk (they're real floppy drives,
   not Gotek-controlled). No flags defined for them — if a proxy is
   ever set up for DF2/DF3, packets pass through unchanged.

   Unknown drive name: default to forward (safest — let trackdisk
   handle it rather than swallowing blindly). */
static enum ProxyPolicy decide_policy(struct ProxyInfo *info, LONG action) {
  int drive = drive_number(info);
  ULONG flags = da_unit ? da_unit->init_flags : 0;

  BOOL forward;
  BOOL nodisk = FALSE;

  switch (drive) {
  case 0:
    forward = (flags & DF_FLAG_DF0_FORWRD) != 0;
    nodisk = (flags & DF_FLAG_DF0_NODISK) != 0;
    break;
  case 1:
    forward = (flags & DF_FLAG_DF1_FORWRD) != 0;
    nodisk = (flags & DF_FLAG_DF1_NODISK) != 0;
    break;
  case 2:
  case 3:
    /* Real floppy drives — always forward to trackdisk. */
    forward = TRUE;
    nodisk = FALSE;
    break;
  default:
    /* Unknown drive — forward defensively. */
    forward = TRUE;
    nodisk = FALSE;
    break;
  }

  /* If forwarding to trackdisk, optionally patch ACTION_INFO result
     if trackdisk returns corrupt InfoData. */
  if (forward) {
    if (action == 25) {
      return POLICY_FORWARD_AND_PATCH;
    }
    return POLICY_FORWARD;
  }

  /* Internal handling (swallow). */
  if (action == 25) {
    /* ACTION_INFO: NODISK=1 → DOSFALSE/NO_DISK (don't touch buffer).
                     NODISK=0 → SWALLOW_OK (case 25 in switch writes
                                "no disk" to InfoData buffer, DOSTRUE). */
    return nodisk ? POLICY_SWALLOW_FAIL : POLICY_SWALLOW_OK;
  }

  /* Everything else: swallow with the big switch in proxy_task_loop
     that gives per-action appropriate responses (file access →
     NOT_MOUNTED, inhibit/flush → OK, etc.). */
  return POLICY_SWALLOW_OK;
}

static void proxy_task_loop(void) {
  struct Task *me = FindTask(NULL);
  struct ProxyInfo *info = (struct ProxyInfo *)me->tc_UserData;
  if (!info)
    return;

  struct MsgPort *proxy_port = info->proxy_port;
  struct MsgPort *orig_port = info->orig_task_port;
  struct MsgPort *reply_port = info->reply_port;

  proxy_port->mp_SigTask = me;
  reply_port->mp_SigTask = me;

  // Register signal bits in the proxy task's allocation mask to prevent
  // task-level collisions
  me->tc_SigAlloc |=
      (1L << proxy_port->mp_SigBit) | (1L << reply_port->mp_SigBit);

  while (1) {
    Wait(1L << proxy_port->mp_SigBit);
    struct Message *msg;
    while ((msg = GetMsg(proxy_port))) {
      struct DosPacket *pkt = NULL;
      if (msg->mn_Node.ln_Name && (((ULONG)msg->mn_Node.ln_Name & 1) == 0)) {
        struct DosPacket *potential_pkt =
            (struct DosPacket *)msg->mn_Node.ln_Name;
        if (potential_pkt->dp_Link == msg) {
          pkt = potential_pkt;
        }
      }

      if (!pkt) {
        KPrintF("[%s] Non-DOS Msg=0x%lx (Type=%ld, Name=0x%lx)\n",
                (ULONG)info->name, (ULONG)msg, (LONG)msg->mn_Node.ln_Type,
                (ULONG)msg->mn_Node.ln_Name);
        PutMsg(orig_port, msg);
        continue;
      }

      LONG action = pkt->dp_Type;
      LONG arg1 = pkt->dp_Arg1;
      LONG arg2 = pkt->dp_Arg2;
      LONG arg3 = pkt->dp_Arg3;

      if (action == 82) { // ACTION_READ
        KPrintF(
            "[%s] ACTION_READ: fh_arg=0x%lx, buf=0x%lx, len=%ld (Msg=0x%lx)\n",
            (ULONG)info->name, arg1, arg2, arg3, (ULONG)msg);
      } else if (action == 87) { // ACTION_WRITE
        KPrintF(
            "[%s] ACTION_WRITE: fh_arg=0x%lx, buf=0x%lx, len=%ld (Msg=0x%lx)\n",
            (ULONG)info->name, arg1, arg2, arg3, (ULONG)msg);
      } else if (action == 1008) { // ACTION_SEEK
        KPrintF("[%s] ACTION_SEEK: fh_arg=0x%lx, offset=%ld, mode=%ld "
                "(Msg=0x%lx)\n",
                (ULONG)info->name, arg1, arg2, arg3, (ULONG)msg);
      } else if (action == 20) { // ACTION_FLUSH
        KPrintF("[%s] ACTION_FLUSH (Msg=0x%lx)\n", (ULONG)info->name,
                (ULONG)msg);
      } else if (action == 31 || action == 505) { // ACTION_INHIBIT
        KPrintF("[%s] ACTION_INHIBIT: lock=%ld (Msg=0x%lx)\n",
                (ULONG)info->name, arg1, (ULONG)msg);
      } else {
        KPrintF("[%s] Action=%ld, Args=[0x%lx, 0x%lx, 0x%lx] (Msg=0x%lx)\n",
                (ULONG)info->name, action, arg1, arg2, arg3, (ULONG)msg);
      }

      /* Capture sender's reply ports BEFORE any policy action. */
      struct MsgPort *sender_reply_port = msg->mn_ReplyPort;
      struct MsgPort *packet_reply_port = pkt->dp_Port;

      enum ProxyPolicy policy = decide_policy(info, action);

      if (policy == POLICY_SWALLOW_OK || policy == POLICY_SWALLOW_FAIL) {
        /* Reply without forwarding to trackdisk. This prevents the
           OS from triggering trackdisk I/O, head seeks, or polling
           state changes on the Gotek-controlled drive. */
        if (policy == POLICY_SWALLOW_OK) {
          KPrintF("[%s] Swallowing Action=%ld\n", (ULONG)info->name, action);

          // Initialize safe default responses
          pkt->dp_Res1 = -1; /* DOS_TRUE */
          pkt->dp_Res2 = 0;

          switch (action) {
          /* ----------------------------------------------------------------
           * 1. THE PACIFIERS: Structure Queries (Workbench & Directory Probes)
           * ---------------------------------------------------------------- */
          case 25: // ACTION_INFO
          case 26: // ACTION_DISK_INFO
          {
            /* LANDMINE ALERT: AmigaDOS passes the InfoData pointer in
             * dp_Arg2 for Action 25, but in dp_Arg1 for Action 26.
             * We use BADDR to convert the BCPL pointer to a standard C address.
             */
            struct InfoData *id = (struct InfoData *)BADDR(
                (action == 25) ? pkt->dp_Arg2 : pkt->dp_Arg1);

            if (id) {
              /* Wipe the memory block clean so we aren't leaking random RAM
               * trash
               */
              memset(id, 0, sizeof(struct InfoData));

              /* FORCE EMPTY DRIVE STATE:
               * Setting id_DiskType to -1 (ID_NO_DISK_PRESENT) signals to the
               * OS that the drive mechanism is alive, but completely empty.
               * This breaks the infinite high-speed polling loop instantly.
               */

              KPrintF("replying with no disk present\n");
              id->id_DiskType = -1; /* ID_NO_DISK_PRESENT */
              id->id_BytesPerBlock = 512;
              id->id_DiskState = 0; /* ID_VALIDATED (Safe baseline state) */
              id->id_NumBlocks = 0;
              id->id_NumBlocksUsed = 0;
            }

            pkt->dp_Res1 = -1; /* DOS_TRUE */
            pkt->dp_Res2 = 0;
            break;
          }

          /* ----------------------------------------------------------------
           * 2. THE LOCKDOWNS: Management Commands
           * ---------------------------------------------------------------- */
          case 31: // ACTION_INHIBIT
          case 20: // ACTION_FLUSH
          case 33: // ACTION_DISK_CHANGE
            /* Unconditionally say "Yes, command completed successfully" to
             * requests trying to freeze, flush, or register state changes.
             */
            pkt->dp_Res1 = -1; /* DOS_TRUE */
            pkt->dp_Res2 = 0;
            break;

          /* ----------------------------------------------------------------
           * 3. THE REJECTERS: Actual File / Directory Access
           * ---------------------------------------------------------------- */
          case 22:   // ACTION_READ
          case 23:   // ACTION_WRITE
          case 1004: // ACTION_FINDINPUT  (Open Existing File)
          case 1005: // ACTION_FINDOUT    (Create New File)
          case 1006: // ACTION_FINDUPDATE (Open Read/Write File)
          case 80:   // ACTION_CREATE_DIR (Make Directory)
            /* If a sneaky script or background process actually tries to
             * interact with a file path on DF0/DF1, do NOT return success.
             * Return a clean DOS_FALSE with an explicit unmounted error.
             */
            KPrintF("replying with not mounted\n");
            pkt->dp_Res1 = 0;   /* DOS_FALSE */
            pkt->dp_Res2 = 218; /* ERROR_DEVICE_NOT_MOUNTED */
            break;

          /* ----------------------------------------------------------------
           * 4. THE FALLBACK
           * ---------------------------------------------------------------- */
          default:
            /* For any unhandled configuration, lock, or structural packet,
             * maintain your current defensive posture: say OK and move on.
             */
            pkt->dp_Res1 = -1; /* DOS_TRUE */
            pkt->dp_Res2 = 0;
            break;
          }
        } else {
          /* POLICY_SWALLOW_FAIL: tell caller the device has no disk.
             Used for ACTION_INFO so Workbench doesn't dereference
             stale InfoData pointers. */
          pkt->dp_Res1 = 0;  /* DOSFALSE */
          pkt->dp_Res2 = 28; /* ERROR_DEVICE_NOT_MOUNTED */
          KPrintF("[%s] Swallowing Action=%ld -> DOSFALSE/NO_DISK (not "
                  "forwarded)\n",
                  (ULONG)info->name, action);
        }
        if (packet_reply_port) {
          PutMsg(packet_reply_port, msg);
        } else {
          ReplyMsg(msg);
        }
        continue;
      }

      /* POLICY_FORWARD or POLICY_FORWARD_AND_PATCH: forward to real device.
       */
      msg->mn_ReplyPort = reply_port;
      pkt->dp_Port = reply_port;

      PutMsg(orig_port, msg);

      WaitPort(reply_port);
      GetMsg(reply_port);

      LONG res1 = pkt->dp_Res1;
      LONG res2 = pkt->dp_Res2;
      KPrintF("[%s] Reply for Action=%ld: Res1=%ld, Res2=%ld\n",
              (ULONG)info->name, action, res1, res2);

      /* ACTION_INFO (25) packet layout on KS 1.3:
           Empirically (per the user's WinUAE logs), trackdisk on KS 1.3
           places the InfoData buffer at BADDR(arg1), NOT at arg2 as the
           AROS docs claim. Arg2 appears to point at a trackdisk-internal
           context structure containing ioreq pointers — writing to it
           corrupts other allocations and crashes the system.
         Strategy: instead of writing to the InfoData buffer at all
         (which is fragile because we can't be 100% sure which arg
         holds it across KS versions), simply rewrite the reply to
         DOSFALSE / ERROR_DEVICE_NOT_MOUNTED. Callers that respect the
         Info() return value will treat the device as "no disk present"
         and never look at the InfoData buffer. This avoids all writes
         to memory we don't own. */
      if (policy == POLICY_FORWARD_AND_PATCH && action == 25 && res1 == -1) {
        /* Read the InfoData via BADDR(arg1) just for logging / the
           corruption heuristic. We do NOT write to it. */
        struct InfoData *id = arg1 ? (struct InfoData *)BADDR(arg1) : NULL;

        BOOL lie;
        if (my_strcmp(info->name, "DF0") == 0) {
          /* DF0 is always "no disk" — Gotek is in DA mode. */
          lie = TRUE;
        } else if (id) {
          /* DF1/others: only lie if trackdisk returned physically
             impossible values (stale/corrupt InfoData cache). */
          BOOL corrupt = (id->id_DiskState < 0 || id->id_DiskState > 4) ||
                         (id->id_BytesPerBlock != 512);
          lie = corrupt;
        } else {
          lie = FALSE;
        }

        if (id) {
          KPrintF("[%s] InfoData (Original): SoftErr=%ld, Unit=%ld, State=%ld, "
                  "Blocks=%ld, Used=%ld, BytesPerBlock=%ld, Type=0x%lx, "
                  "Vol=0x%lx, InUse=%ld -> lie=%ld\n",
                  (ULONG)info->name, id->id_NumSoftErrors, id->id_UnitNumber,
                  id->id_DiskState, id->id_NumBlocks, id->id_NumBlocksUsed,
                  id->id_BytesPerBlock, id->id_DiskType,
                  (ULONG)id->id_VolumeNode, id->id_InUse, (LONG)lie);
        }

        if (lie) {
          /* Rewrite the reply: DOSFALSE + ERROR_DEVICE_NOT_MOUNTED.
             The caller will see Info() fail and skip examining the
             InfoData buffer. We don't touch InfoData at all, so no
             risk of corrupting nearby allocations. */
          KPrintF("[%s] ACTION_INFO: replying DOSFALSE (no disk)\n",
                  (ULONG)info->name);
          pkt->dp_Res1 = 0;  /* DOSFALSE */
          pkt->dp_Res2 = 28; /* ERROR_DEVICE_NOT_MOUNTED */
        }
      }

      msg->mn_ReplyPort = sender_reply_port;
      pkt->dp_Port = packet_reply_port;

      KPrintF("[%s] Forwarding reply to Msg=0x%lx, Port=0x%lx\n",
              (ULONG)info->name, (ULONG)msg, (ULONG)packet_reply_port);
      if (packet_reply_port) {
        PutMsg(packet_reply_port, msg);
      } else {
        ReplyMsg(msg);
      }
      KPrintF("[%s] Forwarded reply successfully\n", (ULONG)info->name);
    }
  }
}

static struct DeviceList *find_dos_device(const char *name) {
  if (!DOSBase)
    return NULL;
  struct RootNode *rn = (struct RootNode *)DOSBase->dl_Root;
  struct DosInfo *di = (struct DosInfo *)BADDR(rn->rn_Info);
  BPTR curr_bptr = di->di_DevInfo;
  struct DeviceList *curr = (struct DeviceList *)BADDR(curr_bptr);
  while (curr) {
    char *name_str = NULL;
    int name_len = 0;
    if (curr->dl_Name) {
      name_str = (char *)BADDR(curr->dl_Name);
      name_len = name_str[0];
    }
    if (curr->dl_Type == 0 && name_str && name_len == 3 &&
        (name_str[1] == 'D' || name_str[1] == 'd') &&
        (name_str[2] == 'F' || name_str[2] == 'f') &&
        (name_str[3] == name[2])) {
      return curr;
    }
    curr_bptr = curr->dl_Next;
    curr = (struct DeviceList *)BADDR(curr_bptr);
  }
  return NULL;
}

static BOOL init_proxy_task(struct ProxyInfo *info, const char *drive_name,
                            struct DeviceList *dev_entry) {
  if (!dev_entry || !dev_entry->dl_Task)
    return FALSE;

  memset(info, 0, sizeof(struct ProxyInfo));

  info->proxy_port = MyCreatePort(0, 0);
  if (!info->proxy_port)
    return FALSE;

  info->reply_port = MyCreatePort(0, 0);
  if (!info->reply_port) {
    MyDeletePort(info->proxy_port);
    info->proxy_port = NULL;
    return FALSE;
  }

  info->orig_task_port = dev_entry->dl_Task;
  info->dev_entry = dev_entry;
  info->name[0] = drive_name[0];
  info->name[1] = drive_name[1];
  info->name[2] = drive_name[2];
  info->name[3] = '\0';

  LONG pri = 5;
  struct Task *orig_t = (struct Task *)info->orig_task_port->mp_SigTask;
  if (orig_t) {
    pri = orig_t->tc_Node.ln_Pri;
  }

  char task_name[16];
  task_name[0] = 'p';
  task_name[1] = 'r';
  task_name[2] = 'x';
  task_name[3] = '.';
  task_name[4] = drive_name[0];
  task_name[5] = drive_name[1];
  task_name[6] = drive_name[2];
  task_name[7] = '\0';

  info->task =
      MyCreateTask((STRPTR)task_name, pri, proxy_task_loop, PROXY_STACK_SIZE);
  if (!info->task) {
    MyDeletePort(info->reply_port);
    MyDeletePort(info->proxy_port);
    info->proxy_port = NULL;
    info->reply_port = NULL;
    return FALSE;
  }

  info->proxy_port->mp_SigTask = info->task;
  info->task->tc_UserData = (APTR)info;

  Forbid();
  dev_entry->dl_Task = info->proxy_port;
  Permit();

  info->active = TRUE;
  KPrintF("init_proxy_task: Proxy for %s configured and active\n",
          (ULONG)info->name);
  return TRUE;
}

static void cleanup_proxy_task(struct ProxyInfo *info) {
  if (!info || !info->active)
    return;

  KPrintF("cleanup_proxy_task: Restoring %s task\n", (ULONG)info->name);

  if (info->dev_entry) {
    Forbid();
    info->dev_entry->dl_Task = info->orig_task_port;
    Permit();
  }

  Forbid();
  RemTask(info->task);
  FreeMem(info->task, sizeof(struct Task) + PROXY_STACK_SIZE);
  Permit();

  if (info->reply_port) {
    MyDeletePort(info->reply_port);
  }
  if (info->proxy_port) {
    MyDeletePort(info->proxy_port);
  }

  info->active = FALSE;
}

#define RD_TRACK_BUFFER_SIZE 10240

static ULONG last_setlbabase = 0xFFFFFFFF;
static ULONG cached_lbabase = 0xFFFFFFFF;
static UBYTE *sector_pointers[9];
static UBYTE track_cache[9][512];

#ifndef packed
#define packed __attribute__((packed))
#endif

struct packed da_status_sector {
  char sig[8];
  char fw_ver[12];
  ULONG lba_base;
  UBYTE cmd_cnt;
  UBYTE read_cnt;
  UBYTE write_cnt;
  UBYTE last_cmd_status;
  UBYTE write_locked;
  UBYTE keys_status;
  UBYTE sd_status;
  UBYTE SD_WP;
  UBYTE SD_CD;
  UBYTE nr_sec;
  UWORD current_index;
};

struct packed da_cmd_sector {
  char sig[8];
  UBYTE cmd;
  UBYTE param[8];
};

static struct da_cmd_sector da_cmd = {"HxCFEDA", 0, {0}};

static int my_strcmp(const char *s1, const char *s2) {
  while (*s1 && (*s1 == *s2)) {
    s1++;
    s2++;
  }
  return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

static void step_head(struct DeviceUnit *unit, int outward);
static unsigned int seek(UBYTE trackno);
static void bin2mfm(UBYTE *dat, unsigned int nr_bytes);
static UBYTE *mfm2bin(UWORD *mfm, unsigned int nr_words);
static void write_sector(UBYTE sec, UBYTE *data, unsigned int data_len);
static void *read_sector(UBYTE sec, BOOL reseek);
static BOOL da_write_cmd(UBYTE cmd, ULONG lba);
static struct da_status_sector *read_status(BOOL reseek);
static BOOL da_set_lba(ULONG lba);

static struct IOStdReq *MyCreateStdIO(struct MsgPort *port) {
  struct IOStdReq *ioreq =
      AllocMem(sizeof(struct IOStdReq), MEMF_PUBLIC | MEMF_CLEAR);
  if (!ioreq)
    return NULL;

  ioreq->io_Message.mn_Node.ln_Type = NT_REPLYMSG;
  ioreq->io_Message.mn_ReplyPort = port;
  ioreq->io_Message.mn_Length = sizeof(struct IOStdReq);

  return ioreq;
}

static void MyDeleteStdIO(struct IOStdReq *ioreq) {
  if (ioreq) {
    FreeMem(ioreq, sizeof(struct IOStdReq));
  }
}

static void delay_us(unsigned int us) {
  unsigned int loops = (us * 10) / 14;
  for (volatile unsigned int i = 0; i < loops; i++) {
    (void)*CIAA_PRA;
  }
}

static void delay_ms(unsigned int ms) {
  while (ms--) {
    delay_us(1000);
  }
}

static UWORD crc16_ccitt(const void *buf, int len, UWORD crc) {
  const UBYTE *p = buf;
  while (len--) {
    crc ^= (UWORD)*p++ << 8;
    for (int i = 0; i < 8; i++) {
      if (crc & 0x8000) {
        crc = (crc << 1) ^ 0x1021;
      } else {
        crc <<= 1;
      }
    }
  }
  return crc;
}

static ULONG supervisor_clear_cache(void) {
  volatile ULONG *illegal_vector;
  ULONG old_vector;
  volatile ULONG is_68040 = 0;
  UWORD old_sr;
  ULONG vbr_val = 0;

  __asm__ __volatile__("move.w %%sr, %[old_sr]\n\t"
                       "or.w #0x0700, %%sr"
                       : [old_sr] "=r"(old_sr)
                       :
                       : "cc");

  __asm__ __volatile__(".word 0x4e7a, 0x0801\n\t" // movec vbr, d0
                       "move.l %%d0, %0"
                       : "=r"(vbr_val)
                       :
                       : "d0");

  illegal_vector = (volatile ULONG *)(vbr_val + 0x10);
  old_vector = *illegal_vector;

  __asm__ __volatile__(
      "move.l %[illegal_vector], %%a0\n\t"
      "lea 2f(%%pc), %%a1\n\t"
      "move.l %%a1, (%%a0)\n\t"
      "nop\n\t"
      ".word 0xf4f8\n\t"
      "nop\n\t"
      "move.l #1, %[is_68040]\n\t"
      "bra 3f\n\t"
      "2:\n\t"
      "lea 3f(%%pc), %%a1\n\t"
      "move.l %%a1, 2(%%sp)\n\t"
      "rte\n\t"
      "3:\n\t"
      "move.l %[old_vector], (%%a0)\n\t"
      : [is_68040] "+r"(is_68040)
      : [illegal_vector] "g"(illegal_vector), [old_vector] "g"(old_vector)
      : "a0", "a1", "cc", "memory");

  if (!is_68040) {
    __asm__ __volatile__(".word 0x4e7a, 0x0002\n\t"
                         "or.w #0x0808,%%d0\n\t"
                         ".word 0x4e7b, 0x0002"
                         :
                         :
                         : "d0", "cc", "memory");
  }

  __asm__ __volatile__("move.w %[old_sr], %%sr"
                       :
                       : [old_sr] "r"(old_sr)
                       : "cc");

  return 0;
}

static void clear_cpu_caches(void) {
  struct ExecBase *eb = *((struct ExecBase **)4UL);
  if (eb->LibNode.lib_Version >= 36) {
    void (*clear_u)(void) = (void (*)(void))(((char *)eb) - 636);
    clear_u();
  } else {
    if (eb->AttnFlags & AFF_68020) {
      Supervisor((ULONG (*)())supervisor_clear_cache);
    }
  }
}

static volatile struct Custom *const cust = (struct Custom *)0xdff000;

static int disk_wait_dma(void) {
  // avoid temptation to use KPrintF in here.. it will mess with timings!!
  unsigned int timeout = 0xFFFFFFFF; // Sane escape hatch guard
  while (!(cust->intreqr & INTF_DSKBLK) && --timeout) {
    __asm__ __volatile__("nop"); // High-speed spin
  }
  cust->dsklen = 0x4000;
  return (timeout > 0) ? 0 : -1;
}

static void drive_deselect_impl(void) {
  ciabprb |= 0xf9; /* motor-off, deselect all */
  *CIAB_PRB = ciabprb;
}

static void drive_select_impl(unsigned int drv, int on) {
  Forbid();
  drive_deselect_impl(); /* motor-off, deselect all */
  if (on) {
    ciabprb &= ~CIABPRB_MTR; /* motor-on */
  }
  ciabprb &= ~(CIABPRB_SEL0 << drv); /* select drv */
  *CIAB_PRB = ciabprb;
  Permit();
}

static void grab_ciabprb_impl(void) {
  *CIAB_PRB = ciabprb | 0x78;
  *CIAB_PRB = ciabprb;
}

#define grab_ciabprb(...) grab_ciabprb_impl()
#define drive_deselect(...) drive_deselect_impl()

#define drive_select_2(drv, on) drive_select_impl(drv, on)
#define drive_select_3(unit, drv, on) drive_select_impl(drv, on)
#define GET_DRIVE_SELECT_MACRO(_1, _2, _3, NAME, ...) NAME
#define drive_select(...)                                                      \
  GET_DRIVE_SELECT_MACRO(__VA_ARGS__, drive_select_3,                          \
                         drive_select_2)(__VA_ARGS__)

static BOOL is_ff_unit(struct DeviceUnit *unit, int drive) {
  BOOL is_ff;
  UBYTE ciaapra;

  drive_select(unit, drive, 1);
  delay_us(10);

  ciaapra = ~(*CIAA_PRA);
  is_ff = (ciaapra & CIAAPRA_RDY) && !(ciaapra & CIAAPRA_CHNG);

  drive_select(unit, drive, 0);
  drive_deselect(unit);

  return is_ff;
}

static int get_ff_unit(struct DeviceUnit *unit) {
  int i;

  /* Floppy motors off. */
  Forbid();
  *CIAB_PRB = 0xff;
  *CIAB_PRB = 0x87;
  *CIAB_PRB = 0xff;
  ciabprb = 0xff;
  Permit();

  delay_ms(100); /* give all motors time to spin down */

  for (i = 0; i < 4; i++) {
    if (is_ff_unit(unit, i)) {
      return i;
    }
  }

  return -1;
}

static LONG send_dos_msg(struct DeviceUnit *unit, STRPTR name, LONG type,
                         LONG arg) {
  (void)unit;
  struct MsgPort *reply_port = MyCreatePort(0, 0);
  if (!reply_port) {
    return -1;
  }

  struct StandardPacket *pk =
      AllocMem(sizeof(struct StandardPacket), MEMF_PUBLIC | MEMF_CLEAR);
  if (!pk) {
    MyDeletePort(reply_port);
    return -1;
  }

  pk->sp_Msg.mn_Node.ln_Name = (char *)&pk->sp_Pkt;
  pk->sp_Msg.mn_Node.ln_Type = NT_MESSAGE;
  pk->sp_Msg.mn_ReplyPort = reply_port;
  pk->sp_Msg.mn_Length = sizeof(struct StandardPacket);

  pk->sp_Pkt.dp_Link = &pk->sp_Msg;
  pk->sp_Pkt.dp_Port = reply_port;
  pk->sp_Pkt.dp_Type = type;
  pk->sp_Pkt.dp_Arg1 = arg;

  struct MsgPort *proc_port = DeviceProc(name);
  if (!proc_port) {
    FreeMem(pk, sizeof(struct StandardPacket));
    MyDeletePort(reply_port);
    return -1;
  }

  KPrintF("send_dos_msg: sending Action=%ld to %s (Msg=0x%lx)\n", type,
          (ULONG)name, (ULONG)pk);
  PutMsg(proc_port, (struct Message *)pk);
  KPrintF("send_dos_msg: Awaiting reply on reply_port (0x%lx)\n",
          (ULONG)reply_port);
  WaitPort(reply_port);
  KPrintF("send_dos_msg: Got reply signal\n");
  struct Message *reply_msg = GetMsg(reply_port);
  KPrintF("send_dos_msg: GetMsg returned Msg=0x%lx\n", (ULONG)reply_msg);

  LONG res = pk->sp_Pkt.dp_Res1;
  KPrintF("send_dos_msg: Result=%ld\n", res);
  FreeMem(pk, sizeof(struct StandardPacket));
  KPrintF("send_dos_msg: FreeMem pk completed\n");
  MyDeletePort(reply_port);
  KPrintF("send_dos_msg: MyDeletePort completed\n");
  return res;
}

/* Like send_dos_msg, but sends directly to a specific MsgPort instead
   of looking up the device via DeviceProc(). This is used by disk_busy
   to bypass the proxy when sending INHIBIT to DF0 — otherwise our own
   POLICY_SWALLOW_OK filter in proxy_task_loop would eat the packet. */
static LONG send_dos_msg_to_port(struct MsgPort *port, LONG type, LONG arg) {
  if (!port)
    return -1;

  struct MsgPort *reply_port = MyCreatePort(0, 0);
  if (!reply_port) {
    return -1;
  }

  struct StandardPacket *pk =
      AllocMem(sizeof(struct StandardPacket), MEMF_PUBLIC | MEMF_CLEAR);
  if (!pk) {
    MyDeletePort(reply_port);
    return -1;
  }

  pk->sp_Msg.mn_Node.ln_Name = (char *)&pk->sp_Pkt;
  pk->sp_Msg.mn_Node.ln_Type = NT_MESSAGE;
  pk->sp_Msg.mn_ReplyPort = reply_port;
  pk->sp_Msg.mn_Length = sizeof(struct StandardPacket);

  pk->sp_Pkt.dp_Link = &pk->sp_Msg;
  pk->sp_Pkt.dp_Port = reply_port;
  pk->sp_Pkt.dp_Type = type;
  pk->sp_Pkt.dp_Arg1 = arg;

  KPrintF(
      "send_dos_msg_to_port: sending Action=%ld to port 0x%lx (Msg=0x%lx)\n",
      type, (ULONG)port, (ULONG)pk);
  PutMsg(port, (struct Message *)pk);
  WaitPort(reply_port);
  GetMsg(reply_port);

  LONG res = pk->sp_Pkt.dp_Res1;
  KPrintF("send_dos_msg_to_port: Result=%ld\n", res);
  FreeMem(pk, sizeof(struct StandardPacket));
  MyDeletePort(reply_port);
  return res;
}

static void disk_busy(struct DeviceUnit *unit, STRPTR name, BOOL lock) {
  KPrintF(
      "disk_busy: sending ACTION_FLUSH and ACTION_INHIBIT to %s, lock=%ld\n",
      (ULONG)name, (LONG)lock);

  LONG inhibit_action =
      (DOSBase && ((struct Library *)DOSBase)->lib_Version >= 36) ? 505 : 31;

  /* For DF0, bypass the proxy (if active) and send directly to the
     original trackdisk task port. This prevents our own INHIBIT filter
     (POLICY_SWALLOW_OK) in proxy_task_loop from swallowing the call.
     Without this, da_mode_init's INHIBIT(TRUE) and da_mode_exit's
     INHIBIT(FALSE) would never reach trackdisk. */
  struct MsgPort *direct_port = NULL;
  if (name && (name[0] == 'd' || name[0] == 'D') &&
      (name[1] == 'f' || name[1] == 'F') && name[2] == '0') {
    if (proxy_df0.active && proxy_df0.orig_task_port) {
      direct_port = proxy_df0.orig_task_port;
      KPrintF("disk_busy: using direct port 0x%lx for DF0 (bypassing proxy)\n",
              (ULONG)direct_port);
    }
  }

  if (direct_port) {
    send_dos_msg_to_port(direct_port, 20, 0); /* ACTION_FLUSH */
    send_dos_msg_to_port(direct_port, inhibit_action,
                         lock ? -1 : 0); /* ACTION_INHIBIT */
  } else {
    send_dos_msg(unit, name, 20, 0); /* ACTION_FLUSH */
    send_dos_msg(unit, name, inhibit_action,
                 lock ? -1 : 0); /* ACTION_INHIBIT */
  }
}

static int readtrack(UWORD *track, UWORD size_words) {
  // KPrintF("readtrack: size_words = %ld\n", size_words);
  memset(track, 0, 16);

  grab_ciabprb();

  // cust->dmacon = INTF_SETCLR | 0x0010;
  cust->dskpt = (APTR)track;
  cust->adkcon = 0x7f00;
  cust->intreq = INTF_DSKBLK;
  cust->adkcon = 0x9500;
  cust->dsksync = 0x4489;

  cust->dsklen = size_words;
  cust->dsklen = size_words | 0x8000;
  cust->dsklen = size_words | 0x8000;

  int ret = disk_wait_dma();
  if (ret != 0) {
    KPrintF("readtrack raw DMA failed (timeout)\n");
  } else {
    clear_cpu_caches();
  }
  // KPrintF("readtrack complete %ld\n", ret);
  return ret;
}

static int writetrack(UWORD *track, UWORD size_words) {
  // KPrintF("writetrack: size_words = %ld\n", size_words);
  Forbid();
  grab_ciabprb();

  // cust->dmacon = INTF_SETCLR | 0x0010;
  cust->dskpt = (APTR)track;
  cust->adkcon = 0x7f00;
  cust->intreq = INTF_DSKBLK;
  cust->adkcon = 0xb100;

  // clear_cpu_caches();

  cust->dsklen = size_words | 0x4000;
  cust->dsklen = size_words | 0xc000;
  cust->dsklen = size_words | 0xc000;

  int ret = disk_wait_dma();
  Permit();

  if (ret != 0) {
    KPrintF("writetrack raw DMA failed (timeout)\n");
  }
  // KPrintF("writetrack complete %ld\n", ret);
  return ret;
}

static void bin2mfm(UBYTE *dat, unsigned int nr_bytes) {
  unsigned int nr_words = (nr_bytes + 1) >> 1;
  ULONG dummy;

  asm volatile("    move.w %2,%%d3\n"
               "1:  move.w -(%0),%%d0\n"
               "    moveq  #0,%%d1\n"
               "    moveq  #16-1,%%d2\n"
               "2:  roxr.w #1,%%d0\n"
               "    roxr.l #2,%%d1\n"
               "    dbf    %%d2,2b\n"
               "    move.l %%d1,-(%1)\n"
               "    dbf    %2,1b\n"
               "    move.l #0xaaaaaaaa,%%d2\n"
               "1:  move.l (%0),%%d0\n"
               "    move.l %%d0,%%d1\n"
               "    roxr.l #1,%%d0\n"
               "    rol.l  #1,%%d1\n"
               "    or.l   %%d0,%%d1\n"
               "    not.l  %%d1\n"
               "    and.l  %%d2,%%d1\n"
               "    or.l   %%d1,(%0)+\n"
               "    dbf    %%d3,1b\n"
               : "=a"(dummy), "=a"(dummy), "=d"(dummy)
               : "0"(&dat[nr_words << 1]), "1"(&dat[nr_words << 2]),
                 "2"(nr_words - 1)
               : "d0", "d1", "d2", "d3", "memory");
}

static UBYTE *mfm2bin(UWORD *mfm, unsigned int nr_words) {
  UBYTE *dat = (UBYTE *)mfm;
  ULONG dummy;

  asm volatile("1:  move.l (%0)+,%%d0\n"
               "    moveq  #16-1,%%d2\n"
               "2:  roxl.l #2,%%d0\n"
               "    roxl.w #1,%%d1\n"
               "    dbf    %%d2,2b\n"
               "    move.w %%d1,(%1)+\n"
               "    dbf    %2,1b\n"
               : "=a"(dummy), "=a"(dummy), "=d"(dummy)
               : "0"(mfm), "1"(mfm), "2"((nr_words >> 1) - 1)
               : "d0", "d1", "d2", "memory");

  return dat;
}

static void write_sector(UBYTE sec, UBYTE *data, unsigned int data_len) {
  KPrintF("write_sector: sec = %ld, data_len = %ld\n", sec, data_len);
  const UBYTE header[4] = {0xa1, 0xa1, 0xa1, 0x01};
  UWORD i, crc;
  UBYTE *dat = (UBYTE *)track_buffer, *p = dat;

  /* Pre-sync */
  for (i = 0; i < 12; i++)
    *p++ = 0x00;
  /* Header */
  memcpy(p, header, 4);
  p += 4;
  *p++ = sec;
  /* Data */
  memcpy(p, data, data_len);
  memset(p + data_len, 0, 512 - data_len);
  p += 512;
  /* CRC */
  crc = crc16_ccitt(&dat[12], 5 + 512, 0xffff);
  memcpy(p, &crc, 2);
  p += 2;
  /* Post-amble */
  for (i = 0; i < 4; i++)
    *p++ = 0x4e;

  /* Convert data bytes to MFM words. */
  bin2mfm(dat, p - dat);

  /* Poke in proper sync words. */
  for (i = 0; i < 3; i++)
    track_buffer[12 + i] = 0x4489;

  writetrack(track_buffer, p - dat);
  KPrintF("write_sector: exit");
}

static BOOL read_entire_track(void) {
  Forbid();
  readtrack(track_buffer, 6261);
  Permit();

  UBYTE *decoded = mfm2bin(track_buffer, 6261);

  for (int s = 0; s < 9; s++) {
    sector_pointers[s] = NULL;
  }

  const UBYTE dam_header[4] = {0xa1, 0xa1, 0xa1, 0xfb};

  for (UWORD i = 0; i < 6261 - 10; i++) {
    if (decoded[i] == 0xfe) {
      BOOL interleaved = FALSE;
      if (i + 8 < 6261 && decoded[i + 1] == 0x00 && decoded[i + 3] == 0x00 &&
          decoded[i + 5] == 0x00) {
        interleaved = TRUE;
      }

      UBYTE cyl, head, sec, sz;
      UWORD next_i;
      if (interleaved) {
        cyl = decoded[i + 2];
        head = decoded[i + 4];
        sec = decoded[i + 6];
        sz = decoded[i + 8];
        next_i = i + 10;
      } else {
        cyl = decoded[i + 1];
        head = decoded[i + 2];
        sec = decoded[i + 3];
        sz = decoded[i + 4];
        next_i = i + 5;
      }

      if ((cyl == 0xff || cyl == 0x00) && head <= 1 && sec < 9 && sz == 0x02) {
        if (interleaved) {
          for (UWORD j = next_i; j < i + 160 && j < 6261 - 1028; j += 2) {
            if (decoded[j] == 0xfb && decoded[j - 2] == 0xa1) {
              UBYTE temp_buf[512 + 2];
              for (int k = 0; k < 512 + 2; k++) {
                temp_buf[k] = decoded[j + 2 + 2 * k];
              }
              UWORD crc = crc16_ccitt(dam_header, 4, 0xffff);
              crc = crc16_ccitt(temp_buf, 512 + 2, crc);
              if (!crc) {
                memcpy(track_cache[sec], temp_buf, 512);
                sector_pointers[sec] = track_cache[sec];
                i = j + 1028;
                break;
              }
            }
          }
        } else {
          for (UWORD j = next_i; j < i + 80 && j < 6261 - 514; j++) {
            if (decoded[j] == 0xfb && decoded[j - 1] == 0xa1) {
              UWORD crc = crc16_ccitt(dam_header, 4, 0xffff);
              crc = crc16_ccitt(&decoded[j + 1], 512 + 2, crc);
              if (!crc) {
                memcpy(track_cache[sec], &decoded[j + 1], 512);
                sector_pointers[sec] = track_cache[sec];
                i = j + 514;
                break;
              }
            }
          }
        }
      }
    }
  }

  BOOL found_any = FALSE;
  for (int s = 0; s < 9; s++) {
    if (sector_pointers[s] != NULL) {
      found_any = TRUE;
      break;
    }
  }

  if (!found_any) {
    KPrintF("read_entire_track failed to find any sectors. Decoded bytes "
            "(first 64):\n");
    for (int k = 0; k < 64; k += 16) {
      KPrintF("%04x: %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x "
              "%02x %02x %02x %02x %02x\n",
              (ULONG)k, (ULONG)decoded[k], (ULONG)decoded[k + 1],
              (ULONG)decoded[k + 2], (ULONG)decoded[k + 3],
              (ULONG)decoded[k + 4], (ULONG)decoded[k + 5],
              (ULONG)decoded[k + 6], (ULONG)decoded[k + 7],
              (ULONG)decoded[k + 8], (ULONG)decoded[k + 9],
              (ULONG)decoded[k + 10], (ULONG)decoded[k + 11],
              (ULONG)decoded[k + 12], (ULONG)decoded[k + 13],
              (ULONG)decoded[k + 14], (ULONG)decoded[k + 15]);
    }
    cached_lbabase = 0xFFFFFFFF;
  } else {
    cached_lbabase = last_setlbabase;
  }

  return TRUE;
}

static void *read_sector(UBYTE sec, BOOL reseek) {
  KPrintF("read_sector: sec = %ld, reseek = %ld\n", sec, reseek);
  UBYTE retry[2];

  for (retry[1] = 0; retry[1] < 3; retry[1]++) {
    for (retry[0] = 0; retry[0] < 3; retry[0]++) {
      if (read_entire_track()) {
        if (sec < 9 && sector_pointers[sec] != NULL) {
          KPrintF("read_sector: found sec %ld in track cache\n", (ULONG)sec);
          return sector_pointers[sec];
        }
      }
    }
    if (reseek)
      seek(255);
  }

  KPrintF("read_sector: failed\n");
  return NULL;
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

static inline ULONG read_le32(const UBYTE *p) {
  return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) |
         ((ULONG)p[3] << 24);
}

static BOOL da_write_cmd(UBYTE cmd, ULONG lba) {
  KPrintF("da_write_cmd: cmd = %ld, lba = %ld\n", cmd, lba);
  static UBYTE sector_buf[512];
  struct da_cmd_sector *dacs = (struct da_cmd_sector *)sector_buf;

  memset(sector_buf, 0, 512);
  memcpy(dacs->sig, "HxCFEDA", 8);
  dacs->cmd = cmd;
  dacs->param[0] = (UBYTE)((lba >> 0) & 0xFF);
  dacs->param[1] = (UBYTE)((lba >> 8) & 0xFF);
  dacs->param[2] = (UBYTE)((lba >> 16) & 0xFF);
  dacs->param[3] = (UBYTE)((lba >> 24) & 0xFF);
  dacs->param[4] = 0xA5;

  write_sector(0, sector_buf, 512);
  delay_us(500);
  KPrintF("da_write_cmd: exiting");
  return TRUE;
}

static struct da_status_sector *read_status(BOOL reseek) {
  KPrintF("read_status: reseek = %ld\n", reseek);
  struct da_status_sector *dass;
  int retries = 0;

  do {
    dass = read_sector(0, reseek);
    if (!dass) {
      KPrintF("read_status: failed to read sector\n");
      return NULL;
    }
    if (my_memcmp(dass->sig, "HxCFEDA", 7)) {
      KPrintF("read_status: found, exiting\n");
      return dass;
    } else {
      KPrintF("read_status: invalid signature %.8s\n", dass->sig);
    }
  } while (retries++ < 5);

  KPrintF("read_status: failed, exiting\n");
  return NULL;
}

static BOOL da_set_lba(ULONG lba) {
  KPrintF("da_set_lba: lba = %ld\n", lba);
  struct da_status_sector *status;
  int retries = 0;

  if (last_setlbabase != lba) {
    cached_lbabase = 0xFFFFFFFF;
  }

  while (last_setlbabase != lba && retries < 10) {
    KPrintF("da_set_lba: writing set_lba command track\n");
    if (!da_write_cmd(1, lba)) {
      KPrintF("da_set_lba failed to write command sector\n");
      return FALSE;
    }
    KPrintF("da_set_lba: reading status after set_lba command sector\n");
    status = read_status(FALSE);
    if (!status) {
      KPrintF("da_set_lba failed to read status sector\n");
      return FALSE;
    }

    if (my_memcmp(status->sig, "HxCFEDA", 7)) {
      if (last_setlbabase == 0xFFFFFFFF) {
        KPrintF("DA Signature: %.8s, FW: %.12s\n", status->sig, status->fw_ver);
      }
      last_setlbabase = read_le32((const UBYTE *)&status->lba_base);
    } else {
      KPrintF("da_set_lba invalid signature from status\n");
      KPrintF("da_set_lba: status->sig = %.8s\n", status->sig);
      return FALSE;
    }
    retries++;
  }
  KPrintF("da_set_lba: exiting");
  return (last_setlbabase == lba);
}

static unsigned int seek(UBYTE t) {
#define STEP_DELAY 1100
  unsigned int steps = 0, i;

  ciabprb |= CIABPRB_DIR; /* outward */
  delay_us(STEP_DELAY);
  for (;;) {
    Forbid();
    grab_ciabprb();
    if (~ciaa->pra & CIAAPRA_TK0) {
      Permit();
      break;
    }
    ciab->prb = ciabprb & ~CIABPRB_STEP;
    ciab->prb = ciabprb;
    Permit();
    delay_us(STEP_DELAY);
    if (steps++ >= 1024) {
      KPrintF("seek %d - no track 0???? %02x\n", t, ciab->prb);
      return -1;
    }
  }

  ciabprb &= ~CIABPRB_DIR; /* inward */
  for (i = 0; i < t; i++) {
    Forbid();
    grab_ciabprb();
    ciab->prb = ciabprb & ~CIABPRB_STEP;
    ciab->prb = ciabprb;
    Permit();
    delay_us(STEP_DELAY);
  }
  return (t == 0) ? steps : t;
}

static BOOL da_read_single_sector(ULONG lba, UBYTE *buf) {
  KPrintF("da_read_single_sector: lba = %ld\n", lba);
  if (lba - last_setlbabase >= 8 || lba < last_setlbabase) {
    if (!da_set_lba(lba)) {
      KPrintF("da_read_single_sector failed to set LBA\n");
      return FALSE;
    }
  } else {
    KPrintF("da_read_single_sector: same LBA");
  }

  UBYTE sector_num = (UBYTE)((lba - last_setlbabase) + 1);
  UBYTE *data = read_sector(sector_num, TRUE);
  if (data == NULL) {
    KPrintF("da_read_single_sector failed to read sector\n");
    return FALSE;
  }
  memcpy(buf, data, 512);
  KPrintF("da_read_single_sector: exiting");
  return TRUE;
}

static BOOL da_write_single_sector(ULONG lba, const UBYTE *buf) {
  KPrintF("da_write_single_sector: lba = %ld\n", lba);
  if (lba - last_setlbabase >= 8 || lba < last_setlbabase) {
    if (!da_set_lba(lba)) {
      KPrintF("da_write_single_sector failed to set LBA\n");
      return FALSE;
    }
  }

  UBYTE sector_num = (UBYTE)((lba - last_setlbabase) + 1);
  write_sector(sector_num, (UBYTE *)buf, 512);
  /* Update the track cache with the freshly written data so subsequent
     reads of the same sector return the new content without forcing a
     full track re-read from the Gotek. */
  if (sector_num < 9) {
    memcpy(track_cache[sector_num], buf, 512);
    sector_pointers[sector_num] = track_cache[sector_num];
  }
  KPrintF("da_write_single_sector: exiting");
  return TRUE;
}

BOOL da_read_sector(BPTR file, ULONG lba, UBYTE *buf, ULONG count) {
  KPrintF("da_read_sector: lba = %ld, count = %ld\n", lba, count);
  (void)file;

  /* Persistent lock strategy: da_lock_hardware is called once in
     da_mode_init and held until da_mode_exit. Individual I/O functions
     do NOT take or release the lock. The error paths below must NOT
     call da_unlock_hardware — releasing the persistent lock here would
     break the invariant for all subsequent I/O. Errors are simply
     propagated to the caller (the worker loop), which reports them
     to the filesystem. The lock stays held regardless. */

  if (lba - last_setlbabase >= 8 || lba < last_setlbabase) {
    if (!da_set_lba(lba)) {
      KPrintF("da_read_sector failed to set LBA\n");
      return FALSE;
    }
  }

  if (last_setlbabase != cached_lbabase) {
    if (!read_entire_track()) {
      KPrintF("da_read_sector: read_entire_track failed\n");
      return FALSE;
    }
  }

  for (ULONG i = 0; i < count; i++) {
    ULONG current_lba = lba + i;
    UBYTE sector_num = (UBYTE)((current_lba - last_setlbabase) + 1);

    if (sector_num < 9 && sector_pointers[sector_num] != NULL) {
      memcpy(buf + (i * SECTOR_SIZE), sector_pointers[sector_num], SECTOR_SIZE);
    } else {
      KPrintF("da_read_sector: sector %ld not in track cache, falling back\n",
              (ULONG)sector_num);
      if (!da_read_single_sector(current_lba, buf + (i * SECTOR_SIZE))) {
        KPrintF("da_read_sector failed on fallback\n");
        return FALSE;
      }
    }
  }

  KPrintF("da_read_sector: exiting successfully\n");
  return TRUE;
}

BOOL da_write_sector(BPTR file, ULONG lba, const UBYTE *buf, ULONG count) {
  KPrintF("da_write_sector: lba = %ld, count = %ld\n", lba, count);
  (void)file;
  /* See note in da_read_sector: lock is persistent, do not unlock
     on error. */
  for (ULONG i = 0; i < count; i++) {
    if (!da_write_single_sector(lba + i, buf + (i * SECTOR_SIZE))) {
      KPrintF("da_write_sector failed to write sector\n");
      return FALSE;
    }
  }
  KPrintF("da_write_sector: exiting");
  return TRUE;
}

static struct DeviceList *saved_df0_device_entry = NULL;
static struct DeviceList *saved_df0_volume_entries = NULL;
static struct MsgPort *saved_df0_task = NULL;
static APTR saved_df0_sigtask = NULL;
static UBYTE saved_df0_flags = 0;
static BYTE saved_df0_pri = 0;
#define MAX_TD_UNITS 4
static int saved_trackdisk_polling_offset[MAX_TD_UNITS] = {-1, -1, -1, -1};

/* Suppress trackdisk background polling for a specific unit.

   KS 1.3 trackdisk's polling task checks tdu_flags & TDB_INHIBIT at
   the top of its loop and skips the unit if set. ACTION_INHIBIT with
   lock=TRUE (arg1=-1) sets this flag and stops polling until
   ACTION_INHIBIT(lock=FALSE) is sent.

   The previous approach (scanning offset 38..48 for a UWORD==1 and
   zeroing it) was a KS 2.0+ heuristic that doesn't work on KS 1.3 —
   that offset contains tdu_flags/MotorOn, not a drive-type field,
   so zeroing it didn't stop the poller.

   This function sends INHIBIT directly to the trackdisk handler's
   message port, bypassing our proxy. If the proxy is active, we
   use proxy_dfN.orig_task_port; otherwise we look up the device
   via DeviceProc().

   unit_num: 0..3 for DF0..DF3. */
static BOOL da_disable_trackdisk_polling(int unit_num) {
  if (unit_num < 0 || unit_num >= MAX_TD_UNITS)
    return FALSE;
  if (saved_trackdisk_polling_offset[unit_num] != -1) {
    KPrintF("da_disable_trackdisk_polling: unit %d already suppressed\n",
            unit_num);
    return TRUE;
  }

  KPrintF("da_disable_trackdisk_polling: unit %d (via INHIBIT)\n", unit_num);

  /* Find the trackdisk handler's message port, bypassing our proxy. */
  struct MsgPort *target_port = NULL;
  if (unit_num == 0 && proxy_df0.active && proxy_df0.orig_task_port) {
    target_port = proxy_df0.orig_task_port;
  } else if (unit_num == 1 && proxy_df1.active && proxy_df1.orig_task_port) {
    target_port = proxy_df1.orig_task_port;
  } else {
    /* No proxy active — look up via DeviceProc. */
    char name[5] = {'d', 'f', '0' + unit_num, ':', '\0'};
    target_port = DeviceProc((CONST_STRPTR)name);
  }

  if (!target_port) {
    KPrintF("da_disable_trackdisk_polling: unit %d — no handler port "
            "found\n",
            unit_num);
    return FALSE;
  }

  /* Send ACTION_FLUSH then ACTION_INHIBIT(lock=TRUE). */
  send_dos_msg_to_port(target_port, 20, 0);             /* ACTION_FLUSH */
  LONG res = send_dos_msg_to_port(target_port, 31, -1); /* INHIBIT lock */

  if (res == -1) {                                /* DOSTRUE */
    saved_trackdisk_polling_offset[unit_num] = 1; /* marker: suppressed */
    KPrintF("da_disable_trackdisk_polling: unit %d INHIBIT'd ok\n", unit_num);
    return TRUE;
  } else {
    KPrintF("da_disable_trackdisk_polling: unit %d INHIBIT failed "
            "(res=%ld)\n",
            unit_num, res);
    return FALSE;
  }
}

/* Restore trackdisk background polling for a specific unit.
   Reverses da_disable_trackdisk_polling by sending
   ACTION_INHIBIT(lock=FALSE). No-op if the unit wasn't suppressed. */
static void da_enable_trackdisk_polling(int unit_num) {
  if (unit_num < 0 || unit_num >= MAX_TD_UNITS)
    return;
  if (saved_trackdisk_polling_offset[unit_num] == -1)
    return;

  KPrintF("da_enable_trackdisk_polling: unit %d (via INHIBIT unlock)\n",
          unit_num);

  struct MsgPort *target_port = NULL;
  if (unit_num == 0 && proxy_df0.active && proxy_df0.orig_task_port) {
    target_port = proxy_df0.orig_task_port;
  } else if (unit_num == 1 && proxy_df1.active && proxy_df1.orig_task_port) {
    target_port = proxy_df1.orig_task_port;
  } else {
    char name[5] = {'d', 'f', '0' + unit_num, ':', '\0'};
    target_port = DeviceProc((CONST_STRPTR)name);
  }

  if (!target_port) {
    KPrintF("da_enable_trackdisk_polling: unit %d — no handler port "
            "found\n",
            unit_num);
    return;
  }

  send_dos_msg_to_port(target_port, 31, 0); /* ACTION_INHIBIT unlock */
  saved_trackdisk_polling_offset[unit_num] = -1;
  KPrintF("da_enable_trackdisk_polling: unit %d unlocked\n", unit_num);
}

BOOL da_mode_init(struct DeviceUnit *unit) {
  KPrintF("da_mode_init physical, entry: unit=%lx flags=0x%08lx\n", (ULONG)unit,
          unit->init_flags);
  KPrintF("  DF0: FORWARD=%ld NODISK=%ld SUPPOL=%ld\n",
          (LONG)((unit->init_flags & DF_FLAG_DF0_FORWRD) != 0),
          (LONG)((unit->init_flags & DF_FLAG_DF0_NODISK) != 0),
          (LONG)((unit->init_flags & DF_FLAG_DF0_SUPPOL) != 0));
  KPrintF("  DF1: FORWARD=%ld NODISK=%ld SUPPOL=%ld\n",
          (LONG)((unit->init_flags & DF_FLAG_DF1_FORWRD) != 0),
          (LONG)((unit->init_flags & DF_FLAG_DF1_NODISK) != 0),
          (LONG)((unit->init_flags & DF_FLAG_DF1_SUPPOL) != 0));
  KPrintF("  DEBUG_VERBOSE=%ld\n",
          (LONG)((unit->init_flags & DF_FLAG_DEBUG_VERBOSE) != 0));
  da_unit = unit;

  unit->track_buffer_rd = NULL;
  unit->trackdisk_port = NULL;
  unit->trackdisk_ioreq = NULL;
  unit->trackdisk_device_open = FALSE;
  unit->disk_resource = NULL;
  unit->unit_allocated = FALSE;

  KPrintF("Opening DOSBase\n");

  DOSBase = (struct DosLibrary *)OpenLibrary((CONST_STRPTR) "dos.library", 0);
  if (!DOSBase) {
    KPrintF("da_mode_init: failed to open dos.library\n");
    return FALSE;
  }

  KPrintF("Init disk resource unit\n");

  if (!init_da_dru()) {
    KPrintF("da_mode_init: failed to initialize DiscResourceUnit\n");
    CloseLibrary((struct Library *)DOSBase);
    DOSBase = NULL;
    return FALSE;
  }

  KPrintF("Initing proxy tasks\n");
  struct DeviceList *df0_dev = find_dos_device("DF0");
  if (df0_dev) {
    init_proxy_task(&proxy_df0, "DF0", df0_dev);
  }
  struct DeviceList *df1_dev = find_dos_device("DF1");
  if (df1_dev) {
    init_proxy_task(&proxy_df1, "DF1", df1_dev);
  }

  KPrintF("Setting DF0 busy\n");

  if (find_dos_device("DF0")) {
    disk_busy(unit, (STRPTR) "df0:", TRUE);
  }

  KPrintF("Locking hardware\n");

  da_lock_hardware(unit);

  KPrintF("Allocating track buffers\n");

  unit->track_buffer_rd = (UWORD *)AllocMem(
      2 * RD_TRACK_BUFFER_SIZE, MEMF_CHIP | MEMF_PUBLIC | MEMF_CLEAR);
  if (!unit->track_buffer_rd) {
    KPrintF("da_mode_init: failed to allocate track buffers\n");
    da_unlock_hardware(unit);
    da_mode_exit(unit);
    return FALSE;
  }

  KPrintF("Creating port\n");

  unit->trackdisk_port = MyCreatePort(0, 0);
  if (!unit->trackdisk_port) {
    KPrintF("da_mode_init: failed to create port\n");
    da_unlock_hardware(unit);
    da_mode_exit(unit);
    return FALSE;
  }
  unit->trackdisk_ioreq = MyCreateStdIO(unit->trackdisk_port);
  if (!unit->trackdisk_ioreq) {
    KPrintF("da_mode_init: failed to create ioreq\n");
    da_unlock_hardware(unit);
    da_mode_exit(unit);
    return FALSE;
  }

  KPrintF("Setting motor off\n");

  volatile UBYTE *ciab_ddrb = (volatile UBYTE *)0xBFD300;
  *ciab_ddrb = 0xFF;

  KPrintF("Getting FF Unit\n");

  ULONG detected_unit = get_ff_unit(unit);
  KPrintF("da_mode_init: get_ff_unit detected unit: %ld\n", detected_unit);
  unit->ff_unit = 0;

  KPrintF("Opening Trackdisk.device\n");

  if (OpenDevice((CONST_STRPTR)TD_NAME, unit->ff_unit,
                 (struct IORequest *)unit->trackdisk_ioreq, 0) != 0) {
    KPrintF("da_mode_init: failed to open trackdisk.device unit %ld\n",
            unit->ff_unit);
    da_unlock_hardware(unit);
    da_mode_exit(unit);
    return FALSE;
  }
  unit->trackdisk_device_open = TRUE;

  unit->trackdisk_ioreq->io_Command = CMD_STOP;
  DoIO((struct IORequest *)unit->trackdisk_ioreq);

  unit->disk_resource =
      (struct Library *)OpenResource((CONST_STRPTR) "disk.resource");
  if (unit->disk_resource) {
    if (my_AllocUnit(unit->disk_resource, unit->ff_unit)) {
      unit->unit_allocated = TRUE;
      KPrintF(
          "da_mode_init: successfully allocated unit %ld on disk.resource\n",
          unit->ff_unit);
    } else {
      KPrintF("da_mode_init: failed to allocate unit %ld on disk.resource\n",
              unit->ff_unit);
    }
  } else {
    KPrintF("da_mode_init: failed to open disk.resource\n");
  }

  /* Remove DF0 from the DOS device list and unlink any stale volume
     entries. This prevents Workbench (and other DOS callers) from
     discovering DF0 during device enumeration — e.g. when LoadWB
     builds its initial icon list. Combined with the INHIBIT filter
     in proxy_task_loop, this provides full DF0 isolation.
     Existing file handles on DF0 (e.g. the shell's startup-sequence
     input stream) remain valid because they cache the handler msgport
     pointer in fh->fh_Type at Open() time. */
  // da_unlink_df0_device();
  // da_unlink_df0_volumes();
  if (unit->init_flags & DF_FLAG_DF0_SUPPOL) {
    KPrintF("Disabling trackdisk polling for df0");
    da_disable_trackdisk_polling(0);
  }
  if (unit->init_flags & DF_FLAG_DF1_SUPPOL) {
    KPrintF("Disabling trackdisk polling for df1");
    da_disable_trackdisk_polling(1);
  }

  drive_select(unit, unit->ff_unit, 1);
  ciabprb &= ~CIABPRB_SIDE;
  *CIAB_PRB = ciabprb;

  delay_ms(500);

  unit->current_track = seek(0);

  KPrintF("da_mode_init: Seeking to 255");
  seek(255);

  delay_us(10000);

  KPrintF("da_mode_init: setting LBA 0, signature check.");
  last_setlbabase = 0xFFFFFFFF;
  cached_lbabase = 0xFFFFFFFF;
  if (!da_set_lba(0)) {
    KPrintF("da_mode_init: signature check failed!\n");
    da_unlock_hardware(unit);
    da_mode_exit(unit);
    return FALSE;
  }

  // da_unlock_hardware(unit);

  extern BOOL fat32_init(BPTR file);
  if (!fat32_init(NULL)) {
    KPrintF("da_mode_init: fat32_init failed\n");
    da_mode_exit(unit);
    return FALSE;
  }

  KPrintF("da_mode_init physical, success!\n");
  return TRUE;
}

void da_mode_exit(struct DeviceUnit *unit) {
  KPrintF("da_mode_exit physical, entry: unit=%lx\n", (ULONG)unit);
  if (!unit) {
    KPrintF("da_mode_exit, exit (unit is NULL)\n");
    return;
  }

  da_lock_hardware(unit);

  if (unit->trackdisk_device_open) {
    da_write_cmd(2, 0);
    delay_ms(100);

    ciabprb |= CIABPRB_DIR;
    int i = 0;
    UBYTE ciaapra;
    do {
      if (i++ >= 500)
        break;
      delay_ms(2);
      Forbid();
      grab_ciabprb(unit);
      ciaapra = ~(*CIAA_PRA);
      *CIAB_PRB = ciabprb & ~CIABPRB_STEP;
      *CIAB_PRB = ciabprb;
      Permit();
    } while (!(ciaapra & CIAAPRA_TK0) || (ciaapra & CIAAPRA_CHNG));

    unit->current_track = 0;
    struct TDU_PublicUnit *tdu =
        (struct TDU_PublicUnit *)unit->trackdisk_ioreq->io_Unit;
    if (tdu) {
      tdu->tdu_CurrTrk = 0;
    }
  }

  da_unlock_hardware(unit);

  if (unit->unit_allocated && unit->disk_resource) {
    my_FreeUnit(unit->disk_resource, unit->ff_unit);
    unit->unit_allocated = FALSE;
    KPrintF("da_mode_exit: successfully freed unit %ld on disk.resource\n",
            unit->ff_unit);
  }

  if (unit->trackdisk_device_open && unit->trackdisk_ioreq) {
    unit->trackdisk_ioreq->io_Command = CMD_START;
    DoIO((struct IORequest *)unit->trackdisk_ioreq);
  }

  if (unit->trackdisk_device_open) {
    CloseDevice((struct IORequest *)unit->trackdisk_ioreq);
    unit->trackdisk_device_open = FALSE;
  }

  if (unit->trackdisk_ioreq) {
    MyDeleteStdIO(unit->trackdisk_ioreq);
    unit->trackdisk_ioreq = NULL;
  }

  if (unit->trackdisk_port) {
    MyDeletePort(unit->trackdisk_port);
    unit->trackdisk_port = NULL;
  }

  /* Relink DF0 into the DOS device list BEFORE disk_busy(FALSE) so
     that find_dos_device("DF0") succeeds. disk_busy will use the
     proxy's saved original port (proxy_df0.orig_task_port) to bypass
     our INHIBIT filter and deliver the unlock directly to trackdisk.
     All restore functions are safe to call even if the corresponding
     disable/unlink was never performed — they check for NULL/no-op. */
  // da_relink_df0_device();
  // da_relink_df0_volumes();
  // da_restore_df0_polling();
  /* Restore trackdisk polling for any units we suppressed in
     da_mode_init. da_enable_trackdisk_polling is a no-op if the
     unit wasn't suppressed (offset == -1), so unconditional calls
     are safe. Done BEFORE disk_busy(FALSE) so trackdisk's polling
     task is fully functional again by the time we release it. */
  da_enable_trackdisk_polling(0);
  da_enable_trackdisk_polling(1);

  if (find_dos_device("DF0")) {
    disk_busy(unit, (STRPTR) "df0:", FALSE);
  }

  drive_deselect(unit);

  if (unit->track_buffer_rd) {
    FreeMem(unit->track_buffer_rd, 2 * RD_TRACK_BUFFER_SIZE);
    unit->track_buffer_rd = NULL;
  }

  cleanup_proxy_task(&proxy_df0);
  cleanup_proxy_task(&proxy_df1);

  free_da_dru();

  if (DOSBase) {
    CloseLibrary((struct Library *)DOSBase);
    DOSBase = NULL;
  }

  last_setlbabase = 0xFFFFFFFF;
  cached_lbabase = 0xFFFFFFFF;
  da_unit = NULL;
  KPrintF("da_mode_exit physical, completed\n");
}