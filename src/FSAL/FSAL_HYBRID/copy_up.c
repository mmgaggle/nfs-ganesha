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
 * FSAL_HYBRID/copy_up.c -- inline hydration of stubs.
 *
 * Phase 1.3 will fill this in.  The shape (per
 * doc/dev/radosgw/s3_files_hybrid_fsal.rst):
 *
 *   1. Read user.s3files.s3_key from the stub inode.
 *   2. Open the bucket-side object via librgw (rgw_lookup +
 *      rgw_open against the per-export rgw_fs).
 *   3. Open a sibling temp file in the same parent directory via
 *      libcephfs (ceph_ll_create with O_EXCL, hidden name pattern
 *      ".s3files-staging-<rand>").
 *   4. Stream chunks: rgw_read -> ceph_ll_write loop until EOF.
 *   5. ceph_ll_fsync the temp inode.
 *   6. ceph_ll_rename(temp -> stub).  Same-directory rename, atomic
 *      against concurrent NFS readers.
 *   7. ceph_ll_removexattr(post-rename inode, HYBRID_XATTR_STUB).
 *      The stub xattr ONLY clears after data is durably in cephfs;
 *      this is the load-bearing invariant for crash recovery.
 *   8. Update the cached h->is_stub / h->stub_checked state.
 *   9. Return.  The caller (open2) then proceeds against the now-
 *      hydrated inode like any other libcephfs file.
 *
 * Failure modes that need explicit handling:
 *   - rgw_read errors mid-stream: unlink temp, leave stub intact.
 *   - ceph_ll_rename fails (e.g. parent ENOSPC): unlink temp, leave
 *     stub intact, return ENOSPC up to the NFS client.
 *   - removexattr fails after rename: log, return success anyway --
 *     the data is now correct, the stale stub xattr will be cleaned
 *     up by the next is_stub() check (which reads file size and
 *     confirms data is present).
 */

#include "internal.h"

fsal_status_t hybrid_hydrate_stub(struct hybrid_handle *h)
{
	(void)h;
	return fsalstat(ERR_FSAL_NOTSUPP, ENOTSUP);
}
