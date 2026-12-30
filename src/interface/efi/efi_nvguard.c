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

/** @file
 *
 * EFI NVRAM guard
 *
 * A network-booted operating system can rewrite the PC's firmware
 * configuration.  Windows, for example, re-points the local "Windows
 * Boot Manager" boot entry at the network disk every time it starts
 * (when it mounts its system BCD store), so that the PC no longer
 * boots its own operating system by default.  It also leaves several
 * other variables behind.
 *
 * The NVRAM guard hooks the runtime variable services so that every
 * write to a non-volatile variable is held in a RAM-only shadow copy
 * instead of being written to flash.  The operating system reads its
 * own writes back for the rest of that boot and so behaves normally,
 * but nothing persists: after power-off the PC's NVRAM is exactly
 * what it was.  Writes to volatile variables pass through unchanged.
 *
 * The hook functions must outlive iPXE.  They are placed in their own
 * linker section (bounded by _nvguard_rt and _envguard_rt in the EFI
 * linker script), which is copied into runtime services code memory.
 * Code in that section is position-independent and refers only to
 * itself and, via a pointer stored within the section, to the state
 * structure in runtime services data memory.  Helpers are forcibly
 * inlined, and copy loops use volatile accesses so that the compiler
 * cannot turn them into calls to memcpy() and friends, which live
 * outside the section.
 *
 * An operating system that enforces the firmware's Memory Attributes
 * Table (such as Windows with Memory Integrity, also called HVCI)
 * runs only the runtime code that this table describes as read-only
 * and executable.  Firmware derives these attributes from the PE
 * images that it loaded, and EDK2 describes any other runtime code as
 * read-only and non-executable.  Windows then crashes (stop code
 * 0x7E) on its first call to a hook.  The NVRAM guard therefore
 * installs its own copy of the table, in which its code is
 * executable.  The firmware rebuilds its table whenever runtime
 * memory is allocated, and so the copy is renewed each time that the
 * table is reinstalled, and on exit from boot services.
 */

#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <ipxe/uaccess.h>
#include <ipxe/efi/efi.h>
#include <ipxe/efi/efi_nvguard.h>

#ifdef __x86_64__

/** Number of shadow slots */
#define NVGUARD_SLOTS 64

/** Maximum variable data length held in a shadow slot */
#define NVGUARD_DATA_LEN 4096

/** Maximum variable name length (in characters, including the NUL) */
#define NVGUARD_NAME_LEN 64

/** Number of log entries (must be a power of two) */
#define NVGUARD_LOG_LEN 128

/** State structure version */
#define NVGUARD_VERSION 3

/** Number of pages allocated for the Memory Attributes Table copy
 *
 * This provides room for several hundred entries.
 */
#define NVGUARD_MAT_PAGES 8

/** Memory Attributes Table GUID */
#define EFI_MEMORY_ATTRIBUTES_TABLE_GUID				\
	{ 0xdcfa911d, 0x26eb, 0x469f,					\
	  { 0xa2, 0x20, 0x38, 0xb7, 0xdc, 0x46, 0x12, 0x20 } }

/** Memory Attributes Table */
struct nvguard_mat {
	/** Version */
	UINT32 version;
	/** Number of entries */
	UINT32 count;
	/** Size of an entry */
	UINT32 desc_len;
	/** Flags (reserved in version 1) */
	UINT32 flags;
	/** Entries (each an EFI_MEMORY_DESCRIPTOR, plus any padding) */
	UINT8 desc[0];
} __attribute__ (( packed ));

/** All runtime code supports forward-edge control flow integrity */
#define NVGUARD_MAT_FORWARD_CFI 0x00000001UL

/** Log actions */
enum nvguard_action {
	/** Non-volatile write held in the shadow */
	NVGUARD_SHADOW_WRITE = 1,
	/** Deletion held in the shadow */
	NVGUARD_SHADOW_DELETE = 2,
	/** Volatile write passed through to the firmware */
	NVGUARD_PASSTHROUGH = 3,
	/** Write refused (no room in the shadow) */
	NVGUARD_REFUSED = 4,
};

/** A shadowed variable */
struct nvguard_slot {
	/** Vendor GUID */
	EFI_GUID guid;
	/** Name */
	CHAR16 name[NVGUARD_NAME_LEN];
	/** Attributes */
	UINT32 attrs;
	/** Data length */
	UINT32 len;
	/** Slot is in use */
	UINT8 used;
	/** Variable is deleted in the shadow */
	UINT8 deleted;
	/** Variable existed in the firmware when the slot was created */
	UINT8 real;
	/** Reserved */
	UINT8 reserved;
	/** Data */
	UINT8 data[NVGUARD_DATA_LEN];
};

/** A log entry */
struct nvguard_log {
	/** Sequence number */
	UINT32 seq;
	/** Attributes */
	UINT32 attrs;
	/** Data length */
	UINT32 len;
	/** Action (enum nvguard_action) */
	UINT32 action;
	/** Vendor GUID */
	EFI_GUID guid;
	/** Name (possibly truncated) */
	CHAR16 name[NVGUARD_NAME_LEN];
};

/** NVRAM guard state (in runtime services data memory) */
struct nvguard_state {
	/** Magic signature "DEVEPXEBOOTGUARD", for finding it in a memory dump */
	char magic[16];
	/** Structure version */
	UINT32 version;
	/** Number of slots */
	UINT32 slots;
	/** Size of a slot */
	UINT32 slot_len;
	/** Number of log entries */
	UINT32 log_len;
	/** Total number of log entries written */
	UINT32 log_next;
	/** Reserved */
	UINT32 reserved[3];
	/** Firmware GetVariable() */
	EFI_GET_VARIABLE get_variable;
	/** Firmware SetVariable() */
	EFI_SET_VARIABLE set_variable;
	/** Firmware GetNextVariableName() */
	EFI_GET_NEXT_VARIABLE_NAME get_next_variable_name;
	/** Firmware ConvertPointer() */
	EFI_CONVERT_POINTER convert_pointer;
	/** System table (valid only until exit from boot services) */
	EFI_SYSTEM_TABLE *systab;
	/** Memory Attributes Table copy (valid as for the system table) */
	struct nvguard_mat *mat;
	/** Memory Attributes Table GUID */
	EFI_GUID mat_guid;
	/** Start address of the runtime code */
	UINT64 code_start;
	/** End address of the runtime code */
	UINT64 code_end;
	/** Number of times the Memory Attributes Table was replaced */
	UINT32 mat_count;
	/** Reserved */
	UINT32 mat_reserved;
	/** Log */
	struct nvguard_log log[NVGUARD_LOG_LEN];
	/** Shadow slots */
	struct nvguard_slot slot[NVGUARD_SLOTS];
};

/** Place a function in the runtime section
 *
 * The stack protector is disabled because its guard value and failure
 * handler live outside the runtime section.
 */
#define __nvguard_rt \
	__attribute__ (( section ( ".text.nvguard_rt" ), noinline, noclone, \
			 no_stack_protector ))

/** Force a helper to be inlined into the runtime functions */
#define __nvguard_inline static inline __attribute__ (( always_inline ))

/* Pointer to the state, stored within the runtime section itself so
 * that code can reach it %rip-relative wherever the section is copied
 * to.  Defined in assembly: a C variable cannot share a section with
 * code.
 */
__asm__ ( ".section \".text.nvguard_rt\", \"ax\", %progbits\n\t"
	  ".balign 8\n\t"
	  "nvguard_rt_state:\n\t"
	  ".quad 0\n\t"
	  ".previous\n\t" );
extern struct nvguard_state *nvguard_rt_state;

/**
 * Copy memory (runtime section)
 *
 * @v dest		Destination
 * @v src		Source
 * @v len		Length
 */
__nvguard_inline void nvguard_copy ( void *dest, const void *src,
				     size_t len ) {
	volatile uint8_t *d = dest;
	const volatile uint8_t *s = src;

	while ( len-- )
		*(d++) = *(s++);
}

/**
 * Zero memory (runtime section)
 *
 * @v dest		Destination
 * @v len		Length
 */
__nvguard_inline void nvguard_zero ( void *dest, size_t len ) {
	volatile uint8_t *d = dest;

	while ( len-- )
		*(d++) = 0;
}

/**
 * Compare GUIDs (runtime section)
 *
 * @v a			GUID
 * @v b			GUID
 * @ret equal		GUIDs are equal
 */
__nvguard_inline int nvguard_guid_eq ( const EFI_GUID *a, const EFI_GUID *b ) {
	const volatile uint8_t *p = ( ( const void * ) a );
	const volatile uint8_t *q = ( ( const void * ) b );
	unsigned int i;

	for ( i = 0 ; i < sizeof ( *a ) ; i++ ) {
		if ( p[i] != q[i] )
			return 0;
	}
	return 1;
}

/**
 * Get string length (runtime section)
 *
 * @v string		String
 * @ret len		Length in characters, excluding the NUL
 */
__nvguard_inline size_t nvguard_strlen ( const CHAR16 *string ) {
	const volatile CHAR16 *s = string;
	size_t len = 0;

	while ( s[len] )
		len++;
	return len;
}

/**
 * Compare strings (runtime section)
 *
 * @v a			String
 * @v b			String
 * @ret equal		Strings are equal
 */
__nvguard_inline int nvguard_str_eq ( const CHAR16 *a, const CHAR16 *b ) {
	const volatile CHAR16 *p = a;
	const volatile CHAR16 *q = b;

	while ( *p && ( *p == *q ) ) {
		p++;
		q++;
	}
	return ( *p == *q );
}

/**
 * Record a log entry (runtime section)
 *
 * @v state		State
 * @v name		Variable name
 * @v guid		Vendor GUID
 * @v attrs		Attributes
 * @v len		Data length
 * @v action		Action
 */
__nvguard_inline void nvguard_log ( struct nvguard_state *state,
				    const CHAR16 *name, const EFI_GUID *guid,
				    UINT32 attrs, UINTN len,
				    unsigned int action ) {
	struct nvguard_log *log;
	size_t name_len;

	log = &state->log[ state->log_next & ( NVGUARD_LOG_LEN - 1 ) ];
	log->seq = state->log_next++;
	log->attrs = attrs;
	log->len = len;
	log->action = action;
	nvguard_copy ( &log->guid, guid, sizeof ( log->guid ) );
	name_len = nvguard_strlen ( name );
	if ( name_len >= NVGUARD_NAME_LEN )
		name_len = ( NVGUARD_NAME_LEN - 1 );
	nvguard_copy ( log->name, name, ( name_len * sizeof ( name[0] ) ) );
	log->name[name_len] = 0;
}

/**
 * Find shadow slot (runtime section)
 *
 * @v state		State
 * @v name		Variable name
 * @v guid		Vendor GUID
 * @ret slot		Shadow slot, or NULL
 */
__nvguard_inline struct nvguard_slot *
nvguard_find ( struct nvguard_state *state, const CHAR16 *name,
	       const EFI_GUID *guid ) {
	struct nvguard_slot *slot;
	unsigned int i;

	if ( ! ( name && guid ) )
		return NULL;
	for ( i = 0 ; i < NVGUARD_SLOTS ; i++ ) {
		slot = &state->slot[i];
		if ( slot->used && nvguard_guid_eq ( &slot->guid, guid ) &&
		     nvguard_str_eq ( slot->name, name ) )
			return slot;
	}
	return NULL;
}

/**
 * Create shadow slot holding the firmware's current value (runtime section)
 *
 * @v state		State
 * @v name		Variable name
 * @v guid		Vendor GUID
 * @ret slot		Shadow slot, or NULL
 */
__nvguard_inline struct nvguard_slot *
nvguard_create ( struct nvguard_state *state, CHAR16 *name, EFI_GUID *guid ) {
	struct nvguard_slot *slot;
	size_t name_len;
	unsigned int i;
	UINTN len;
	EFI_STATUS efirc;

	name_len = nvguard_strlen ( name );
	if ( name_len >= NVGUARD_NAME_LEN )
		return NULL;
	for ( i = 0 ; i < NVGUARD_SLOTS ; i++ ) {
		slot = &state->slot[i];
		if ( slot->used )
			continue;
		nvguard_zero ( slot, sizeof ( *slot ) );
		nvguard_copy ( &slot->guid, guid, sizeof ( slot->guid ) );
		nvguard_copy ( slot->name, name,
			       ( ( name_len + 1 ) * sizeof ( name[0] ) ) );
		len = sizeof ( slot->data );
		efirc = state->get_variable ( name, guid, &slot->attrs, &len,
					      slot->data );
		if ( efirc == EFI_NOT_FOUND ) {
			slot->real = 0;
			slot->deleted = 1;
			slot->len = 0;
		} else if ( efirc == 0 ) {
			slot->real = 1;
			slot->len = len;
		} else {
			/* Too large or unreadable */
			return NULL;
		}
		slot->used = 1;
		return slot;
	}
	return NULL;
}

/**
 * Check for a variable that exists only in the shadow (runtime section)
 *
 * @v slot		Shadow slot
 * @ret shadow_only	Variable exists only in the shadow
 */
__nvguard_inline int nvguard_shadow_only ( struct nvguard_slot *slot ) {
	return ( slot->used && ( ! slot->deleted ) && ( ! slot->real ) );
}

/**
 * Return name of next shadow-only variable (runtime section)
 *
 * @v state		State
 * @v start		First slot index to consider
 * @v len		Name buffer length
 * @v name		Name buffer
 * @v guid		Vendor GUID buffer
 * @ret efirc		EFI status code
 */
__nvguard_inline EFI_STATUS nvguard_next_shadow ( struct nvguard_state *state,
						  unsigned int start,
						  UINTN *len, CHAR16 *name,
						  EFI_GUID *guid ) {
	struct nvguard_slot *slot;
	unsigned int i;
	UINTN needed;

	for ( i = start ; i < NVGUARD_SLOTS ; i++ ) {
		slot = &state->slot[i];
		if ( ! nvguard_shadow_only ( slot ) )
			continue;
		needed = ( ( nvguard_strlen ( slot->name ) + 1 ) *
			   sizeof ( slot->name[0] ) );
		if ( *len < needed ) {
			*len = needed;
			return EFI_BUFFER_TOO_SMALL;
		}
		nvguard_copy ( name, slot->name, needed );
		nvguard_copy ( guid, &slot->guid, sizeof ( *guid ) );
		*len = needed;
		return 0;
	}
	return EFI_NOT_FOUND;
}

/**
 * Hooked GetVariable() (runtime section)
 *
 * @v name		Variable name
 * @v guid		Vendor GUID
 * @v attrs		Attributes to fill in
 * @v len		Data length
 * @v data		Data buffer
 * @ret efirc		EFI status code
 */
static EFI_STATUS EFIAPI __nvguard_rt
nvguard_rt_get_variable ( CHAR16 *name, EFI_GUID *guid, UINT32 *attrs,
			  UINTN *len, VOID *data ) {
	struct nvguard_state *state = nvguard_rt_state;
	struct nvguard_slot *slot;

	slot = nvguard_find ( state, name, guid );
	if ( ! slot )
		return state->get_variable ( name, guid, attrs, len, data );
	if ( slot->deleted )
		return EFI_NOT_FOUND;
	if ( ! len )
		return EFI_INVALID_PARAMETER;
	if ( attrs )
		*attrs = slot->attrs;
	if ( *len < slot->len ) {
		*len = slot->len;
		return EFI_BUFFER_TOO_SMALL;
	}
	if ( ! data )
		return EFI_INVALID_PARAMETER;
	nvguard_copy ( data, slot->data, slot->len );
	*len = slot->len;
	return 0;
}

/**
 * Hooked SetVariable() (runtime section)
 *
 * @v name		Variable name
 * @v guid		Vendor GUID
 * @v attrs		Attributes
 * @v len		Data length
 * @v data		Data
 * @ret efirc		EFI status code
 */
static EFI_STATUS EFIAPI __nvguard_rt
nvguard_rt_set_variable ( CHAR16 *name, EFI_GUID *guid, UINT32 attrs,
			  UINTN len, VOID *data ) {
	struct nvguard_state *state = nvguard_rt_state;
	struct nvguard_slot *slot;
	UINT32 access = ( EFI_VARIABLE_BOOTSERVICE_ACCESS |
			  EFI_VARIABLE_RUNTIME_ACCESS );
	int append;
	int delete;
	UINTN base;

	/* Leave malformed calls to the firmware to reject */
	if ( ! ( name && guid && name[0] ) )
		return state->set_variable ( name, guid, attrs, len, data );

	append = ( attrs & EFI_VARIABLE_APPEND_WRITE );
	delete = ( ( ! append ) && ( ( len == 0 ) || ! ( attrs & access ) ) );

	/* Find or create shadow slot, passing volatile writes through */
	slot = nvguard_find ( state, name, guid );
	if ( ! slot ) {
		if ( ( ! delete ) &&
		     ( ! ( attrs & EFI_VARIABLE_NON_VOLATILE ) ) ) {
			nvguard_log ( state, name, guid, attrs, len,
				      NVGUARD_PASSTHROUGH );
			return state->set_variable ( name, guid, attrs, len,
						     data );
		}
		slot = nvguard_create ( state, name, guid );
		if ( ! slot ) {
			nvguard_log ( state, name, guid, attrs, len,
				      NVGUARD_REFUSED );
			return EFI_OUT_OF_RESOURCES;
		}
		if ( delete && slot->real &&
		     ( ! ( slot->attrs & EFI_VARIABLE_NON_VOLATILE ) ) ) {
			/* Deleting a volatile variable: let it through */
			slot->used = 0;
			nvguard_log ( state, name, guid, attrs, len,
				      NVGUARD_PASSTHROUGH );
			return state->set_variable ( name, guid, attrs, len,
						     data );
		}
	}

	/* Handle deletion */
	if ( delete ) {
		nvguard_log ( state, name, guid, attrs, len,
			      NVGUARD_SHADOW_DELETE );
		if ( slot->deleted )
			return EFI_NOT_FOUND;
		slot->deleted = 1;
		slot->len = 0;
		return 0;
	}

	/* Handle write or append */
	if ( ! data )
		return EFI_INVALID_PARAMETER;
	base = ( ( append && ! slot->deleted ) ? slot->len : 0 );
	if ( ( base + len ) > sizeof ( slot->data ) ) {
		nvguard_log ( state, name, guid, attrs, len, NVGUARD_REFUSED );
		return EFI_OUT_OF_RESOURCES;
	}
	nvguard_copy ( &slot->data[base], data, len );
	slot->len = ( base + len );
	slot->attrs = ( attrs & ~EFI_VARIABLE_APPEND_WRITE );
	slot->deleted = 0;
	nvguard_log ( state, name, guid, attrs, len, NVGUARD_SHADOW_WRITE );
	return 0;
}

/**
 * Hooked GetNextVariableName() (runtime section)
 *
 * Variables deleted in the shadow are skipped, and variables that
 * exist only in the shadow are listed after the firmware's own, so
 * that enumeration matches what GetVariable() returns.
 *
 * Every call to the firmware gets the caller's full buffer length:
 * a successful call shrinks the length to the name it returned, so
 * after skipping a deleted variable a longer next name would
 * otherwise come back as EFI_BUFFER_TOO_SMALL with a length that the
 * caller's buffer already has.  (Windows' boot entry enumeration
 * fails on that, and its first-boot setup with it.)
 *
 * @v len		Name buffer length
 * @v name		Previous name, overwritten with the next
 * @v guid		Previous vendor GUID, overwritten with the next
 * @ret efirc		EFI status code
 */
static EFI_STATUS EFIAPI __nvguard_rt
nvguard_rt_get_next_variable_name ( UINTN *len, CHAR16 *name,
				    EFI_GUID *guid ) {
	struct nvguard_state *state = nvguard_rt_state;
	struct nvguard_slot *slot;
	EFI_STATUS efirc;
	UINTN size;

	if ( ! ( len && name && guid ) )
		return state->get_next_variable_name ( len, name, guid );
	size = *len;

	/* Continue through the shadow-only variables, if applicable */
	slot = nvguard_find ( state, name, guid );
	if ( slot && nvguard_shadow_only ( slot ) ) {
		return nvguard_next_shadow ( state,
					     ( ( slot - state->slot ) + 1 ),
					     len, name, guid );
	}

	/* Otherwise enumerate the firmware's variables */
	while ( 1 ) {
		*len = size;
		efirc = state->get_next_variable_name ( len, name, guid );
		if ( efirc == EFI_NOT_FOUND ) {
			*len = size;
			return nvguard_next_shadow ( state, 0, len, name, guid );
		}
		if ( efirc != 0 )
			return efirc;
		slot = nvguard_find ( state, name, guid );
		if ( ! ( slot && slot->deleted ) )
			return 0;
	}
}

/**
 * Convert pointers on the switch to virtual addressing (runtime section)
 *
 * The firmware converts the runtime services table, including the
 * entries that point at our hooks.  The saved firmware entry points
 * and our pointer to the state are ours to convert.
 *
 * @v event		Event
 * @v context		Event context
 */
static void EFIAPI __nvguard_rt
nvguard_rt_virtual ( EFI_EVENT event __unused, void *context __unused ) {
	struct nvguard_state *state = nvguard_rt_state;
	EFI_CONVERT_POINTER convert = state->convert_pointer;

	convert ( 0, ( ( void ** ) &state->get_variable ) );
	convert ( 0, ( ( void ** ) &state->set_variable ) );
	convert ( 0, ( ( void ** ) &state->get_next_variable_name ) );
	convert ( 0, ( ( void ** ) &nvguard_rt_state ) );
}

/**
 * Add entry to Memory Attributes Table copy (runtime section)
 *
 * @v mat		Memory Attributes Table copy
 * @v desc		Descriptor to copy
 * @v start		Start address
 * @v end		End address
 * @ret copy		Copied descriptor
 */
__nvguard_inline EFI_MEMORY_DESCRIPTOR *
nvguard_mat_add ( struct nvguard_mat *mat, const EFI_MEMORY_DESCRIPTOR *desc,
		  UINT64 start, UINT64 end ) {
	EFI_MEMORY_DESCRIPTOR *copy;

	copy = ( ( void * ) &mat->desc[ mat->count++ * mat->desc_len ] );
	nvguard_copy ( copy, desc, mat->desc_len );
	copy->PhysicalStart = start;
	copy->NumberOfPages = ( ( end - start ) >> EFI_PAGE_SHIFT );
	return copy;
}

/**
 * Describe runtime code in the Memory Attributes Table (runtime section)
 *
 * This is called (via the copy in runtime services code memory, since
 * iPXE itself may already have been unloaded) before exit from boot
 * services only.  It must not allocate memory, since that would
 * change the memory map.
 *
 * @v event		Event
 * @v context		Event context
 */
static void EFIAPI __nvguard_rt
nvguard_rt_mat ( EFI_EVENT event __unused, void *context __unused ) {
	struct nvguard_state *state = nvguard_rt_state;
	EFI_SYSTEM_TABLE *systab = state->systab;
	struct nvguard_mat *mat = state->mat;
	UINT64 code_start = state->code_start;
	UINT64 code_end = state->code_end;
	const struct nvguard_mat *fw = NULL;
	const EFI_MEMORY_DESCRIPTOR *desc;
	EFI_MEMORY_DESCRIPTOR *code;
	UINT64 start;
	UINT64 end;
	unsigned int added = 0;
	unsigned int i;
	UINTN max;

	/* Find the current table.  Do nothing if there is none, or if
	 * it is already our copy.  (The firmware may install an
	 * invalid pointer as a placeholder.)
	 */
	for ( i = 0 ; i < systab->NumberOfTableEntries ; i++ ) {
		if ( nvguard_guid_eq ( &systab->ConfigurationTable[i].VendorGuid,
				       &state->mat_guid ) ) {
			fw = systab->ConfigurationTable[i].VendorTable;
			break;
		}
	}
	if ( ( fw == NULL ) || ( fw == mat ) ||
	     ( ( ( intptr_t ) fw ) & ( sizeof ( UINT64 ) - 1 ) ) )
		return;

	/* Do nothing if the table is malformed, or too large to add
	 * the (at most two) extra entries
	 */
	if ( ( fw->count == 0 ) || ( fw->desc_len < sizeof ( *desc ) ) )
		return;
	max = ( ( ( NVGUARD_MAT_PAGES * EFI_PAGE_SIZE ) - sizeof ( *mat ) ) /
		fw->desc_len );
	if ( ( max < 2 ) || ( fw->count > ( max - 2 ) ) )
		return;

	/* Our code does not support forward-edge control flow integrity */
	mat->version = fw->version;
	mat->count = 0;
	mat->desc_len = fw->desc_len;
	mat->flags = ( fw->flags & ~NVGUARD_MAT_FORWARD_CFI );

	/* Copy entries, cutting out our code and adding it in order */
	for ( i = 0 ; i < fw->count ; i++ ) {
		desc = ( ( const void * ) &fw->desc[ i * fw->desc_len ] );
		start = desc->PhysicalStart;
		end = ( start + ( desc->NumberOfPages << EFI_PAGE_SHIFT ) );
		if ( ( end <= code_start ) || ( added && start >= code_end ) ) {
			nvguard_mat_add ( mat, desc, start, end );
			continue;
		}
		if ( start < code_start )
			nvguard_mat_add ( mat, desc, start, code_start );
		if ( ! added ) {
			code = nvguard_mat_add ( mat, desc, code_start,
						 code_end );
			code->Type = EfiRuntimeServicesCode;
			code->Attribute &= ~( EFI_MEMORY_XP | EFI_MEMORY_RP |
					      EFI_MEMORY_WP );
			code->Attribute |= ( EFI_MEMORY_RUNTIME |
					     EFI_MEMORY_RO );
			added = 1;
		}
		if ( end > code_end ) {
			nvguard_mat_add ( mat, desc,
					  ( ( start > code_end ) ?
					    start : code_end ), end );
		}
	}
	if ( ! added ) {
		desc = ( ( const void * ) fw->desc );
		code = nvguard_mat_add ( mat, desc, code_start, code_end );
		code->Type = EfiRuntimeServicesCode;
		code->Attribute = ( EFI_MEMORY_RUNTIME | EFI_MEMORY_RO );
	}

	/* Install our copy.  Replacing an existing configuration table
	 * does not allocate memory.
	 */
	if ( systab->BootServices->InstallConfigurationTable (
						&state->mat_guid, mat ) == 0 )
		state->mat_count++;
}

/** Start of runtime section (from the linker script) */
extern char _nvguard_rt[];

/** End of runtime section (from the linker script) */
extern char _envguard_rt[];

/** Memory Attributes Table GUID */
static EFI_GUID efi_nvguard_mat_guid = EFI_MEMORY_ATTRIBUTES_TABLE_GUID;

/** Marker variable vendor GUID */
static EFI_GUID efi_nvguard_guid = {
	0x5a1d6e0b, 0x7c3e, 0x4f42,
	{ 0x9b, 0x1a, 0x6d, 0x2e, 0x0c, 0x47, 0x8b, 0x13 }
};

/** Marker variable name */
static CHAR16 efi_nvguard_name[] = L"DevePxeNvGuard";

/** Marker variable (volatile, so it never reaches flash) */
struct efi_nvguard_marker {
	/** State structure version */
	UINT32 version;
	/** Reserved */
	UINT32 reserved;
	/** Physical address of the state */
	UINT64 state;
	/** Physical address of the runtime code */
	UINT64 code;
} __attribute__ (( packed ));

/**
 * Locate copy of a runtime section symbol
 *
 * @v code		Copy of the runtime section
 * @v symbol		Symbol in the runtime section
 * @ret copy		Corresponding address within the copy
 */
static void * efi_nvguard_copy_of ( void *code, void *symbol ) {

	return ( code + ( ( ( char * ) symbol ) - _nvguard_rt ) );
}

/**
 * Install NVRAM guard
 *
 * @ret state		Physical address of the guard state
 * @ret rc		Return status code
 */
int efi_nvguard_install ( physaddr_t *state_phys ) {
	EFI_BOOT_SERVICES *bs = efi_systab->BootServices;
	EFI_RUNTIME_SERVICES *rs = efi_systab->RuntimeServices;
	void *symbols[] = {
		nvguard_rt_get_variable, nvguard_rt_set_variable,
		nvguard_rt_get_next_variable_name, nvguard_rt_virtual,
		nvguard_rt_mat, &nvguard_rt_state,
	};
	size_t code_len = ( _envguard_rt - _nvguard_rt );
	struct efi_nvguard_marker marker;
	struct nvguard_state *state;
	EFI_PHYSICAL_ADDRESS code_addr;
	EFI_PHYSICAL_ADDRESS state_addr;
	EFI_PHYSICAL_ADDRESS mat_addr;
	EFI_EVENT virtual_event;
	EFI_EVENT mat_event;
	EFI_EVENT exit_event;
	EFI_EVENT_NOTIFY mat_notify;
	EFI_TPL tpl;
	UINT32 attrs;
	UINTN len;
	void *code;
	unsigned int i;
	EFI_STATUS efirc;
	int rc;

	/* Do nothing if a guard is already active (from this or an
	 * earlier iPXE in a chain)
	 */
	len = sizeof ( marker );
	if ( rs->GetVariable ( efi_nvguard_name, &efi_nvguard_guid, &attrs,
			       &len, &marker ) == 0 ) {
		DBGC ( &efi_nvguard_guid, "NVGUARD already active\n" );
		*state_phys = marker.state;
		return 0;
	}

	/* Check that the compiler kept everything in the runtime section */
	for ( i = 0 ; i < ( sizeof ( symbols ) / sizeof ( symbols[0] ) ) ;
	      i++ ) {
		if ( ( ( ( char * ) symbols[i] ) < _nvguard_rt ) ||
		     ( ( ( char * ) symbols[i] ) >= _envguard_rt ) ) {
			DBGC ( &efi_nvguard_guid, "NVGUARD symbol %d outside "
			       "runtime section\n", i );
			rc = -ENOTSUP;
			goto err_section;
		}
	}

	/* Allocate runtime code and state */
	if ( ( efirc = bs->AllocatePages ( AllocateAnyPages,
					   EfiRuntimeServicesCode,
					   EFI_SIZE_TO_PAGES ( code_len ),
					   &code_addr ) ) != 0 ) {
		rc = -EEFI ( efirc );
		goto err_alloc_code;
	}
	if ( ( efirc = bs->AllocatePages ( AllocateAnyPages,
					   EfiRuntimeServicesData,
					   EFI_SIZE_TO_PAGES ( sizeof ( *state ) ),
					   &state_addr ) ) != 0 ) {
		rc = -EEFI ( efirc );
		goto err_alloc_state;
	}
	if ( ( efirc = bs->AllocatePages ( AllocateAnyPages,
					   EfiBootServicesData,
					   NVGUARD_MAT_PAGES,
					   &mat_addr ) ) != 0 ) {
		rc = -EEFI ( efirc );
		goto err_alloc_mat;
	}
	code = phys_to_virt ( code_addr );
	state = phys_to_virt ( state_addr );

	/* Initialise state */
	memset ( state, 0, sizeof ( *state ) );
	memcpy ( state->magic, "DEVEPXEBOOTGUARD", sizeof ( state->magic ) );
	state->version = NVGUARD_VERSION;
	state->slots = NVGUARD_SLOTS;
	state->slot_len = sizeof ( state->slot[0] );
	state->log_len = NVGUARD_LOG_LEN;
	state->get_variable = rs->GetVariable;
	state->set_variable = rs->SetVariable;
	state->get_next_variable_name = rs->GetNextVariableName;
	state->convert_pointer = rs->ConvertPointer;
	state->systab = efi_systab;
	state->mat = phys_to_virt ( mat_addr );
	memcpy ( &state->mat_guid, &efi_nvguard_mat_guid,
		 sizeof ( state->mat_guid ) );
	state->code_start = code_addr;
	state->code_end = ( code_addr + ( EFI_SIZE_TO_PAGES ( code_len ) <<
					  EFI_PAGE_SHIFT ) );

	/* Copy runtime code, and point it at the state */
	memcpy ( code, _nvguard_rt, code_len );
	*( ( struct nvguard_state ** )
	   efi_nvguard_copy_of ( code, &nvguard_rt_state ) ) = state;

	/* Convert pointers on the switch to virtual addressing */
	if ( ( efirc = bs->CreateEvent ( EVT_SIGNAL_VIRTUAL_ADDRESS_CHANGE,
					 TPL_NOTIFY,
					 efi_nvguard_copy_of ( code,
							nvguard_rt_virtual ),
					 NULL, &virtual_event ) ) != 0 ) {
		rc = -EEFI ( efirc );
		goto err_virtual_event;
	}

	/* Describe the runtime code in the Memory Attributes Table,
	 * whenever the firmware reinstalls it and (in case the
	 * firmware does not signal this) on exit from boot services
	 */
	mat_notify = efi_nvguard_copy_of ( code, nvguard_rt_mat );
	if ( ( efirc = bs->CreateEventEx ( EVT_NOTIFY_SIGNAL, TPL_CALLBACK,
					   mat_notify, NULL,
					   &efi_nvguard_mat_guid,
					   &mat_event ) ) != 0 ) {
		rc = -EEFI ( efirc );
		goto err_mat_event;
	}
	if ( ( efirc = bs->CreateEvent ( EVT_SIGNAL_EXIT_BOOT_SERVICES,
					 TPL_CALLBACK, mat_notify, NULL,
					 &exit_event ) ) != 0 ) {
		rc = -EEFI ( efirc );
		goto err_exit_event;
	}
	tpl = bs->RaiseTPL ( TPL_CALLBACK );
	mat_notify ( NULL, NULL );
	bs->RestoreTPL ( tpl );

	/* Install hooks */
	tpl = bs->RaiseTPL ( TPL_HIGH_LEVEL );
	rs->GetVariable = efi_nvguard_copy_of ( code, nvguard_rt_get_variable );
	rs->SetVariable = efi_nvguard_copy_of ( code, nvguard_rt_set_variable );
	rs->GetNextVariableName =
		efi_nvguard_copy_of ( code, nvguard_rt_get_next_variable_name );
	rs->Hdr.CRC32 = 0;
	bs->CalculateCrc32 ( rs, rs->Hdr.HeaderSize, &rs->Hdr.CRC32 );
	bs->RestoreTPL ( tpl );

	/* Leave a volatile marker (passes through the guard) */
	memset ( &marker, 0, sizeof ( marker ) );
	marker.version = NVGUARD_VERSION;
	marker.state = state_addr;
	marker.code = code_addr;
	if ( ( efirc = rs->SetVariable ( efi_nvguard_name, &efi_nvguard_guid,
					 ( EFI_VARIABLE_BOOTSERVICE_ACCESS |
					   EFI_VARIABLE_RUNTIME_ACCESS ),
					 sizeof ( marker ), &marker ) ) != 0 ) {
		DBGC ( &efi_nvguard_guid, "NVGUARD could not set marker: "
		       "%s\n", strerror ( -EEFI ( efirc ) ) );
		/* Not fatal */
	}

	DBGC ( &efi_nvguard_guid, "NVGUARD active: %zd bytes of code at "
	       "%#08llx, state at %#08llx, attributes table %sreplaced\n",
	       code_len, ( ( unsigned long long ) code_addr ),
	       ( ( unsigned long long ) state_addr ),
	       ( state->mat_count ? "" : "not " ) );
	*state_phys = state_addr;
	return 0;

	bs->CloseEvent ( exit_event );
 err_exit_event:
	bs->CloseEvent ( mat_event );
 err_mat_event:
	bs->CloseEvent ( virtual_event );
 err_virtual_event:
	bs->FreePages ( mat_addr, NVGUARD_MAT_PAGES );
 err_alloc_mat:
	bs->FreePages ( state_addr, EFI_SIZE_TO_PAGES ( sizeof ( *state ) ) );
 err_alloc_state:
	bs->FreePages ( code_addr, EFI_SIZE_TO_PAGES ( code_len ) );
 err_alloc_code:
 err_section:
	return rc;
}

#else /* __x86_64__ */

/**
 * Install NVRAM guard
 *
 * @ret state		Physical address of the guard state
 * @ret rc		Return status code
 */
int efi_nvguard_install ( physaddr_t *state_phys __unused ) {

	/* Only implemented for x86_64 */
	return -ENOTSUP;
}

#endif /* __x86_64__ */
