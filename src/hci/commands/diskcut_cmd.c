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
#include <getopt.h>
#include <ipxe/command.h>
#include <ipxe/parseopt.h>
#ifdef PLATFORM_efi
#include <ipxe/efi/efi_diskcut.h>
#endif

/** @file
 *
 * Internal disk cut-off command
 *
 * Switches off the connections of the PC's own NVMe and SATA disks, so
 * that the operating system that is booted next cannot find them.
 * Nothing is written to the disks.  The connections come back when the
 * PC restarts.
 *
 */

/** "diskcut" options */
struct diskcut_options {
	/** Cut off only NVMe disks */
	int nvme;
	/** Cut off only SATA (and SAS and RAID) disks */
	int sata;
	/** Only show what would be cut off */
	int test;
};

/** "diskcut" option list */
static struct option_descriptor diskcut_opts[] = {
	OPTION_DESC ( "nvme", 'n', no_argument,
		      struct diskcut_options, nvme, parse_flag ),
	OPTION_DESC ( "sata", 's', no_argument,
		      struct diskcut_options, sata, parse_flag ),
	OPTION_DESC ( "test", 't', no_argument,
		      struct diskcut_options, test, parse_flag ),
};

/** "diskcut" command descriptor */
static struct command_descriptor diskcut_cmd =
	COMMAND_DESC ( struct diskcut_options, diskcut_opts, 0, 0, NULL );

/**
 * The "diskcut" command
 *
 * @v argc		Argument count
 * @v argv		Argument list
 * @ret rc		Return status code
 */
static int diskcut_exec ( int argc, char **argv ) {
	struct diskcut_options opts;
#ifdef PLATFORM_efi
	unsigned int types = 0;
#endif
	int rc;

	/* Parse options */
	if ( ( rc = parse_options ( argc, argv, &diskcut_cmd, &opts ) ) != 0 )
		return rc;

#ifdef PLATFORM_efi
	/* Cut off all types of disk unless told otherwise */
	if ( opts.nvme )
		types |= DISKCUT_NVME;
	if ( opts.sata )
		types |= DISKCUT_SATA;
	if ( ! types )
		types = ( DISKCUT_NVME | DISKCUT_SATA );

	/* Cut off disks */
	if ( ( rc = efi_diskcut ( types, opts.test ) ) != 0 ) {
		printf ( "Not every internal disk is cut off\n" );
		return rc;
	}

	return 0;
#else
	printf ( "Cutting off internal disks needs UEFI\n" );
	return -ENOTSUP;
#endif
}

/** "diskcut" command */
COMMAND ( diskcut, diskcut_exec );
