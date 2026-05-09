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
 * FSAL_HYBRID/stub.c -- stub xattr conventions.
 *
 * Phase 1 scope: declarations only.  Real implementations land in
 * Phase 1.3 alongside the open/read copy-up path.  See
 * doc/dev/radosgw/s3_files_hybrid_fsal.rst for the xattr schema.
 */

#include "internal.h"

bool hybrid_handle_is_stub(struct hybrid_handle *h)
{
	/* Phase 1.3: ceph_ll_getxattr(cmount, h->i, HYBRID_XATTR_STUB, ...).
	 * Cache the result in h->is_stub / h->stub_checked under a per-
	 * handle lock; invalidate on rename / truncate / write completion. */
	(void)h;
	return false;
}

fsal_status_t hybrid_stub_read_meta(struct hybrid_handle *h,
				    char *s3_key, size_t s3_key_len,
				    uint64_t *size_out,
				    char *etag, size_t etag_len)
{
	(void)h;
	(void)s3_key;
	(void)s3_key_len;
	(void)size_out;
	(void)etag;
	(void)etag_len;
	return fsalstat(ERR_FSAL_NOTSUPP, ENOTSUP);
}

fsal_status_t hybrid_stub_clear(struct hybrid_handle *h)
{
	(void)h;
	return fsalstat(ERR_FSAL_NOTSUPP, ENOTSUP);
}
