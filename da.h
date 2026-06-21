#ifndef DA_H
#define DA_H

#include "support/gcc8_c_support.h"

// Define KDEBUG to enable low-level KPrintF debugging logs in the device driver
// #define KDEBUG
#ifndef KDEBUG
#undef KPrintF
#define KPrintF(...) ((void)0)
#endif
#include <exec/io.h>
#include <exec/ports.h>
#include <exec/tasks.h>
#include <exec/types.h>
#include <libraries/dos.h>
#include <proto/exec.h>

#define SECTOR_SIZE 512

/* Flag bits passed from MountList via OpenDevice(flags) to do_open,
   stored in DeviceUnit.init_flags. Lets you gate driver behavior
   without recompiling. */

#define DF_FLAG_DF0_FORWRD 0x0001 /* 1 to forward, 0 to handle internally*/
#define DF_FLAG_DF1_FORWRD 0x0002 /* 1 to forward, 0 to handle internally*/
#define DF_FLAG_DF0_NODISK 0x0004 /* If internal, 1 == lie no disk present?*/
#define DF_FLAG_DF1_NODISK 0x0008 /* If internal, 1 == lie no disk present?*/
#define DF_FLAG_DF0_SUPPOL 0x0010 /* 1 == suppress polling*/
#define DF_FLAG_DF1_SUPPOL 0x0020 /* 1 == suppress polling*/
#define DF_FLAG_DEBUG_VERBOSE 0x80000000 /* 1 to verbose, 0 to normal*/

struct DeviceUnit {
  struct Unit unit;
  BPTR mock_file;

  // Background Worker Task state variables
  struct MsgPort *worker_port;
  struct Task *worker_task;
  BOOL worker_running;

  // Physical mode variables
  ULONG current_track;
  ULONG restore_track;
  struct IOStdReq *trackdisk_ioreq;
  struct MsgPort *trackdisk_port;
  BOOL trackdisk_device_open;

  struct Library *disk_resource;
  BOOL unit_allocated;

  UWORD *track_buffer_rd;

  ULONG ff_unit;
  UBYTE ciabprb;
  ULONG init_flags;
};

// Open/close & setup the direct access mode
BOOL da_mode_init(struct DeviceUnit *unit);
void da_mode_exit(struct DeviceUnit *unit);

// Open the mock file (exported for device initialization)
BPTR open_mock_file(void);

// Read sector(s) from the disk
BOOL da_read_sector(BPTR file, ULONG lba, UBYTE *buf, ULONG count);

// Write sector(s) to the disk
BOOL da_write_sector(BPTR file, ULONG lba, const UBYTE *buf, ULONG count);

#endif /* DA_H */
