#ifndef _IPXE_EFI_NVGUARD_H
#define _IPXE_EFI_NVGUARD_H

/** @file
 *
 * EFI NVRAM guard
 *
 */

FILE_LICENCE ( GPL2_OR_LATER_OR_UBDL );
FILE_SECBOOT ( PERMITTED );

#include <stdint.h>

extern int efi_nvguard_install ( physaddr_t *state_phys );

#endif /* _IPXE_EFI_NVGUARD_H */
