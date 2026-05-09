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
 */

#include <time.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "internal.h"
#include "FSAL/fsal_commonlib.h"
#include "fsal_convert.h"
#include "abstract_mem.h"

/**
 * @brief Map a libcephfs / librgw negative errno to fsal_status_t.
 */
fsal_status_t hybrid2fsal_error(int errorcode)
{
	return fsalstat(posix2fsal_error(-errorcode), -errorcode);
}

/**
 * @brief Convert op_ctx->creds into a libcephfs UserPerm.
 *
 * Caller must release the returned UserPerm via
 * ceph_userperm_destroy().  Returns NULL on OOM.
 */
UserPerm *hybrid_user_cred2ceph(const struct user_cred *c)
{
	return ceph_userperm_new(c->caller_uid, c->caller_gid,
				 c->caller_glen, c->caller_garray);
}

/**
 * @brief Convert a ceph_statx into fsal_attrlist.
 *
 * The mapping is the FSAL_CEPH subset that matters for the file-API
 * workloads on top of the hybrid FSAL: type, size, mode, owner/group,
 * atime/mtime/ctime, nlink, fileid.  Stub-aware size/mtime
 * substitution happens in handle.c::getattrs, NOT here.
 */
void hybrid_statx_to_attrs(const struct ceph_statx *stx,
			   struct fsal_attrlist *out)
{
	if (!out)
		return;
	FSAL_SET_MASK(out->valid_mask, ATTR_TYPE);
	switch (stx->stx_mode & S_IFMT) {
	case S_IFREG:
		out->type = REGULAR_FILE;
		break;
	case S_IFDIR:
		out->type = DIRECTORY;
		break;
	case S_IFLNK:
		out->type = SYMBOLIC_LINK;
		break;
	case S_IFCHR:
		out->type = CHARACTER_FILE;
		break;
	case S_IFBLK:
		out->type = BLOCK_FILE;
		break;
	case S_IFIFO:
		out->type = FIFO_FILE;
		break;
	case S_IFSOCK:
		out->type = SOCKET_FILE;
		break;
	default:
		out->type = NO_FILE_TYPE;
		break;
	}
	FSAL_SET_MASK(out->valid_mask, ATTR_SIZE);
	out->filesize = stx->stx_size;
	FSAL_SET_MASK(out->valid_mask, ATTR_SPACEUSED);
	out->spaceused = (uint64_t)stx->stx_blocks * 512;
	FSAL_SET_MASK(out->valid_mask, ATTR_MODE);
	out->mode = stx->stx_mode & ~S_IFMT;
	FSAL_SET_MASK(out->valid_mask, ATTR_OWNER);
	out->owner = stx->stx_uid;
	FSAL_SET_MASK(out->valid_mask, ATTR_GROUP);
	out->group = stx->stx_gid;
	FSAL_SET_MASK(out->valid_mask, ATTR_NUMLINKS);
	out->numlinks = stx->stx_nlink;
	FSAL_SET_MASK(out->valid_mask, ATTR_FILEID);
	out->fileid = stx->stx_ino;
	FSAL_SET_MASK(out->valid_mask, ATTR_RAWDEV);
	out->rawdev.major = major(stx->stx_rdev);
	out->rawdev.minor = minor(stx->stx_rdev);
	FSAL_SET_MASK(out->valid_mask, ATTR_ATIME);
	out->atime.tv_sec = stx->stx_atime.tv_sec;
	out->atime.tv_nsec = stx->stx_atime.tv_nsec;
	FSAL_SET_MASK(out->valid_mask, ATTR_MTIME);
	out->mtime.tv_sec = stx->stx_mtime.tv_sec;
	out->mtime.tv_nsec = stx->stx_mtime.tv_nsec;
	FSAL_SET_MASK(out->valid_mask, ATTR_CTIME);
	out->ctime.tv_sec = stx->stx_ctime.tv_sec;
	out->ctime.tv_nsec = stx->stx_ctime.tv_nsec;
	FSAL_SET_MASK(out->valid_mask, ATTR_CHANGE);
	out->change = (uint64_t)stx->stx_ctime.tv_sec * 1000000000ULL +
		      stx->stx_ctime.tv_nsec;
}

/**
 * @brief Allocate and initialize a hybrid_handle wrapping an Inode*.
 *
 * Caller transfers ownership of `i` (the libcephfs Inode reference)
 * to the handle.
 */
void construct_handle(struct hybrid_export *export, struct Inode *i,
		      struct ceph_statx *stx, struct hybrid_handle **obj)
{
	struct hybrid_handle *h = gsh_calloc(1, sizeof(struct hybrid_handle));
	object_file_type_t type;

	switch (stx->stx_mode & S_IFMT) {
	case S_IFDIR:
		type = DIRECTORY;
		break;
	case S_IFLNK:
		type = SYMBOLIC_LINK;
		break;
	case S_IFCHR:
		type = CHARACTER_FILE;
		break;
	case S_IFBLK:
		type = BLOCK_FILE;
		break;
	case S_IFIFO:
		type = FIFO_FILE;
		break;
	case S_IFSOCK:
		type = SOCKET_FILE;
		break;
	default:
		type = REGULAR_FILE;
		break;
	}

	h->i = i;
	h->export = export;
	h->up_ops = export->export.up_ops;
	h->stub_checked = false;
	h->is_stub = false;
	h->stub_size = 0;
	memset(&h->stub_mtime, 0, sizeof(h->stub_mtime));

	/* Wire-handle key: (ino, snap=0, fscid, export_id) for now.  Snap
	 * support lands when CephFS snapshot semantics are exposed. */
	memset(&h->key, 0, sizeof(h->key));
	h->key.hhdl.ino = stx->stx_ino;
	h->key.hhdl.snap = 0;
	h->key.hhdl.fscid = export->ceph_fscid;
	h->key.export_id = export->export.export_id;

	fsal_obj_handle_init(&h->handle, &export->export, type,
			     /*allocate_state=*/true);
	h->handle.obj_ops = &HYBRIDFSM.handle_ops;
	h->handle.fsid.major = export->ceph_fscid;
	h->handle.fsid.minor = 0;
	h->handle.fileid = stx->stx_ino;

	*obj = h;
}

/**
 * @brief Tear down a hybrid_handle.
 *
 * Drops the libcephfs Inode reference and frees the handle.
 */
void deconstruct_handle(struct hybrid_handle *h)
{
	if (!h)
		return;
	if (h->i && h->export && h->export->cmount) {
		(void)ceph_ll_put(h->export->cmount, h->i);
		h->i = NULL;
	}
	fsal_obj_handle_fini(&h->handle, true);
	gsh_free(h);
}

/**
 * @brief Parse an ISO8601 UTC timestamp into seconds-since-epoch.
 */
time_t hybrid_iso8601_to_time(const char *iso)
{
	struct tm tm;
	int year, mon, mday, hour, min, sec;
	time_t t;

	if (!iso || !*iso)
		return 0;

	memset(&tm, 0, sizeof(tm));
	if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d:%2d", &year, &mon, &mday, &hour,
		   &min, &sec) != 6)
		return 0;
	tm.tm_year = year - 1900;
	tm.tm_mon = mon - 1;
	tm.tm_mday = mday;
	tm.tm_hour = hour;
	tm.tm_min = min;
	tm.tm_sec = sec;
	t = timegm(&tm);
	return t < 0 ? 0 : t;
}
