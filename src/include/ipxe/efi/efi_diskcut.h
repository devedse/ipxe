#ifndef _IPXE_EFI_DISKCUT_H
#define _IPXE_EFI_DISKCUT_H

/** @file
 *
 * EFI internal disk cut-off
 *
 */

FILE_LICENCE ( GPL2_OR_LATER_OR_UBDL );
FILE_SECBOOT ( PERMITTED );

/** Cut off NVMe disks */
#define DISKCUT_NVME 0x0001

/** Cut off SATA disks (also those of SAS and RAID controllers) */
#define DISKCUT_SATA 0x0002

extern int efi_diskcut ( unsigned int types, int test );

#endif /* _IPXE_EFI_DISKCUT_H */
