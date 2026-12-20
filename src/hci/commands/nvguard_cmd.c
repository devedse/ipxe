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

#include <stdio.h>
#include <string.h>
#include <getopt.h>
#include <ipxe/command.h>
#include <ipxe/parseopt.h>
#ifdef PLATFORM_efi
#include <ipxe/efi/efi_nvguard.h>
#endif

/** @file
 *
 * NVRAM guard command
 *
 * Keeps every non-volatile EFI variable write made from now on (by
 * iPXE, the firmware or the operating system that is booted next) in
 * a RAM-only shadow, so that the PC's NVRAM is left exactly as it
 * was.  A dummy command on non-EFI platforms, which have no EFI
 * variables to protect.
 *
 */

/** "nvguard" options */
struct nvguard_options {};

/** "nvguard" option list */
static struct option_descriptor nvguard_opts[] = {};

/** "nvguard" command descriptor */
static struct command_descriptor nvguard_cmd =
	COMMAND_DESC ( struct nvguard_options, nvguard_opts, 0, 0, NULL );

/**
 * The "nvguard" command
 *
 * @v argc		Argument count
 * @v argv		Argument list
 * @ret rc		Return status code
 */
static int nvguard_exec ( int argc, char **argv ) {
	struct nvguard_options opts;
#ifdef PLATFORM_efi
	physaddr_t state;
#endif
	int rc;

	/* Parse options */
	if ( ( rc = parse_options ( argc, argv, &nvguard_cmd, &opts ) ) != 0 )
		return rc;

#ifdef PLATFORM_efi
	/* Install guard */
	if ( ( rc = efi_nvguard_install ( &state ) ) != 0 ) {
		printf ( "Could not start NVRAM guard: %s\n", strerror ( rc ) );
		return rc;
	}
	printf ( "NVRAM guard active (state at %#08lx)\n",
		 ( ( unsigned long ) state ) );
#endif

	return 0;
}

/** "nvguard" command */
COMMAND ( nvguard, nvguard_exec );
