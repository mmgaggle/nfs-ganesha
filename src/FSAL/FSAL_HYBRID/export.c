// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * vim:noexpandtab:shiftwidth=8:tabstop=8:
 *
 * Copyright contributors to the Ganesha project
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * -------------
 */

/*
 * FSAL_HYBRID/export.c -- export-level operations.
 *
 * Phase 1 stub: export_ops_init wires up only the methods needed for
 * the module to load.  Real bring-up (libcephfs ceph_create+mount,
 * librgw rgw_mount3 with optional STS, root-handle construction)
 * lands in Phase 1.1.
 */

#include "internal.h"
#include "FSAL/fsal_commonlib.h"

/* Placeholder: real impls land in Phase 1.1.  Until then export_ops
 * stays empty -- create_export rejects the export at the module level
 * before any of these can be invoked. */

void export_ops_init(struct export_ops *ops)
{
	/* Phase 1.1 will wire:
	 *   ops->release = release_export;
	 *   ops->lookup_path = lookup_path;
	 *   ops->wire_to_host = wire_to_host;
	 *   ops->create_handle = create_handle;
	 *   ops->get_fs_dynamic_info = get_dynamic_info;
	 *   ops->fs_supported_attrs = fs_supported_attrs;
	 *   ...
	 * For now we leave them defaulted by fsal_default_obj_ops_init
	 * up the stack.
	 */
	(void)ops;
}
