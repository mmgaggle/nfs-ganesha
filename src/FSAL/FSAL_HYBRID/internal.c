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
 * FSAL_HYBRID/internal.c -- shared helpers.
 *
 * Phase 1 scope: error-mapping helper.  construct_handle and
 * deconstruct_handle land in Phase 1.1 alongside create_export.
 */

#include "internal.h"

/**
 * @brief Map a libcephfs / librgw negative errno to fsal_status_t.
 *
 * Both libraries return negative POSIX errnos directly; we reuse the
 * same conversion FSAL_CEPH and FSAL_RGW use.
 */
fsal_status_t hybrid2fsal_error(int errorcode)
{
	return fsalstat(posix2fsal_error(-errorcode), -errorcode);
}
