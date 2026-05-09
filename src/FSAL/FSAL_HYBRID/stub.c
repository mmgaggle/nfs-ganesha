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
 * Stub state lives in CephFS xattrs (see internal.h's
 * HYBRID_XATTR_* names).  Whether a file is "a stub" is decided by
 * the *presence* of user.s3files.stub: any value, including "1",
 * marks the inode as not-yet-hydrated.  copy_up.c removes that xattr
 * atomically with the rename-over-stub, so racing readers see either
 * the stub state or the hydrated state, never an inconsistent mix.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"
#include "FSAL/fsal_commonlib.h"

/* Read a stub xattr's value as a NUL-terminated string into `buf`.
 * Returns the byte length on success, -ENODATA when the xattr is
 * missing, or another negative errno on error. */
static int hybrid_read_xattr_str(struct hybrid_export *export,
				 struct Inode *i, const char *name,
				 char *buf, size_t buflen)
{
	UserPerm *perms;
	int rc;

	if (buflen == 0)
		return -EINVAL;
	perms = hybrid_user_cred2ceph(&op_ctx->creds);
	if (!perms)
		return -ENOMEM;
	rc = ceph_ll_getxattr(export->cmount, i, name, buf, buflen - 1, perms);
	ceph_userperm_destroy(perms);
	if (rc < 0)
		return rc;
	if ((size_t)rc >= buflen)
		rc = buflen - 1;
	buf[rc] = '\0';
	return rc;
}

/**
 * @brief Determine whether `h` is a stub.
 *
 * Caches the result in h->is_stub / h->stub_checked plus the cached
 * size/mtime.  Re-checked from the xattr on every call until the
 * stub bit transitions to false; once cleared, we trust the cache
 * for the lifetime of the handle (a hydrated file cannot revert).
 */
bool hybrid_handle_is_stub(struct hybrid_handle *h)
{
	char buf[HYBRID_MAX_S3_KEY];
	int rc;

	if (!h)
		return false;
	if (h->stub_checked && !h->is_stub)
		return false;	/* hydrated; never reverts */

	rc = hybrid_read_xattr_str(h->export, h->i, HYBRID_XATTR_STUB,
				   buf, sizeof(buf));
	if (rc < 0) {
		h->stub_checked = true;
		h->is_stub = false;
		return false;
	}

	h->is_stub = true;
	h->stub_checked = true;

	/* Pull the recorded size for stub-aware getattrs.  Best-effort:
	 * a missing/malformed size xattr just leaves stub_size at 0,
	 * which yields "stub of unknown size" -- still better than
	 * reporting the sparse-zero file body. */
	rc = hybrid_read_xattr_str(h->export, h->i, HYBRID_XATTR_SIZE,
				   buf, sizeof(buf));
	if (rc > 0) {
		uint64_t v = 0;
		if (sscanf(buf, "%" SCNu64, &v) == 1)
			h->stub_size = v;
	}

	rc = hybrid_read_xattr_str(h->export, h->i, HYBRID_XATTR_LAST_SYNC,
				   buf, sizeof(buf));
	if (rc > 0) {
		time_t t = hybrid_iso8601_to_time(buf);
		if (t > 0) {
			h->stub_mtime.tv_sec = t;
			h->stub_mtime.tv_nsec = 0;
		}
	}
	return true;
}

/**
 * @brief Read full stub metadata into caller-supplied buffers.
 *
 * Phase 1.3 uses this from copy_up.c to discover the S3 key + etag
 * before kicking off hydration.  Caller pre-checks is_stub.
 */
fsal_status_t hybrid_stub_read_meta(struct hybrid_handle *h,
				    char *s3_key, size_t s3_key_len,
				    uint64_t *size_out,
				    char *etag, size_t etag_len)
{
	int rc;
	char numbuf[HYBRID_MAX_SIZE_STR];

	if (!h || !s3_key || s3_key_len == 0)
		return fsalstat(ERR_FSAL_INVAL, EINVAL);

	rc = hybrid_read_xattr_str(h->export, h->i, HYBRID_XATTR_S3_KEY,
				   s3_key, s3_key_len);
	if (rc < 0)
		return hybrid2fsal_error(rc);

	if (etag && etag_len > 0) {
		rc = hybrid_read_xattr_str(h->export, h->i,
					   HYBRID_XATTR_ETAG, etag, etag_len);
		if (rc < 0 && rc != -ENODATA)
			return hybrid2fsal_error(rc);
		if (rc == -ENODATA)
			etag[0] = '\0';
	}

	if (size_out) {
		rc = hybrid_read_xattr_str(h->export, h->i,
					   HYBRID_XATTR_SIZE,
					   numbuf, sizeof(numbuf));
		if (rc < 0)
			return hybrid2fsal_error(rc);
		uint64_t v = 0;
		if (sscanf(numbuf, "%" SCNu64, &v) != 1)
			return fsalstat(ERR_FSAL_INVAL, EINVAL);
		*size_out = v;
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Atomically remove the stub marker from `h`'s inode.
 *
 * Called by copy_up.c after the hydrated data is durably in place.
 * Does NOT remove the s3_key/etag/size xattrs -- those stay so the
 * writeback reconciler (Phase 3) can identify the original S3 object
 * for conflict-detection purposes.
 */
fsal_status_t hybrid_stub_clear(struct hybrid_handle *h)
{
	UserPerm *perms;
	int rc;

	if (!h)
		return fsalstat(ERR_FSAL_INVAL, EINVAL);
	perms = hybrid_user_cred2ceph(&op_ctx->creds);
	if (!perms)
		return fsalstat(ERR_FSAL_NOMEM, ENOMEM);
	rc = ceph_ll_removexattr(h->export->cmount, h->i,
				 HYBRID_XATTR_STUB, perms);
	ceph_userperm_destroy(perms);
	if (rc < 0 && rc != -ENODATA)
		return hybrid2fsal_error(rc);

	h->stub_checked = true;
	h->is_stub = false;
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}
