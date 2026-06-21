#ifndef FAT32_H
#define FAT32_H

#include <exec/types.h>
#include <libraries/dos.h>

extern ULONG gd_StartLBA;
extern ULONG gd_FileSize;

// Initialize FAT32 parser and find the "AMIGAHD IMG" container
// Returns TRUE on success, FALSE on failure
BOOL fat32_init(BPTR file);

#endif /* FAT32_H */
