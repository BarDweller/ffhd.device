#include <exec/errors.h>
#include <exec/io.h>
#include <exec/ports.h>
#include <exec/resident.h>
#include <exec/tasks.h>
#include <libraries/dos.h>
#include <proto/dos.h>
#include <proto/exec.h>

#include "da.h"
#include "fat32.h"

#define STR(s) #s
#define XSTR(s) STR(s)

#define DEVICE_NAME "ffhd.device"
#define DEVICE_DATE "(5 Jun 2026)"
#define DEVICE_ID_STRING                                                       \
  "ffhd " XSTR(DEVICE_VERSION) "." XSTR(DEVICE_REVISION) " " DEVICE_DATE
#define DEVICE_VERSION 1
#define DEVICE_REVISION 0
#define DEVICE_PRIORITY 0

/*-----------------------------------------------------------
A library or device with a romtag should start with moveq #-1,d0 (to
safely return an error if a user tries to execute the file), followed by a
Resident structure.
------------------------------------------------------------*/
int __attribute__((no_reorder)) _start() { return -1; }

/* clang-format off */
asm("       .globl  romtag                    \n"
    "romtag:                                  \n"
    "       dc.w    " XSTR(RTC_MATCHWORD) "   \n"
    "       dc.l    romtag                    \n"
    "       dc.l    endcode                   \n"
    "       dc.b    " XSTR(RTF_AUTOINIT) "    \n"
    "       dc.b    " XSTR(DEVICE_VERSION) "  \n"
    "       dc.b    " XSTR(NT_DEVICE) "       \n"
    "       dc.b    " XSTR(DEVICE_PRIORITY) " \n"
    "       dc.l    device_name               \n"
    "       dc.l    device_id_string          \n"
    "       dc.l    auto_init_tables          \n"
    "endcode:                                 \n");
/* clang-format on */

char device_name[] = DEVICE_NAME;
char device_id_string[] = DEVICE_ID_STRING;

struct ExecBase *SysBase;
struct DosLibrary *DOSBase;
struct Library *DiskBase;

static struct DeviceUnit unit0;
BPTR saved_seg_list;
BOOL is_open;

// Function prototypes for assembly entry points
extern void asm_open(void);
extern void asm_close(void);
extern void asm_expunge(void);
extern void asm_begin_io(void);
extern void asm_abort_io(void);
extern void asm_init_device(void);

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

  // Initialize the message queue header list manually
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

struct Task *CreateWorkerTask(STRPTR name, LONG pri, void (*initPC)(),
                              ULONG stackSize) {
  // 1. Allocate space for the Task structure PLUS its private stack space
  ULONG totalSize = sizeof(struct Task) + stackSize;
  struct Task *task =
      (struct Task *)AllocMem(totalSize, MEMF_PUBLIC | MEMF_CLEAR);
  if (!task)
    return NULL;

  // 2. Set task properties
  task->tc_Node.ln_Name = name;
  task->tc_Node.ln_Pri = pri;
  task->tc_Node.ln_Type = NT_TASK;

  // 3. Position the execution stack boundaries safely below the Task structure
  task->tc_SPLower = (APTR)((ULONG)task + sizeof(struct Task));
  task->tc_SPUpper = (APTR)((ULONG)task + totalSize);
  task->tc_SPReg = task->tc_SPUpper;

  // 4. Inject the task into the kernel scheduler
  AddTask(task, initPC, NULL);
  return task;
}

void worker_loop(void) {
  KPrintF("worker_loop, init");

  // Tell Exec to wake US up when a low-level block I/O request lands on our
  // port
  unit0.worker_port->mp_SigTask = FindTask(NULL);

  while (1) {
    // Put this thread to sleep until a message block lands in the queue
    WaitPort(unit0.worker_port);

    struct IOStdReq *io = (struct IOStdReq *)GetMsg(unit0.worker_port);
    while (io) {
      KPrintF("worker_loop, got message");
      // Safely resolve parameters relative to the incoming request block
      struct DeviceUnit *unit = (struct DeviceUnit *)io->io_Unit;
      ULONG lba = gd_StartLBA + (io->io_Offset / 512);
      ULONG sectors = io->io_Length / 512;

      io->io_Error = 0;
      io->io_Actual = 0;

      switch (io->io_Command) {
      case CMD_READ:
        KPrintF("worker_loop, read request, %ld sectors from LBA %ld", sectors,
                lba);
        if (da_read_sector(unit->mock_file, lba, io->io_Data, sectors)) {
          io->io_Actual = io->io_Length;
        } else {
          KPrintF("worker_loop, read error");
          io->io_Error = IOERR_BADADDRESS;
        }
        break;

      case CMD_WRITE:
        KPrintF("worker_loop, write request, %ld sectors at LBA %ld", sectors,
                lba);
        if (da_write_sector(unit->mock_file, lba, io->io_Data, sectors)) {
          io->io_Actual = io->io_Length;
        } else {
          KPrintF("worker_loop, write error");
          io->io_Error = IOERR_BADADDRESS;
        }
        break;

      case CMD_UPDATE:
        KPrintF("worker_loop, update request");
        io->io_Error = 0;
        io->io_Actual = 0;
        break;

      case CMD_CLEAR:
        KPrintF("worker_loop, clear request");
        io->io_Error = 0;
        io->io_Actual = 0;
        break;

      case 9:
        KPrintF("worker_loop, td_motor");
        io->io_Error = 0;
        io->io_Actual = 0;
        break;

        // KS 2.0+
        //  case 11: //TD_GETGEOMETRY
        //    KPrintF("worker_loop, td_getgeometry request\n");
        //    struct DriveGeometry *dg = (struct DriveGeometry *)io->io_Data;
        //    if (dg) {
        //      ULONG total_blocks = gd_FileSize / 512; // Derived from FAT32
        //      payload dg->dg_SectorSize   = 512; dg->dg_TotalSectors =
        //      total_blocks;
        //      // Synthesize a clean virtual CHS mapping for the OS
        //      dg->dg_Heads        = 4;
        //      dg->dg_TrackSectors = 32;
        //      dg->dg_CylSectors   = dg->dg_Heads * dg->dg_TrackSectors; // 128
        //      sectors/cyl dg->dg_Cylinders    = total_blocks /
        //      dg->dg_CylSectors; dg->dg_BufMemType   = 2;  // MEMF_CHIP
        //      (Forces Chip RAM for Paula DMA) dg->dg_DeviceType   = 1;  //
        //      DG_DIRECT_ACCESS (Identifies as a Hard Disk) dg->dg_Flags = 0;
        //      io->io_Actual       = sizeof(struct DriveGeometry);
        //      io->io_Error        = 0;
        //    } else {
        //      io->io_Error        = IOERR_BADADDRESS;
        //    }
        //    break;

      case 12:
        KPrintF("worker_loop, td_remove");
        io->io_Error = 0;
        io->io_Actual = 0;
        break;

      case 14:
        KPrintF("worker_loop, td_changestate");
        io->io_Error = 0;
        io->io_Actual = 0;
        break;

      case 15:
        KPrintF("worker_loop, td_protstatus");
        io->io_Error = 0;
        io->io_Actual = 0;
        break;

      default:
        KPrintF("worker_loop, Unknown command %ld", io->io_Command);
        io->io_Error = IOERR_NOCMD;
        break;
      }

      KPrintF("worker_loop, replymsg");
      // Hand the message back to the waiting process context safely!
      ReplyMsg(&io->io_Message);

      // Check if another sector request piled up while we were working
      io = (struct IOStdReq *)GetMsg(unit0.worker_port);
    }
  }
}

// Call disk.resource AllocUnit (LVO -6)
BOOL AllocUnit(struct Library *diskBase, ULONG unitNum) {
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

// Call disk.resource FreeUnit (LVO -12)
void FreeUnit(struct Library *diskBase, ULONG unitNum) {
  asm volatile("move.l %%a6,-(%%sp)\n\t"
               "move.l %0,%%a6\n\t"
               "move.l %1,%%d0\n\t"
               "jsr %%a6@(-12)\n\t"
               "move.l (%%sp)+,%%a6"
               :
               : "g"(diskBase), "g"(unitNum)
               : "d0", "d1", "a0", "a1", "memory", "cc");
}

int main(void) { return 0; }

BPTR do_expunge(struct Library *dev) {
  KPrintF("do_expunge, entry\n");

  if (dev->lib_OpenCnt != 0) {
    KPrintF("do_expunge, device still open, exiting\n");
    dev->lib_Flags |= LIBF_DELEXP;
    return 0;
  }

  if (is_open) {
    KPrintF("do_expunge, closing device\n");
    da_mode_exit(&unit0);
    is_open = FALSE;
  }

  BPTR seg_list = saved_seg_list;
  Remove(&dev->lib_Node);
  FreeMem((char *)dev - dev->lib_NegSize, dev->lib_NegSize + dev->lib_PosSize);

  KPrintF("do_expunge, exiting\n");
  return seg_list;
}

LONG do_open(struct Library *dev, struct IORequest *ioreq, ULONG unitnum,
             ULONG flags) {
  ioreq->io_Error = IOERR_OPENFAIL;
  ioreq->io_Message.mn_Node.ln_Type = NT_REPLYMSG;

  KPrintF("do_open, entry: unit=%ld flags=0x%08lx\n", unitnum, flags);

  if (unitnum != 0) {
    KPrintF("do_open, bad unit no, exiting.\n");
    return ioreq->io_Error;
  }

  /* Save MountList flags so da_mode_init and decide_policy can gate
     behavior. See da.h for bit definitions. */
  unit0.init_flags = flags;

  if (!is_open) {
    if (!da_mode_init(&unit0)) {
      KPrintF("do_open, da_mode_init failed, exiting\n");
      return ioreq->io_Error;
    }

    if (!unit0.worker_running) {
      unit0.worker_port = MyCreatePort(0, 0);
      if (!unit0.worker_port) {
        da_mode_exit(&unit0);
        return ioreq->io_Error;
      }

      // Allocate a pristine, dedicated 2KB execution stack space
      unit0.worker_task =
          CreateWorkerTask("ffhdd.worker", 0, (void (*)())worker_loop, 2048);
      if (!unit0.worker_task) {
        MyDeletePort(unit0.worker_port);
        unit0.worker_port = NULL;
        da_mode_exit(&unit0);
        return ioreq->io_Error;
      }

      unit0.worker_running = TRUE;
      KPrintF("do_open: Worker process configured\n");
    }

    KPrintF("do_open, device open successful\n");
    is_open = TRUE;
  }

  KPrintF("do_open, exiting, and setting custom unit as unit0\n");
  dev->lib_OpenCnt++;
  ioreq->io_Unit = (struct Unit *)&unit0;
  ioreq->io_Error = 0; // Success
  return ioreq->io_Error;
}

BPTR do_close(struct Library *dev, struct IORequest *ioreq) {
  KPrintF("do_close, entry\n");
  if (dev != NULL) {
    KPrintF("Open Count: %ld\n", (ULONG)dev->lib_OpenCnt);
  }

  ioreq->io_Device = NULL;
  ioreq->io_Unit = NULL;

  dev->lib_OpenCnt--;

  if (dev->lib_OpenCnt == 0) {
    if (is_open) {
      KPrintF("do_close, last close: exiting da mode\n");
      da_mode_exit(&unit0);
      is_open = FALSE;
    }
    if (dev->lib_Flags & LIBF_DELEXP) {
      KPrintF("do_close, expunging\n");
      return do_expunge(dev);
    }
  }

  KPrintF("do_close, exiting\n");
  return 0;
}

void do_begin_io(struct Library *dev, struct IORequest *ioreq) {
  (void)dev;
  struct IOStdReq *io = (struct IOStdReq *)ioreq;

  KPrintF(
      "do_begin_io, entry: ioreq=%lx, command=%ld, flags=%ld, replyport=%lx",
      (ULONG)ioreq, (ULONG)ioreq->io_Command, (ULONG)ioreq->io_Flags,
      (ULONG)ioreq->io_Message.mn_ReplyPort);

  // 1. Unconditionally strip the quick flag to enforce proper async handshaking
  io->io_Flags &= ~IOF_QUICK;

  // 2. Drop the message packet straight onto our background thread's queue
  PutMsg(unit0.worker_port, &io->io_Message);

  KPrintF("Message put on worker port");
}

ULONG do_abort_io(struct Library *dev, struct IORequest *ioreq) {
  (void)dev;
  (void)ioreq;
  KPrintF("do_abort_io, entry");

  KPrintF("do_abort_io, exiting");
  return IOERR_NOCMD;
}

struct Library *do_init_device(struct ExecBase *sys_base, BPTR seg_list,
                               struct Library *dev) {
  SysBase = sys_base;

  KPrintF("do_init_device, given sys_base of %lx ", (ULONG)sys_base);

  saved_seg_list = seg_list;

  dev->lib_Node.ln_Type = NT_DEVICE;
  dev->lib_Node.ln_Name = device_name;
  dev->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
  dev->lib_Version = DEVICE_VERSION;
  dev->lib_Revision = DEVICE_REVISION;
  dev->lib_IdString = (APTR)device_id_string;

  is_open = FALSE;
  DOSBase = NULL;
  DiskBase = NULL;

  KPrintF("do_init_device, exiting");
  return dev;
}

/* clang-format off */
// A bulletproof placeholder vector for unused system gates
void dummy_rts_stub(void) { __asm__ __volatile__("rts"); }

static ULONG device_vectors[] = {
    (ULONG)asm_open,       
    (ULONG)asm_close,    
    (ULONG)asm_expunge,
    (ULONG)dummy_rts_stub, // Safely handles unexpected software probes
    (ULONG)asm_begin_io,   
    (ULONG)asm_abort_io, 
    -1};

const ULONG auto_init_tables[4] = {
    sizeof(struct Library), (ULONG)device_vectors, 0, (ULONG)asm_init_device};

/* clang-format on */