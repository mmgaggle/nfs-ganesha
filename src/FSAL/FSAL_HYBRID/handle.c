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
 * FSAL_HYBRID/handle.c -- fsal_obj_handle ops.
 *
 * Phase 1 stub: handle_ops_init currently leaves the ops vector with
 * its defaults from fsal_default_obj_ops_init.  Phase 1.2 wires up
 * lookup/readdir/getattrs (libcephfs passthrough) and Phase 1.3 wires
 * up open2/read2/close2 with stub-aware copy-up.
 */

#include "internal.h"

void handle_ops_init(struct fsal_obj_ops *ops)
{
	/* Phase 1.2 will wire:
	 *   ops->release = release;
	 *   ops->lookup = lookup;
	 *   ops->readdir = readdir;
	 *   ops->getattrs = getattrs;        (with stub size/mtime substitution)
	 *   ops->handle_to_wire = handle_to_wire;
	 *   ops->handle_to_key = handle_to_key;
	 *   ops->merge = merge;
	 * Phase 1.3 will wire:
	 *   ops->open2 = open2;              (stub detection happens here)
	 *   ops->read2 = read2;              (post-hydrate libcephfs read)
	 *   ops->close2 = close2;
	 *   ops->status2 / ops->reopen2 / ops->test_access etc.
	 */
	(void)ops;
}
