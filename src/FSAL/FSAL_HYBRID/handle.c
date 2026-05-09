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
 * Phase 1.2: libcephfs passthrough for the metadata path (lookup,
 * readdir, getattrs) plus the wire-handle plumbing (handle_to_wire,
 * handle_to_key).  getattrs is stub-aware: when an inode carries the
 * user.s3files.stub xattr, we substitute the recorded size and last-
 * sync mtime so `ls -l` reports the user-meaningful values rather
 * than the sparse-zero file body.  Phase 1.3 wires open2/read2/close2
 * with copy-up.
 */

#include <string.h>
#include <sys/stat.h>

#include "fsal.h"
#include "fsal_types.h"
#include "fsal_api.h"
#include "FSAL/fsal_commonlib.h"
#include "internal.h"

/* Same minimal mask we use during create_export for the root inode.
 * Phase 1.3 may switch read paths to CEPH_STATX_ATTR_MASK once we
 * need full attr fetches per request. */
#ifndef HYBRID_STATX_HANDLE_MASK
#define HYBRID_STATX_HANDLE_MASK (CEPH_STATX_INO)
#endif
#define HYBRID_STATX_ATTR_MASK	\
	(CEPH_STATX_BASIC_STATS | CEPH_STATX_BTIME | CEPH_STATX_VERSION)

/*-----------------------------------------------------------------------------
 * release: drop a handle reference.
 *---------------------------------------------------------------------------*/

static void hybrid_fsal_release(struct fsal_obj_handle *obj_hdl)
{
	struct hybrid_handle *obj =
		container_of(obj_hdl, struct hybrid_handle, handle);
	struct hybrid_export *export =
		container_of(op_ctx->fsal_export, struct hybrid_export,
			     export);

	/* Don't free the root handle here -- release_export owns it. */
	if (obj == export->root)
		return;

	deconstruct_handle(obj);
}

/*-----------------------------------------------------------------------------
 * lookup: name -> hybrid_handle.
 *---------------------------------------------------------------------------*/

static fsal_status_t hybrid_fsal_lookup(struct fsal_obj_handle *dir_pub,
					const char *path,
					struct fsal_obj_handle **obj_pub,
					struct fsal_attrlist *attrs_out)
{
	struct hybrid_export *export =
		container_of(op_ctx->fsal_export, struct hybrid_export,
			     export);
	struct hybrid_handle *dir =
		container_of(dir_pub, struct hybrid_handle, handle);
	struct hybrid_handle *obj = NULL;
	struct ceph_statx stx;
	struct Inode *i = NULL;
	UserPerm *perms;
	unsigned want = attrs_out ? HYBRID_STATX_ATTR_MASK
				  : HYBRID_STATX_HANDLE_MASK;
	int rc;

	memset(&stx, 0, sizeof(stx));
	perms = hybrid_user_cred2ceph(&op_ctx->creds);
	if (!perms)
		return fsalstat(ERR_FSAL_NOMEM, ENOMEM);

	rc = ceph_ll_lookup(export->cmount, dir->i, path, &i, &stx,
			    want, /*flags=*/0, perms);
	ceph_userperm_destroy(perms);
	if (rc < 0)
		return hybrid2fsal_error(rc);

	construct_handle(export, i, &stx, &obj);
	*obj_pub = &obj->handle;

	if (attrs_out) {
		hybrid_statx_to_attrs(&stx, attrs_out);
		/* Stub-aware substitution mirrors getattrs below. */
		if (obj->handle.type == REGULAR_FILE &&
		    hybrid_handle_is_stub(obj)) {
			if (obj->stub_size > 0) {
				attrs_out->filesize = obj->stub_size;
				FSAL_SET_MASK(attrs_out->valid_mask,
					      ATTR_SIZE);
			}
			if (obj->stub_mtime.tv_sec > 0) {
				attrs_out->mtime = obj->stub_mtime;
				FSAL_SET_MASK(attrs_out->valid_mask,
					      ATTR_MTIME);
			}
		}
	}
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/*-----------------------------------------------------------------------------
 * readdir: enumerate directory contents.
 *
 * Uses ceph_ll_opendir / ceph_readdirplus_r / ceph_ll_releasedir.
 * Each entry is materialized into a hybrid_handle and passed to the
 * callback.  Phase 1.2 does not synthesize "." or ".." (libcephfs
 * does that for us).
 *---------------------------------------------------------------------------*/

static fsal_status_t hybrid_fsal_readdir(struct fsal_obj_handle *dir_pub,
					 fsal_cookie_t *whence, void *dir_state,
					 fsal_readdir_cb cb, attrmask_t attrmask,
					 bool *eof)
{
	struct hybrid_export *export =
		container_of(op_ctx->fsal_export, struct hybrid_export,
			     export);
	struct hybrid_handle *dir =
		container_of(dir_pub, struct hybrid_handle, handle);
	struct ceph_dir_result *dir_desc = NULL;
	uint64_t start = whence ? *whence : 0;
	UserPerm *perms;
	int rc;

	*eof = false;
	perms = hybrid_user_cred2ceph(&op_ctx->creds);
	if (!perms)
		return fsalstat(ERR_FSAL_NOMEM, ENOMEM);

	rc = ceph_ll_opendir(export->cmount, dir->i, &dir_desc, perms);
	if (rc < 0) {
		ceph_userperm_destroy(perms);
		return hybrid2fsal_error(rc);
	}

	if (start)
		ceph_seekdir(export->cmount, dir_desc, start);

	while (true) {
		struct dirent de;
		struct ceph_statx stx;
		struct Inode *child_i = NULL;
		struct hybrid_handle *child = NULL;
		struct fsal_attrlist attrs;
		enum fsal_dir_result cb_result;
		uint64_t cookie;

		memset(&de, 0, sizeof(de));
		memset(&stx, 0, sizeof(stx));
		rc = ceph_readdirplus_r(export->cmount, dir_desc, &de, &stx,
					HYBRID_STATX_ATTR_MASK, /*flags=*/0,
					&child_i);
		if (rc < 0) {
			ceph_ll_releasedir(export->cmount, dir_desc);
			ceph_userperm_destroy(perms);
			return hybrid2fsal_error(rc);
		}
		if (rc == 0) {
			*eof = true;
			break;
		}

		/* Skip "." and "..". */
		if (de.d_name[0] == '.' &&
		    (de.d_name[1] == '\0' ||
		     (de.d_name[1] == '.' && de.d_name[2] == '\0'))) {
			if (child_i)
				(void)ceph_ll_put(export->cmount, child_i);
			continue;
		}

		cookie = ceph_telldir(export->cmount, dir_desc);

		construct_handle(export, child_i, &stx, &child);

		fsal_prepare_attrs(&attrs, attrmask);
		hybrid_statx_to_attrs(&stx, &attrs);
		if (child->handle.type == REGULAR_FILE &&
		    hybrid_handle_is_stub(child)) {
			if (child->stub_size > 0)
				attrs.filesize = child->stub_size;
			if (child->stub_mtime.tv_sec > 0)
				attrs.mtime = child->stub_mtime;
		}

		cb_result = cb(de.d_name, &child->handle, &attrs, dir_state,
			       cookie);
		fsal_release_attrs(&attrs);
		if (cb_result >= DIR_TERMINATE)
			break;
	}

	ceph_ll_releasedir(export->cmount, dir_desc);
	ceph_userperm_destroy(perms);
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/*-----------------------------------------------------------------------------
 * getattrs: stub-aware stat.
 *---------------------------------------------------------------------------*/

static fsal_status_t hybrid_fsal_getattrs(struct fsal_obj_handle *handle_pub,
					  struct fsal_attrlist *attrs)
{
	struct hybrid_export *export =
		container_of(op_ctx->fsal_export, struct hybrid_export,
			     export);
	struct hybrid_handle *h =
		container_of(handle_pub, struct hybrid_handle, handle);
	struct ceph_statx stx;
	UserPerm *perms;
	int rc;

	memset(&stx, 0, sizeof(stx));
	perms = hybrid_user_cred2ceph(&op_ctx->creds);
	if (!perms)
		return fsalstat(ERR_FSAL_NOMEM, ENOMEM);

	rc = ceph_ll_getattr(export->cmount, h->i, &stx,
			     HYBRID_STATX_ATTR_MASK, /*flags=*/0, perms);
	ceph_userperm_destroy(perms);
	if (rc < 0)
		return hybrid2fsal_error(rc);

	hybrid_statx_to_attrs(&stx, attrs);

	/* Stub-aware substitution: a stub's CephFS body is sparse-zero,
	 * but NFS clients want the size/mtime they recorded at stub-
	 * creation time.  We do this AFTER the libcephfs getattr so
	 * everything else (mode, owner, ctime, etc.) is authoritative
	 * from the inode. */
	if (handle_pub->type == REGULAR_FILE && hybrid_handle_is_stub(h)) {
		if (h->stub_size > 0) {
			attrs->filesize = h->stub_size;
			FSAL_SET_MASK(attrs->valid_mask, ATTR_SIZE);
		}
		if (h->stub_mtime.tv_sec > 0) {
			attrs->mtime = h->stub_mtime;
			FSAL_SET_MASK(attrs->valid_mask, ATTR_MTIME);
		}
	}
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/*-----------------------------------------------------------------------------
 * Wire handle plumbing.
 *---------------------------------------------------------------------------*/

static void hybrid_fsal_handle_to_key(struct fsal_obj_handle *handle_pub,
				      struct gsh_buffdesc *fh_desc)
{
	struct hybrid_handle *h =
		container_of(handle_pub, struct hybrid_handle, handle);

	fh_desc->addr = &h->key;
	fh_desc->len = sizeof(h->key);
}

static fsal_status_t hybrid_fsal_handle_to_wire(
	const struct fsal_obj_handle *handle_pub,
	fsal_digesttype_t output_type, struct gsh_buffdesc *fh_desc)
{
	const struct hybrid_handle *h =
		container_of(handle_pub, const struct hybrid_handle, handle);

	switch (output_type) {
	case FSAL_DIGEST_NFSV3:
	case FSAL_DIGEST_NFSV4:
		if (fh_desc->len < sizeof(h->key.hhdl))
			return fsalstat(ERR_FSAL_TOOSMALL,
					sizeof(h->key.hhdl));
		memcpy(fh_desc->addr, &h->key.hhdl, sizeof(h->key.hhdl));
		fh_desc->len = sizeof(h->key.hhdl);
		return fsalstat(ERR_FSAL_NO_ERROR, 0);
	default:
		return fsalstat(ERR_FSAL_SERVERFAULT, 0);
	}
}

void handle_ops_init(struct fsal_obj_ops *ops)
{
	fsal_default_obj_ops_init(ops);
	ops->release = hybrid_fsal_release;
	ops->lookup = hybrid_fsal_lookup;
	ops->readdir = hybrid_fsal_readdir;
	ops->getattrs = hybrid_fsal_getattrs;
	ops->handle_to_key = hybrid_fsal_handle_to_key;
	ops->handle_to_wire = hybrid_fsal_handle_to_wire;
	/* open2/read2/close2 land in Phase 1.3 with stub copy-up. */
}
