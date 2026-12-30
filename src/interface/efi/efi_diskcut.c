/*
 * Copyright (C) 2026 iPXE Project.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301, USA.
 *
 * You can also choose to distribute this program under the terms of
 * the Unmodified Binary Distribution Licence (as given in the file
 * COPYING.UBDL), provided that you have satisfied its requirements.
 */

FILE_LICENCE ( GPL2_OR_LATER_OR_UBDL );
FILE_SECBOOT ( PERMITTED );

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ipxe/pci.h>
#include <ipxe/efi/efi.h>
#include <ipxe/efi/efi_path.h>
#include <ipxe/efi/efi_pci.h>
#include <ipxe/efi/efi_diskcut.h>
#include <ipxe/efi/Protocol/PciIo.h>

/** @file
 *
 * EFI internal disk cut-off
 *
 * An operating system finds a disk by asking the hardware what is
 * connected.  Two hardware switches make the answer "nothing":
 *
 * - A disk controller with a PCI Express port of its own (every NVMe
 *   disk, and SATA controllers on some boards) goes away when the "Link
 *   Disable" bit of that port is set.  An operating system that changes
 *   the port's other settings keeps this bit as it is.
 *
 * - The SATA controller within Intel chipsets has no such port, but has
 *   an enable bit for each SATA port in its PCI configuration space
 *   ("Port Control and Status").  Intel describes these as "master
 *   on/off switches" that an operating system typically does not know.
 *
 * Neither switch survives a reset, so the disks are back when the PC
 * restarts.  They are also back after the PC has been asleep.
 *
 * Intel platforms can hide NVMe disks behind another controller ("RAID
 * mode" of the SATA controller, or VMD).  Those cannot be cut off, but
 * are reported, since an operating system with Intel's driver still
 * finds them.
 *
 */

/** PCI Express capabilities register */
#define PCI_EXP_FLAGS 0x02

/** PCI Express device/port type */
#define PCI_EXP_FLAGS_TYPE(flags) ( ( (flags) >> 4 ) & 0xf )

/** PCI Express root port */
#define PCI_EXP_TYPE_ROOT_PORT 0x4

/** PCI Express switch downstream port */
#define PCI_EXP_TYPE_DOWNSTREAM 0x6

/** PCI Express link control register */
#define PCI_EXP_LNKCTL 0x10

/** Link disable */
#define PCI_EXP_LNKCTL_LD 0x0010

/** Intel vendor ID */
#define DISKCUT_INTEL 0x8086

/** AHCI registers BAR */
#define AHCI_BAR 5

/** AHCI ports implemented register */
#define AHCI_PI 0x0c

/** AHCI port SATA status register */
#define AHCI_PxSSTS(port) ( 0x128 + ( 0x80 * (port) ) )

/** Device detection (within SATA status register) */
#define AHCI_PxSSTS_DET(ssts) ( (ssts) & 0xf )

/** No device detected */
#define AHCI_PxSSTS_DET_NONE 0x0

/** Interface disabled */
#define AHCI_PxSSTS_DET_OFFLINE 0x4

/** Intel AHCI vendor-specific capabilities register */
#define AHCI_VSCAP 0xa4

/** Controller can hide NVMe disks */
#define AHCI_VSCAP_REMAP 0x00000001UL

/** Intel AHCI hidden disks register */
#define AHCI_REMAP_CAP 0x800

/** Class code of a hidden disk */
#define AHCI_REMAP_DCC(disk) ( 0x888 + ( 0x80 * (disk) ) )

/** Maximum number of hidden disks */
#define AHCI_REMAP_MAX 3

/** PCI class code of an NVMe disk */
#define DISKCUT_CLASS_NVME 0x010802UL

/** Maximum time for a disk to disappear, in milliseconds */
#define DISKCUT_TIMEOUT_MS 1000

/** Reason for failure if a disk did not disappear */
static const char diskcut_ignored[] =
	"the hardware ignored the switch";

/** A layout of the Intel Port Control and Status register */
struct diskcut_pcs {
	/** Offset within PCI configuration space (dword-aligned) */
	unsigned int offset;
	/** Bit position of first port enabled bit */
	unsigned int enabled;
	/** Bit position of first port present bit */
	unsigned int present;
	/** Maximum number of ports */
	unsigned int count;
};

/** Known layouts of the Intel Port Control and Status register */
static const struct diskcut_pcs diskcut_pcs[] = {
	/* 16 bits at offset 0x92, for up to six ports */
	{ .offset = 0x90, .enabled = 16, .present = 24, .count = 6 },
	/* 32 bits at offset 0x94, on newer chipsets */
	{ .offset = 0x94, .enabled = 0, .present = 16, .count = 16 },
};

/**
 * Check for the SATA controller of an Intel chipset
 *
 * @v pci		Disk controller
 * @ret is_intel	This is the SATA controller of an Intel chipset
 */
static int diskcut_is_intel ( struct pci_device *pci ) {
	unsigned int slot = PCI_SLOT ( pci->busdevfn );

	return ( ( pci->vendor == DISKCUT_INTEL ) &&
		 ( PCI_BUS ( pci->busdevfn ) == 0 ) &&
		 ( ( slot == 0x17 ) || ( slot == 0x1f ) ) );
}

/**
 * Check for Intel VMD, which hides NVMe disks
 *
 * @v pci		Disk controller
 * @ret is_vmd		This is Intel VMD
 */
static int diskcut_is_vmd ( struct pci_device *pci ) {

	return ( ( pci->vendor == DISKCUT_INTEL ) &&
		 ( ( pci->class >> 8 ) == 0x0104 ) &&
		 ( ! diskcut_is_intel ( pci ) ) );
}

/**
 * Identify type of disk controller
 *
 * @v pci		PCI device
 * @ret type		Type of disk, or zero if not a disk controller
 */
static unsigned int diskcut_type ( struct pci_device *pci ) {

	switch ( pci->class >> 8 ) {
	case 0x0108:	/* NVMe */
		return DISKCUT_NVME;
	case 0x0101:	/* IDE (or SATA in compatibility mode) */
	case 0x0106:	/* SATA */
	case 0x0107:	/* SAS */
		return DISKCUT_SATA;
	case 0x0104:	/* RAID (or SATA in RAID mode, or VMD) */
		return ( diskcut_is_vmd ( pci ) ? DISKCUT_NVME : DISKCUT_SATA );
	default:
		return 0;
	}
}

/**
 * Get name of disk controller type
 *
 * @v pci		Disk controller
 * @ret name		Name
 */
static const char * diskcut_name ( struct pci_device *pci ) {

	switch ( pci->class >> 8 ) {
	case 0x0108:
		return "NVMe";
	case 0x0107:
		return "SAS";
	case 0x0104:
		return ( diskcut_is_vmd ( pci ) ? "Intel VMD" : "RAID" );
	default:
		return "SATA";
	}
}

/**
 * Find handle of PCI device
 *
 * @v pci		PCI device
 * @ret handle		EFI handle, or NULL if not found
 */
static EFI_HANDLE diskcut_handle ( struct pci_device *pci ) {
	EFI_BOOT_SERVICES *bs = efi_systab->BootServices;
	EFI_HANDLE *handles;
	EFI_HANDLE handle = NULL;
	UINTN num_handles;
	uint32_t busdevfn;
	unsigned int i;

	/* Find handle with a matching location */
	if ( bs->LocateHandleBuffer ( ByProtocol, &efi_pci_io_protocol_guid,
				      NULL, &num_handles, &handles ) != 0 )
		return NULL;
	for ( i = 0 ; i < num_handles ; i++ ) {
		if ( ( efipci_location ( handles[i], &busdevfn ) == 0 ) &&
		     ( busdevfn == pci->busdevfn ) ) {
			handle = handles[i];
			break;
		}
	}
	bs->FreePool ( handles );

	return handle;
}

/**
 * Check if iPXE itself was loaded from a disk on this controller
 *
 * @v handle		EFI handle of disk controller
 * @ret is_own		iPXE was loaded from this controller
 */
static int diskcut_is_own ( EFI_HANDLE handle ) {
	EFI_DEVICE_PATH_PROTOCOL *path;
	size_t len;

	if ( ( ! efi_loaded_image_path ) ||
	     ( efi_open ( handle, &efi_device_path_protocol_guid,
			  &path ) != 0 ) )
		return 0;
	len = efi_path_len ( path );
	return ( ( efi_path_len ( efi_loaded_image_path ) >= len ) &&
		 ( memcmp ( efi_loaded_image_path, path, len ) == 0 ) );
}

/**
 * Find PCI Express port that leads only to disks
 *
 * @v pci		Disk controller
 * @v types		Types of disk to cut off
 * @v port		PCI Express port to fill in
 * @v exp		PCI Express capability of port to fill in
 * @ret why		Reason for not using this port, or NULL if usable
 */
static const char * diskcut_find_port ( struct pci_device *pci,
					unsigned int types,
					struct pci_device *port, int *exp ) {
	static const char no_port[] = "it has no port of its own";
	struct pci_device other;
	uint32_t start = PCI_BUSDEVFN ( PCI_SEG ( pci->busdevfn ), 0, 0, 0 );
	uint32_t busdevfn;
	uint16_t flags;
	uint8_t secondary;
	uint8_t subordinate;

	/* Devices on the first bus have no port */
	if ( PCI_BUS ( pci->busdevfn ) == 0 )
		return no_port;

	/* Find bridge directly above this device */
	for ( busdevfn = start ; ; busdevfn++ ) {
		if ( ( pci_find_next ( port, &busdevfn ) != 0 ) ||
		     ( PCI_SEG ( busdevfn ) != PCI_SEG ( start ) ) )
			return no_port;
		if ( ( port->hdrtype & PCI_HEADER_TYPE_MASK ) !=
		     PCI_HEADER_TYPE_BRIDGE )
			continue;
		pci_read_config_byte ( port, PCI_SECONDARY, &secondary );
		if ( secondary == PCI_BUS ( pci->busdevfn ) )
			break;
	}
	pci_read_config_byte ( port, PCI_SUBORDINATE, &subordinate );

	/* Check that this is a port with a link that can be disabled */
	*exp = pci_find_capability ( port, PCI_CAP_ID_EXP );
	if ( ! *exp )
		return no_port;
	pci_read_config_word ( port, ( *exp + PCI_EXP_FLAGS ), &flags );
	if ( ( PCI_EXP_FLAGS_TYPE ( flags ) != PCI_EXP_TYPE_ROOT_PORT ) &&
	     ( PCI_EXP_FLAGS_TYPE ( flags ) != PCI_EXP_TYPE_DOWNSTREAM ) )
		return no_port;

	/* Check that nothing else would be cut off */
	for ( busdevfn = PCI_BUSDEVFN ( PCI_SEG ( start ), secondary, 0, 0 ) ;
	      ( ( pci_find_next ( &other, &busdevfn ) == 0 ) &&
		( PCI_SEG ( busdevfn ) == PCI_SEG ( start ) ) &&
		( PCI_BUS ( busdevfn ) <= subordinate ) ) ; busdevfn++ ) {
		if ( ! ( diskcut_type ( &other ) & types ) )
			return "it shares its port with another device";
	}

	return NULL;
}

/**
 * Cut off disk controller by disabling the link of its port
 *
 * @v pci		Disk controller
 * @v port		PCI Express port
 * @v exp		PCI Express capability of port
 * @ret why		Reason for failure, or NULL on success
 */
static const char * diskcut_link ( struct pci_device *pci,
				   struct pci_device *port, int exp ) {
	uint16_t lnkctl;
	uint16_t check;
	uint16_t vendor;
	unsigned int i;

	/* Disable link */
	pci_read_config_word ( port, ( exp + PCI_EXP_LNKCTL ), &lnkctl );
	pci_write_config_word ( port, ( exp + PCI_EXP_LNKCTL ),
				( lnkctl | PCI_EXP_LNKCTL_LD ) );

	/* Wait for disk controller to disappear */
	for ( i = 0 ; i < DISKCUT_TIMEOUT_MS ; i++ ) {
		mdelay ( 1 );
		pci_read_config_word ( port, ( exp + PCI_EXP_LNKCTL ),
				       &check );
		pci_read_config_word ( pci, PCI_VENDOR_ID, &vendor );
		if ( ( check & PCI_EXP_LNKCTL_LD ) && ( vendor == 0xffff ) )
			return NULL;
	}

	/* Restore original setting */
	pci_write_config_word ( port, ( exp + PCI_EXP_LNKCTL ), lnkctl );
	return diskcut_ignored;
}

/**
 * Read AHCI register
 *
 * @v pci_io		PCI I/O protocol
 * @v offset		Register offset
 * @ret value		Register value, or all ones on error
 */
static uint32_t diskcut_ahci_read ( EFI_PCI_IO_PROTOCOL *pci_io,
				    unsigned int offset ) {
	uint32_t value;

	if ( pci_io->Mem.Read ( pci_io, EfiPciIoWidthUint32, AHCI_BAR, offset,
				1, &value ) != 0 )
		return ~( ( uint32_t ) 0 );
	return value;
}

/**
 * Find SATA ports with a disk
 *
 * @v pci_io		PCI I/O protocol
 * @v ports		SATA ports to check
 * @ret disks		SATA ports with a disk
 */
static uint32_t diskcut_ahci_disks ( EFI_PCI_IO_PROTOCOL *pci_io,
				     uint32_t ports ) {
	uint32_t disks = 0;
	unsigned int det;
	unsigned int i;

	for ( i = 0 ; i < 32 ; i++ ) {
		if ( ! ( ports & ( 1UL << i ) ) )
			continue;
		det = AHCI_PxSSTS_DET ( diskcut_ahci_read ( pci_io,
							AHCI_PxSSTS ( i ) ) );
		if ( ( det != AHCI_PxSSTS_DET_NONE ) &&
		     ( det != AHCI_PxSSTS_DET_OFFLINE ) )
			disks |= ( 1UL << i );
	}

	return disks;
}

/**
 * Cut off disks by disabling the SATA ports of an Intel chipset
 *
 * @v pci		Disk controller
 * @v handle		EFI handle of disk controller
 * @v test		Only show what would be cut off
 * @ret why		Reason for failure, or NULL on success
 */
static const char * diskcut_intel ( struct pci_device *pci, EFI_HANDLE handle,
				    int test ) {
	static const char unknown[] = "this chipset is not known";
	const struct diskcut_pcs *pcs = NULL;
	EFI_PCI_IO_PROTOCOL *pci_io;
	uint32_t ports;
	uint32_t disks;
	uint32_t enabled;
	uint32_t present;
	uint32_t mask;
	uint32_t value;
	uint16_t saved;
	uint16_t check;
	unsigned int where;
	unsigned int i;
	int rc;

	/* Open PCI I/O protocol and make registers accessible */
	if ( ( rc = efi_open ( handle, &efi_pci_io_protocol_guid,
			       &pci_io ) ) != 0 )
		return strerror ( rc );
	pci_io->Attributes ( pci_io, EfiPciIoAttributeOperationEnable,
			     EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL );

	/* Find SATA ports with a disk */
	ports = diskcut_ahci_read ( pci_io, AHCI_PI );
	if ( ( ports == 0 ) || ( ports == ~( ( uint32_t ) 0 ) ) )
		return "its registers cannot be read";
	disks = diskcut_ahci_disks ( pci_io, ports );
	if ( ! disks ) {
		printf ( "no disks connected\n" );
		return NULL;
	}

	/* Identify register layout: the location of the register depends
	 * on the chipset.  Accept a location only if exactly one shows
	 * all ports that have a disk as being enabled and present.
	 */
	for ( i = 0 ; i < ( sizeof ( diskcut_pcs ) /
			    sizeof ( diskcut_pcs[0] ) ) ; i++ ) {
		mask = ( ( 1UL << diskcut_pcs[i].count ) - 1 );
		pci_read_config_dword ( pci, diskcut_pcs[i].offset, &value );
		enabled = ( ( value >> diskcut_pcs[i].enabled ) & mask );
		present = ( ( value >> diskcut_pcs[i].present ) & mask );
		DBGC ( pci, "DISKCUT " PCI_FMT " offset %#02x is %#08x for "
		       "ports %#x disks %#x\n", PCI_ARGS ( pci ),
		       diskcut_pcs[i].offset, value, ports, disks );
		if ( ( disks & ~enabled ) || ( disks & ~present ) ||
		     ( present & ~enabled ) )
			continue;
		if ( pcs )
			return unknown;
		pcs = &diskcut_pcs[i];
	}
	if ( ! pcs )
		return unknown;

	/* Stop here if nothing should be changed */
	if ( test ) {
		printf ( "can be cut off (ports %#x at %#02x)\n", disks,
			 ( pcs->offset + ( pcs->enabled / 8 ) ) );
		return NULL;
	}

	/* Make firmware let go of the disks */
	if ( ( rc = efi_disconnect ( handle, NULL ) ) != 0 )
		return strerror ( rc );
	pci_io->Attributes ( pci_io, EfiPciIoAttributeOperationEnable,
			     EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL );

	/* Disable all ports */
	mask = ( ( 1UL << pcs->count ) - 1 );
	where = ( pcs->offset + ( pcs->enabled / 8 ) );
	pci_read_config_word ( pci, where, &saved );
	pci_write_config_word ( pci, where, ( saved & ~mask ) );

	/* Wait for disks to disappear */
	for ( i = 0 ; i < DISKCUT_TIMEOUT_MS ; i++ ) {
		mdelay ( 1 );
		pci_read_config_word ( pci, where, &check );
		if ( ( ! ( check & mask ) ) &&
		     ( ! diskcut_ahci_disks ( pci_io, ports ) ) ) {
			printf ( "cut off (ports %#x at %#02x)\n",
				 disks, where );
			return NULL;
		}
	}

	/* Restore original setting, and let firmware use the disks again */
	pci_write_config_word ( pci, where, saved );
	efi_connect ( handle, NULL );
	return diskcut_ignored;
}

/**
 * Check if the SATA controller of an Intel chipset hides an NVMe disk
 *
 * @v pci		Disk controller
 * @ret hides		This controller hides an NVMe disk
 */
static int diskcut_hides_nvme ( struct pci_device *pci ) {
	EFI_PCI_IO_PROTOCOL *pci_io;
	EFI_HANDLE handle;
	uint32_t cap;
	unsigned int i;

	/* Open PCI I/O protocol and make registers accessible */
	handle = diskcut_handle ( pci );
	if ( ( ! handle ) ||
	     ( efi_open ( handle, &efi_pci_io_protocol_guid,
			  &pci_io ) != 0 ) )
		return 0;
	pci_io->Attributes ( pci_io, EfiPciIoAttributeOperationEnable,
			     EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL );

	/* Look for hidden disks.  Registers that do not exist read as
	 * all ones, which is not the class code of a disk.
	 */
	if ( ! ( diskcut_ahci_read ( pci_io, AHCI_VSCAP ) & AHCI_VSCAP_REMAP ))
		return 0;
	cap = diskcut_ahci_read ( pci_io, AHCI_REMAP_CAP );
	for ( i = 0 ; i < AHCI_REMAP_MAX ; i++ ) {
		if ( ( cap & ( 1UL << i ) ) &&
		     ( diskcut_ahci_read ( pci_io, AHCI_REMAP_DCC ( i ) ) ==
		       DISKCUT_CLASS_NVME ) )
			return 1;
	}

	return 0;
}

/**
 * Cut off disks on one controller
 *
 * @v pci		Disk controller
 * @v types		Types of disk to cut off
 * @v test		Only show what would be cut off
 * @ret why		Reason for failure, or NULL on success
 */
static const char * diskcut_one ( struct pci_device *pci, unsigned int types,
				  int test ) {
	const char *why;
	struct pci_device port;
	EFI_HANDLE handle;
	int exp;
	int rc;

	/* The disks behind VMD have a PCI bus of their own */
	if ( diskcut_is_vmd ( pci ) )
		return "it hides its disks";

	/* Never cut off the disk that iPXE itself was loaded from */
	handle = diskcut_handle ( pci );
	if ( ! handle )
		return "the firmware does not know it";
	if ( diskcut_is_own ( handle ) )
		return "iPXE was started from it";

	/* Use Intel chipset's port enable bits, if applicable */
	if ( diskcut_is_intel ( pci ) )
		return diskcut_intel ( pci, handle, test );

	/* Otherwise, disable link of the controller's own port */
	if ( ( why = diskcut_find_port ( pci, types, &port, &exp ) ) != NULL )
		return why;
	if ( test ) {
		printf ( "can be cut off (port " PCI_FMT ")\n",
			 PCI_ARGS ( &port ) );
		return NULL;
	}
	if ( ( rc = efi_disconnect ( handle, NULL ) ) != 0 )
		return strerror ( rc );
	if ( ( why = diskcut_link ( pci, &port, exp ) ) != NULL ) {
		/* Let firmware use the disk again */
		efi_connect ( handle, NULL );
		return why;
	}
	printf ( "cut off (port " PCI_FMT ")\n", PCI_ARGS ( &port ) );

	return NULL;
}

/**
 * Cut off internal disks
 *
 * @v types		Types of disk to cut off
 * @v test		Only show what would be cut off
 * @ret rc		Return status code
 */
int efi_diskcut ( unsigned int types, int test ) {
	struct pci_device pci;
	uint32_t busdevfn = 0;
	unsigned int type;
	const char *why;
	int rc = 0;

	/* Handle every disk controller, even if one of them fails */
	for ( ; pci_find_next ( &pci, &busdevfn ) == 0 ; busdevfn++ ) {
		type = diskcut_type ( &pci );
		if ( type & types ) {
			printf ( "%s controller " PCI_FMT " (%04x:%04x): ",
				 diskcut_name ( &pci ), PCI_ARGS ( &pci ),
				 pci.vendor, pci.device );
			if ( ( why = diskcut_one ( &pci, types,
						   test ) ) != NULL ) {
				printf ( "NOT cut off: %s\n", why );
				rc = -ENOTSUP;
			}
		}
		if ( type && ( types & DISKCUT_NVME ) &&
		     diskcut_is_intel ( &pci ) &&
		     diskcut_hides_nvme ( &pci ) ) {
			printf ( "NVMe disk behind " PCI_FMT ": NOT cut off: "
				 "the BIOS is in RAID mode\n",
				 PCI_ARGS ( &pci ) );
			rc = -ENOTSUP;
		}
	}

	return rc;
}
