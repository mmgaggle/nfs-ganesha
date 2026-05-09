/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Copyright contributors to the Ganesha project
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License
 * as published by the Free Software Foundation; either version 3 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * -------------
 */

/**
 * @file   FSAL_HYBRID/internal.h
 * @brief  Internal declarations for the Hybrid (RGW + CephFS) FSAL.
 *
 * The Hybrid FSAL exposes a CephFS subtree as an NFS export.  Each
 * file in that subtree is either:
 *   - a "stub": a sparse libcephfs inode tagged with `user.s3files.stub`
 *     plus xattrs recording the originating S3 key, etag, size, and
 *     last-sync timestamp.  Reads of stubs trigger inline copy-up via
 *     librgw -> libcephfs and atomic-rename onto the stub inode.
 *   - "hydrated": an ordinary CephFS inode with no stub xattr.  All
 *     ops pass through to libcephfs.
 *
 * Asynchronous concerns -- bulk-loading stubs at FileSystem creation,
 * dirty-xattr writeback, eviction GC, and bucket-notification ingest --
 * live in the s3files control plane, NOT in this FSAL.  See
 * doc/dev/radosgw/s3_files_hybrid_fsal.rst for the full design.
 */

#ifndef FSAL_HYBRID_INTERNAL_INTERNAL__
#define FSAL_HYBRID_INTERNAL_INTERNAL__

#include <stdbool.h>
#include <pthread.h>
#include <uuid/uuid.h>
#include <dirent.h>

#include "fsal.h"
#include "fsal_types.h"
#include "fsal_api.h"
#include "fsal_convert.h"
#include "FSAL/fsal_commonlib.h"

#include <cephfs/libcephfs.h>
#include <include/rados/librgw.h>
#include <include/rados/rgw_file.h>

/*
 * Stub xattr namespace.  Matches doc/dev/radosgw/s3_files_hybrid_fsal.rst.
 * Stored as user.* xattrs on the CephFS inode.
 */
#define HYBRID_XATTR_STUB	"user.s3files.stub"
#define HYBRID_XATTR_S3_KEY	"user.s3files.s3_key"
#define HYBRID_XATTR_ETAG	"user.s3files.etag"
#define HYBRID_XATTR_SIZE	"user.s3files.size"
#define HYBRID_XATTR_LAST_SYNC	"user.s3files.last_sync"

/* Length caps for stub xattr values.  S3 keys can be up to 1024 chars
 * (AWS limit); etags 64; size as decimal text fits in 32; RFC3339
 * timestamp fits in 32. */
#define HYBRID_MAX_S3_KEY	1024
#define HYBRID_MAX_ETAG		64
#define HYBRID_MAX_SIZE_STR	32
#define HYBRID_MAX_TS_STR	32

/* AWS limits and STS-issued credential sizes -- mirror FSAL_RGW's
 * sizing so the bring-up code can be shared. */
#define HYBRID_MAX_UID		256
#define HYBRID_MAX_KEY		20
#define HYBRID_MAX_SECRET	40
#define HYBRID_MAX_ARN		2048
#define HYBRID_MAX_SESSION	64
#define HYBRID_MAX_ENDPOINT	1024
#define HYBRID_MAX_STS_KEY	64
#define HYBRID_MAX_STS_SECRET	96
#define HYBRID_MAX_STS_TOKEN	4096

/**
 * Hybrid FSAL global module object.
 */
struct hybrid_fsal_module {
	struct fsal_module fsal;
	struct fsal_obj_ops handle_ops;
	/* librgw client is shared across all exports; libcephfs cmounts are
	 * per-export today (mirror FSAL_CEPH if/when we want pooling). */
	char *conf_path;       /* ceph.conf path used for both CephFS and RGW */
	char *rgw_name;        /* librgw 'name' arg */
	char *rgw_cluster;     /* librgw 'cluster' arg */
	char *rgw_init_args;   /* librgw 'init_args' arg */
	char *sts_endpoint;    /* HTTPS endpoint for sts:AssumeRole */
	librgw_t rgw;
};
extern struct hybrid_fsal_module HYBRIDFSM;

/**
 * Per-export state.  Holds a libcephfs mount (the hot tier) and a
 * librgw mount (the cold tier).  When a Role_Arn is configured, the
 * librgw mount is bound to STS-issued temporary credentials and
 * refreshed in the background by sts_refresh_thread (mirroring
 * FSAL_RGW's pattern so the two modules can share the helper).
 */
struct hybrid_export {
	struct fsal_export export;	/* public export object */

	/* libcephfs hot tier */
	struct ceph_mount_info *cmount;	/* libcephfs handle */
	char *ceph_user_id;		/* cephx user_id */
	char *ceph_secret_key;		/* cephx secret */
	char *ceph_fs_name;		/* named cephfs (optional) */
	char *ceph_subtree;		/* path within cephfs to export */
	int64_t ceph_fscid;
	struct hybrid_handle *root;	/* root of the export */

	/* librgw cold tier */
	struct rgw_fs *rgw_fs;
	char *rgw_user_id;
	char *rgw_access_key_id;	/* bootstrap or permanent access key */
	char *rgw_secret_access_key;	/* bootstrap or permanent secret */
	char *rgw_bucket;		/* bucket name (NOT including prefix) */
	char *rgw_prefix;		/* prefix within the bucket */

	/* STS / role-assumption (optional). When rgw_role_arn is set the
	 * access_key_id / secret above are bootstrap creds used to call
	 * sts:AssumeRole; the issued temporary credentials are passed to
	 * rgw_mount3 and rotated by sts_refresh_thread. */
	char *rgw_role_arn;
	char *rgw_role_session_name;
	uint32_t rgw_refresh_interval_seconds;

	char *sts_access_key;
	char *sts_secret_key;
	char *sts_session_token;
	time_t sts_expiration;
	pthread_t sts_refresh_thread;
	bool sts_refresh_thread_running;
	bool sts_shutdown;
	pthread_mutex_t sts_mtx;
	pthread_cond_t sts_cv;
};

/* Wire-format key for a hybrid handle.  Mirrors FSAL_CEPH: NFS clients
 * receive a fixed-size opaque blob containing the libcephfs inode
 * identity (ino + snap) plus the cephfs cluster id (fscid) and the
 * export id, and re-present it on subsequent operations.  We hash it
 * to look up the in-memory hybrid_handle. */
struct hybrid_host_handle {
	uint64_t ino;
	uint64_t snap;
	int64_t fscid;
} __attribute__((__packed__));

struct hybrid_handle_key {
	/* hhdl MUST be first so handle_to_key can return &key with the
	 * host-handle bytes packed at the start. */
	struct hybrid_host_handle hhdl;
	uint16_t export_id;
} __attribute__((__packed__));

/**
 * Per-file handle.  Wraps a libcephfs Inode*; tracks whether the inode
 * is currently a stub (i.e. carries the user.s3files.stub xattr).  The
 * stub bit is treated as advisory; copy_up.c re-checks under lock
 * before hydrating, since another Ganesha export against the same
 * cephfs subtree could race us.
 */
struct hybrid_handle {
	struct fsal_obj_handle handle;	/* public handle */
	struct hybrid_fd {
		struct fsal_fd fsal_fd;
		Fh *fd;			/* libcephfs file handle */
	} fd;
	struct Inode *i;		/* libcephfs Inode* */
	const struct fsal_up_vector *up_ops;
	struct hybrid_export *export;
	struct hybrid_handle_key key;
	struct fsal_share share;

	/* Cached stub state.  Authoritative when stub_checked is true and
	 * the inode hasn't been mutated since.  Refreshed under
	 * is_stub_locked() before any decision that depends on it. */
	bool stub_checked;
	bool is_stub;
	/* Cached stub-xattr metadata.  Valid only when is_stub == true.
	 * Populated by hybrid_handle_is_stub on first stub-positive
	 * check, cleared on hydrate. */
	uint64_t stub_size;
	struct timespec stub_mtime;
};

struct hybrid_state_fd {
	struct state_t state;	/* MUST be first to use default free_state */
	struct hybrid_fd hybrid_fd;
};

/**
 * Attribute support.  Mirrors FSAL_CEPH since the underlying inode is
 * libcephfs-backed.  Stub-specific size/mtime substitution happens in
 * getattrs(), not here.
 */
#define HYBRID_SUPPORTED_ATTRS                                          \
	((const attrmask_t)(ATTRS_POSIX | ATTR4_XATTR))

#define HYBRID_SETTABLE_ATTRIBUTES                                       \
	((const attrmask_t)(ATTR_MODE | ATTR_OWNER | ATTR_GROUP |        \
			    ATTR_ATIME | ATTR_CTIME | ATTR_MTIME |       \
			    ATTR_SIZE | ATTR_MTIME_SERVER |              \
			    ATTR_ATIME_SERVER | ATTR4_XATTR))

/* Prototypes -- one per source file. */

/* internal.c */
fsal_status_t hybrid2fsal_error(int errorcode);
void construct_handle(struct hybrid_export *export, struct Inode *i,
		      struct ceph_statx *stx, struct hybrid_handle **obj);
void deconstruct_handle(struct hybrid_handle *obj);
/* Parse an ISO 8601 UTC timestamp ("2026-05-09T00:27:47Z") into
 * seconds-since-epoch.  Returns 0 on parse failure (caller treats that
 * as "no expiration known" and refreshes conservatively).  Same
 * semantics as FSAL_RGW::rgw_iso8601_to_time. */
time_t hybrid_iso8601_to_time(const char *iso);

/* Map a libcephfs ceph_statx into Ganesha's fsal_attrlist.  The
 * mapping is the FSAL_CEPH subset we care about (POSIX bits +
 * mtime/ctime/atime); pNFS / sec_label / ACL come later. */
struct fsal_attrlist;
void hybrid_statx_to_attrs(const struct ceph_statx *stx,
			   struct fsal_attrlist *out);

/* Convert op_ctx->creds into a libcephfs UserPerm that the caller
 * must release with ceph_userperm_destroy().  Returns NULL on OOM. */
UserPerm *hybrid_user_cred2ceph(const struct user_cred *c);

/* export.c */
void export_ops_init(struct export_ops *ops);
fsal_status_t hybrid_create_export(struct fsal_module *module_in,
				   void *parse_node,
				   struct config_error_type *err_type,
				   const struct fsal_up_vector *up_ops);

/* handle.c */
void handle_ops_init(struct fsal_obj_ops *ops);

/* stub.c */
bool hybrid_handle_is_stub(struct hybrid_handle *h);
fsal_status_t hybrid_stub_read_meta(struct hybrid_handle *h,
				    char *s3_key, size_t s3_key_len,
				    uint64_t *size_out,
				    char *etag, size_t etag_len);
fsal_status_t hybrid_stub_clear(struct hybrid_handle *h);

/* copy_up.c -- placeholder; filled in by Phase 1 read-path work. */
fsal_status_t hybrid_hydrate_stub(struct hybrid_handle *h);

#endif /* FSAL_HYBRID_INTERNAL_INTERNAL__ */
