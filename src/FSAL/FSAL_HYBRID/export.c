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
 * Phase 1.1 lands the bring-up half of the FSAL: libcephfs hot tier
 * mount, librgw cold tier mount (with optional STS-issued temporary
 * credentials and a refresh thread), root-handle construction, and
 * the corresponding teardown in release.  NFS-data-plane ops on the
 * resulting export still fail until handle.c is wired in Phase 1.2.
 */

#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/statvfs.h>

#include "abstract_mem.h"
#include "fsal.h"
#include "fsal_types.h"
#include "fsal_api.h"
#include "FSAL/fsal_commonlib.h"
#include "FSAL/fsal_config.h"
#include "internal.h"

/* libcephfs's CEPH_STATX_HANDLE_MASK is not exported by the public
 * header; FSAL_CEPH defines its own minimal mask containing just the
 * bits construct_handle needs.  Mirror that. */
#ifndef HYBRID_STATX_HANDLE_MASK
#define HYBRID_STATX_HANDLE_MASK (CEPH_STATX_INO)
#endif

/*
 * Export-level config items.
 *
 * Path is taken from the EXPORT block (CTX_FULLPATH) and is the
 * libcephfs subtree to export.  RGW-side bucket and prefix are
 * dedicated FSAL items so that the file-API namespace and the
 * S3-key namespace can differ when needed.
 */
static struct config_item export_params[] = {
	CONF_ITEM_NOOP("name"),

	/* libcephfs side */
	CONF_ITEM_STR("ceph_user_id", 1, MAXNAMLEN, NULL,
		      hybrid_export, ceph_user_id),
	CONF_ITEM_STR("ceph_secret_key", 1, MAXNAMLEN, NULL,
		      hybrid_export, ceph_secret_key),
	CONF_ITEM_STR("ceph_fs_name", 1, MAXNAMLEN, NULL,
		      hybrid_export, ceph_fs_name),

	/* librgw side: bootstrap or permanent credentials */
	CONF_MAND_STR("user_id", 0, HYBRID_MAX_UID, NULL,
		      hybrid_export, rgw_user_id),
	CONF_MAND_STR("access_key_id", 0, HYBRID_MAX_KEY, NULL,
		      hybrid_export, rgw_access_key_id),
	CONF_MAND_STR("secret_access_key", 0, HYBRID_MAX_SECRET, NULL,
		      hybrid_export, rgw_secret_access_key),
	CONF_MAND_STR("bucket", 1, MAXNAMLEN, NULL,
		      hybrid_export, rgw_bucket),
	CONF_ITEM_STR("prefix", 1, MAXPATHLEN, NULL,
		      hybrid_export, rgw_prefix),

	/* Optional STS / role-assumption */
	CONF_ITEM_STR("role_arn", 0, HYBRID_MAX_ARN, NULL,
		      hybrid_export, rgw_role_arn),
	CONF_ITEM_STR("role_session_name", 0, HYBRID_MAX_SESSION, NULL,
		      hybrid_export, rgw_role_session_name),
	CONF_ITEM_UI32("refresh_interval_seconds", 60, 3600, 600,
		       hybrid_export, rgw_refresh_interval_seconds),

	CONFIG_EOL
};

static struct config_block export_param_block = {
	.dbus_interface_name = "org.ganesha.nfsd.config.fsal.hybrid-export%d",
	.blk_desc.name = "FSAL",
	.blk_desc.type = CONFIG_BLOCK,
	.blk_desc.u.blk.init = noop_conf_init,
	.blk_desc.u.blk.params = export_params,
	.blk_desc.u.blk.commit = noop_conf_commit,
};

/* librgw is process-global; we lazy-init on first create_export. */
static pthread_mutex_t librgw_init_mtx = PTHREAD_MUTEX_INITIALIZER;

/*-----------------------------------------------------------------------------
 * STS refresh thread.
 *
 * Mirrors FSAL_RGW::rgw_sts_refresh_loop.  Keeping this code local to
 * FSAL_HYBRID for now -- factoring into a shared helper is a cleanup
 * for a later phase, after both FSALs have stabilized their use.
 *---------------------------------------------------------------------------*/

#ifdef USE_FSAL_RGW_ASSUME_ROLE
static void *hybrid_sts_refresh_loop(void *arg)
{
	struct hybrid_export *export = arg;
	const char *session_name = export->rgw_role_session_name;
	uint32_t backoff = 5;

	if (session_name == NULL || *session_name == '\0')
		session_name = "ganesha-fsal-hybrid";

	while (true) {
		struct timespec wakeup;
		struct rgw_sts_credentials new_creds;
		time_t now;
		long wait_secs;
		int rc;

		PTHREAD_MUTEX_lock(&export->sts_mtx);
		if (export->sts_shutdown) {
			PTHREAD_MUTEX_unlock(&export->sts_mtx);
			break;
		}
		now = time(NULL);
		wait_secs = (long)(export->sts_expiration -
				   export->rgw_refresh_interval_seconds - now);
		if (wait_secs < 1)
			wait_secs = 1;
		clock_gettime(CLOCK_REALTIME, &wakeup);
		wakeup.tv_sec += wait_secs;
		(void)pthread_cond_timedwait(&export->sts_cv,
					     &export->sts_mtx, &wakeup);
		if (export->sts_shutdown) {
			PTHREAD_MUTEX_unlock(&export->sts_mtx);
			break;
		}
		PTHREAD_MUTEX_unlock(&export->sts_mtx);

		memset(&new_creds, 0, sizeof(new_creds));
		rc = rgw_assume_role(HYBRIDFSM.rgw,
				     export->rgw_user_id,
				     export->rgw_access_key_id,
				     export->rgw_secret_access_key,
				     export->rgw_role_arn,
				     session_name,
				     /*duration=*/0,
				     &new_creds,
				     RGW_ASSUME_ROLE_FLAG_NONE);
		if (rc < 0) {
			LogWarn(COMPONENT_FSAL,
				"HYBRID STS refresh: AssumeRole failed for role=%s rc=%d; retrying in %us",
				export->rgw_role_arn, rc, backoff);
			PTHREAD_MUTEX_lock(&export->sts_mtx);
			if (!export->sts_shutdown) {
				clock_gettime(CLOCK_REALTIME, &wakeup);
				wakeup.tv_sec += backoff;
				(void)pthread_cond_timedwait(
					&export->sts_cv, &export->sts_mtx,
					&wakeup);
			}
			PTHREAD_MUTEX_unlock(&export->sts_mtx);
			if (backoff < 60)
				backoff *= 2;
			continue;
		}
		backoff = 5;

		rc = rgw_set_credentials(export->rgw_fs, export->rgw_user_id,
					 new_creds.access_key_id,
					 new_creds.secret_access_key,
					 new_creds.session_token,
					 RGW_SET_CREDENTIALS_FLAG_NONE);
		if (rc < 0) {
			LogWarn(COMPONENT_FSAL,
				"HYBRID STS refresh: rgw_set_credentials failed rc=%d; will retry",
				rc);
			continue;
		}

		PTHREAD_MUTEX_lock(&export->sts_mtx);
		gsh_free(export->sts_access_key);
		gsh_free(export->sts_secret_key);
		gsh_free(export->sts_session_token);
		export->sts_access_key = gsh_strdup(new_creds.access_key_id);
		export->sts_secret_key = gsh_strdup(new_creds.secret_access_key);
		export->sts_session_token = gsh_strdup(new_creds.session_token);
		export->sts_expiration =
			hybrid_iso8601_to_time(new_creds.expiration);
		PTHREAD_MUTEX_unlock(&export->sts_mtx);
		LogInfo(COMPONENT_FSAL,
			"HYBRID STS refresh: rotated credentials for role=%s exp=%s",
			export->rgw_role_arn, new_creds.expiration);
	}
	return NULL;
}

static int hybrid_sts_refresh_start(struct hybrid_export *export)
{
	int rc;

	PTHREAD_MUTEX_init(&export->sts_mtx, NULL);
	pthread_cond_init(&export->sts_cv, NULL);
	export->sts_shutdown = false;
	rc = pthread_create(&export->sts_refresh_thread, NULL,
			    hybrid_sts_refresh_loop, export);
	if (rc != 0) {
		PTHREAD_MUTEX_destroy(&export->sts_mtx);
		pthread_cond_destroy(&export->sts_cv);
		LogCrit(COMPONENT_FSAL,
			"HYBRID: failed to start STS refresh thread (errno=%d)",
			rc);
		return -rc;
	}
	export->sts_refresh_thread_running = true;
	return 0;
}
#endif /* USE_FSAL_RGW_ASSUME_ROLE */

/*-----------------------------------------------------------------------------
 * libcephfs bring-up.
 *
 * Per-export cmount.  No subtree pinning / pooling like FSAL_CEPH yet
 * (which uses an AVL tree of cmounts shared across exports).  Phase 1
 * keeps it simple; pooling is an optimization for Phase 4+.
 *---------------------------------------------------------------------------*/

static fsal_status_t hybrid_cephfs_bringup(struct hybrid_export *export)
{
	int rc;

	rc = ceph_create(&export->cmount, export->ceph_user_id);
	if (rc != 0) {
		LogCrit(COMPONENT_FSAL,
			"HYBRID: ceph_create failed for user_id=%s (%d)",
			export->ceph_user_id ? export->ceph_user_id : "(null)",
			rc);
		return hybrid2fsal_error(rc);
	}

	if (HYBRIDFSM.conf_path) {
		rc = ceph_conf_read_file(export->cmount, HYBRIDFSM.conf_path);
		if (rc != 0) {
			LogCrit(COMPONENT_FSAL,
				"HYBRID: ceph_conf_read_file %s failed (%d)",
				HYBRIDFSM.conf_path, rc);
			return hybrid2fsal_error(rc);
		}
	}

	if (export->ceph_secret_key) {
		rc = ceph_conf_set(export->cmount, "key",
				   export->ceph_secret_key);
		if (rc != 0) {
			LogCrit(COMPONENT_FSAL,
				"HYBRID: ceph_conf_set key failed (%d)", rc);
			return hybrid2fsal_error(rc);
		}
	}

	rc = ceph_init(export->cmount);
	if (rc != 0) {
		LogCrit(COMPONENT_FSAL, "HYBRID: ceph_init failed (%d)", rc);
		return hybrid2fsal_error(rc);
	}

	if (export->ceph_fs_name) {
		rc = ceph_select_filesystem(export->cmount,
					    export->ceph_fs_name);
		if (rc != 0) {
			LogCrit(COMPONENT_FSAL,
				"HYBRID: ceph_select_filesystem %s failed (%d)",
				export->ceph_fs_name, rc);
			return hybrid2fsal_error(rc);
		}
	}

	/* Mount at root; we walk to the export subtree below. */
	rc = ceph_mount(export->cmount, "/");
	if (rc != 0) {
		LogCrit(COMPONENT_FSAL, "HYBRID: ceph_mount failed (%d)", rc);
		return hybrid2fsal_error(rc);
	}

#ifdef USE_FSAL_CEPH_GET_FS_CID
	export->ceph_fscid = ceph_get_fs_cid(export->cmount);
	if (export->ceph_fscid < 0)
		export->ceph_fscid = 0;
#else
	export->ceph_fscid = 0;
#endif
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/*-----------------------------------------------------------------------------
 * librgw bring-up (process-global lazy init + per-export rgw_mount3).
 *---------------------------------------------------------------------------*/

static int hybrid_librgw_init_locked(void)
{
	int argc = 1;
	char *argv[5] = { "nfs-ganesha", NULL, NULL, NULL, NULL };
	char *conf_path = NULL;
	char *inst_name = NULL;
	char *cluster = NULL;
	int clen, rc = 0;

	if (HYBRIDFSM.rgw)
		return 0;

	if (HYBRIDFSM.conf_path) {
		if (access(HYBRIDFSM.conf_path, F_OK))
			LogCrit(COMPONENT_FSAL,
				"HYBRID: ceph.conf path does not exist: %s",
				HYBRIDFSM.conf_path);
		clen = strlen(HYBRIDFSM.conf_path) + 8;
		conf_path = gsh_malloc(clen);
		(void)snprintf(conf_path, clen, "--conf=%s",
			       HYBRIDFSM.conf_path);
		argv[argc++] = conf_path;
	}
	if (HYBRIDFSM.rgw_name) {
		clen = strlen(HYBRIDFSM.rgw_name) + 8;
		inst_name = gsh_malloc(clen);
		(void)snprintf(inst_name, clen, "--name=%s",
			       HYBRIDFSM.rgw_name);
		argv[argc++] = inst_name;
	}
	if (HYBRIDFSM.rgw_cluster) {
		clen = strlen(HYBRIDFSM.rgw_cluster) + 8;
		cluster = gsh_malloc(clen);
		(void)snprintf(cluster, clen, "--cluster=%s",
			       HYBRIDFSM.rgw_cluster);
		argv[argc++] = cluster;
	}
	if (HYBRIDFSM.rgw_init_args)
		argv[argc++] = HYBRIDFSM.rgw_init_args;

	rc = librgw_create(&HYBRIDFSM.rgw, argc, argv);
	if (rc != 0)
		LogCrit(COMPONENT_FSAL,
			"HYBRID: librgw_create failed (%d)", rc);

	gsh_free(conf_path);
	gsh_free(inst_name);
	gsh_free(cluster);
	return rc;
}

static fsal_status_t hybrid_rgw_bringup(struct hybrid_export *export)
{
	const char *mount_uid = export->rgw_user_id;
	const char *mount_ak = export->rgw_access_key_id;
	const char *mount_sk = export->rgw_secret_access_key;
	const char *mount_token = NULL;
	int rc;

	PTHREAD_MUTEX_lock(&librgw_init_mtx);
	rc = hybrid_librgw_init_locked();
	PTHREAD_MUTEX_unlock(&librgw_init_mtx);
	if (rc != 0)
		return fsalstat(ERR_FSAL_BAD_INIT, 0);

#ifdef USE_FSAL_RGW_ASSUME_ROLE
	struct rgw_sts_credentials sts_creds;

	if (export->rgw_role_arn != NULL && *export->rgw_role_arn) {
		const char *session_name = export->rgw_role_session_name;

		if (session_name == NULL || *session_name == '\0')
			session_name = "ganesha-fsal-hybrid";
		memset(&sts_creds, 0, sizeof(sts_creds));
		rc = rgw_assume_role(HYBRIDFSM.rgw,
				     export->rgw_user_id,
				     export->rgw_access_key_id,
				     export->rgw_secret_access_key,
				     export->rgw_role_arn,
				     session_name,
				     /*duration=*/0,
				     &sts_creds,
				     RGW_ASSUME_ROLE_FLAG_NONE);
		if (rc < 0) {
			LogCrit(COMPONENT_FSAL,
				"HYBRID: AssumeRole failed for role=%s rc=%d",
				export->rgw_role_arn, rc);
			return hybrid2fsal_error(rc);
		}
		export->sts_access_key = gsh_strdup(sts_creds.access_key_id);
		export->sts_secret_key = gsh_strdup(sts_creds.secret_access_key);
		export->sts_session_token = gsh_strdup(sts_creds.session_token);
		export->sts_expiration =
			hybrid_iso8601_to_time(sts_creds.expiration);
		LogInfo(COMPONENT_FSAL,
			"HYBRID: AssumeRole ok role=%s session=%s exp=%s",
			export->rgw_role_arn, session_name,
			sts_creds.expiration);
		mount_ak = export->sts_access_key;
		mount_sk = export->sts_secret_key;
		mount_token = export->sts_session_token;
	}
#else
	if (export->rgw_role_arn != NULL && *export->rgw_role_arn) {
		LogCrit(COMPONENT_FSAL,
			"HYBRID: role_arn set but built against librgw < 1.4.0");
		return fsalstat(ERR_FSAL_INVAL, 0);
	}
#endif

#ifdef USE_FSAL_RGW_MOUNT3
	rc = rgw_mount3(HYBRIDFSM.rgw, mount_uid, mount_ak, mount_sk,
			mount_token, export->rgw_bucket,
			&export->rgw_fs, RGW_MOUNT_FLAG_NONE);
#elif defined(USE_FSAL_RGW_MOUNT2)
	(void)mount_token;
	rc = rgw_mount2(HYBRIDFSM.rgw, mount_uid, mount_ak, mount_sk,
			export->rgw_bucket, &export->rgw_fs,
			RGW_MOUNT_FLAG_NONE);
#else
#error "FSAL_HYBRID requires librgw with rgw_mount2 or rgw_mount3"
#endif
	if (rc != 0) {
		LogCrit(COMPONENT_FSAL,
			"HYBRID: rgw_mount3 bucket=%s failed (%d)",
			export->rgw_bucket, rc);
		return hybrid2fsal_error(rc);
	}
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/*-----------------------------------------------------------------------------
 * Walk to the CephFS subtree that backs this export, and return the
 * Inode* of its root.
 *---------------------------------------------------------------------------*/

static fsal_status_t hybrid_walk_export_root(struct hybrid_export *export,
					     struct Inode **out_inode,
					     struct ceph_statx *out_stx)
{
	const char *path = CTX_FULLPATH(op_ctx);
	struct Inode *root = NULL;
	UserPerm *perms = NULL;
	int rc;

	rc = ceph_ll_lookup_root(export->cmount, &root);
	if (rc != 0) {
		LogCrit(COMPONENT_FSAL,
			"HYBRID: ceph_ll_lookup_root failed (%d)", rc);
		return hybrid2fsal_error(rc);
	}

	perms = hybrid_user_cred2ceph(&op_ctx->creds);
	if (!perms) {
		(void)ceph_ll_put(export->cmount, root);
		return fsalstat(ERR_FSAL_NOMEM, ENOMEM);
	}

	if (path == NULL || *path == '\0' || strcmp(path, "/") == 0) {
		rc = ceph_ll_getattr(export->cmount, root, out_stx,
				     HYBRID_STATX_HANDLE_MASK,
				     /*flags=*/0, perms);
		if (rc != 0) {
			ceph_userperm_destroy(perms);
			(void)ceph_ll_put(export->cmount, root);
			return hybrid2fsal_error(rc);
		}
		ceph_userperm_destroy(perms);
		*out_inode = root;
		return fsalstat(ERR_FSAL_NO_ERROR, 0);
	}

	rc = ceph_ll_walk(export->cmount, path, out_inode, out_stx,
			  HYBRID_STATX_HANDLE_MASK, /*flags=*/0, perms);
	ceph_userperm_destroy(perms);
	(void)ceph_ll_put(export->cmount, root);
	if (rc != 0) {
		LogCrit(COMPONENT_FSAL,
			"HYBRID: ceph_ll_walk %s failed (%d)", path, rc);
		return hybrid2fsal_error(rc);
	}
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/*-----------------------------------------------------------------------------
 * Public ops.
 *---------------------------------------------------------------------------*/

static void release(struct fsal_export *export_pub)
{
	struct hybrid_export *export =
		container_of(export_pub, struct hybrid_export, export);

	/* Order matters: stop the STS refresh thread first so it can't fire
	 * a rgw_set_credentials against an unmounted rgw_fs.  Then unmount
	 * librgw, then drop the cephfs root handle, then unmount cephfs. */
#ifdef USE_FSAL_RGW_ASSUME_ROLE
	if (export->sts_refresh_thread_running) {
		PTHREAD_MUTEX_lock(&export->sts_mtx);
		export->sts_shutdown = true;
		pthread_cond_signal(&export->sts_cv);
		PTHREAD_MUTEX_unlock(&export->sts_mtx);
		(void)pthread_join(export->sts_refresh_thread, NULL);
		PTHREAD_MUTEX_destroy(&export->sts_mtx);
		pthread_cond_destroy(&export->sts_cv);
		export->sts_refresh_thread_running = false;
	}
	gsh_free(export->sts_access_key);
	gsh_free(export->sts_secret_key);
	gsh_free(export->sts_session_token);
#endif

	if (export->rgw_fs) {
		(void)rgw_umount(export->rgw_fs, RGW_UMOUNT_FLAG_NONE);
		export->rgw_fs = NULL;
	}

	if (export->root) {
		deconstruct_handle(export->root);
		export->root = NULL;
	}

	if (export->cmount) {
		(void)ceph_unmount(export->cmount);
		(void)ceph_release(export->cmount);
		export->cmount = NULL;
	}

	fsal_detach_export(export->export.fsal, &export->export.exports);
	free_export_ops(&export->export);

	gsh_free(export->ceph_user_id);
	gsh_free(export->ceph_secret_key);
	gsh_free(export->ceph_fs_name);
	gsh_free(export->ceph_subtree);
	gsh_free(export->rgw_user_id);
	gsh_free(export->rgw_access_key_id);
	gsh_free(export->rgw_secret_access_key);
	gsh_free(export->rgw_bucket);
	gsh_free(export->rgw_prefix);
	gsh_free(export->rgw_role_arn);
	gsh_free(export->rgw_role_session_name);
	gsh_free(export);
}

static fsal_status_t lookup_path(struct fsal_export *export_pub,
				 const char *path,
				 struct fsal_obj_handle **pub_handle,
				 struct fsal_attrlist *attrs_out)
{
	struct hybrid_export *export =
		container_of(export_pub, struct hybrid_export, export);
	(void)path;
	*pub_handle = &export->root->handle;
	if (attrs_out) {
		/* Phase 1.2 will fill attrs_out from the root inode's
		 * statx; for now we leave it empty (callers tolerate a
		 * NO_ERROR return without populated attrs). */
		FSAL_CLEAR_MASK(attrs_out->valid_mask);
	}
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

static fsal_status_t wire_to_host(struct fsal_export *exp_hdl,
				  fsal_digesttype_t in_type,
				  struct gsh_buffdesc *fh_desc, int flags)
{
	(void)exp_hdl;
	(void)flags;
	switch (in_type) {
	case FSAL_DIGEST_NFSV3:
	case FSAL_DIGEST_NFSV4:
		/* The wire blob carries hybrid_host_handle (ino, snap,
		 * fscid).  fsal_obj_handle::lookup_handle will rebuild
		 * the export-id-tagged key. */
		fh_desc->len = sizeof(struct hybrid_host_handle);
		return fsalstat(ERR_FSAL_NO_ERROR, 0);
	default:
		return fsalstat(ERR_FSAL_SERVERFAULT, 0);
	}
}

static fsal_status_t create_handle(struct fsal_export *export_pub,
				   struct gsh_buffdesc *desc,
				   struct fsal_obj_handle **pub_handle,
				   struct fsal_attrlist *attrs_out)
{
	struct hybrid_export *export =
		container_of(export_pub, struct hybrid_export, export);
	struct hybrid_host_handle hhdl;
	struct hybrid_handle *obj = NULL;
	struct Inode *i = NULL;
	struct ceph_statx stx;
	struct inodeno_t ino;
	UserPerm *perms;
	int rc;

	*pub_handle = NULL;
	if (desc->len != sizeof(hhdl))
		return fsalstat(ERR_FSAL_INVAL, EINVAL);
	memcpy(&hhdl, desc->addr, sizeof(hhdl));

	/* Stale-handle case: exported FS doesn't match. */
	if (hhdl.fscid != export->ceph_fscid)
		return fsalstat(ERR_FSAL_STALE, ESTALE);

	memset(&ino, 0, sizeof(ino));
	ino.val = hhdl.ino;

	perms = hybrid_user_cred2ceph(&op_ctx->creds);
	if (!perms)
		return fsalstat(ERR_FSAL_NOMEM, ENOMEM);

	rc = ceph_ll_lookup_inode(export->cmount, ino, &i);
	if (rc < 0) {
		ceph_userperm_destroy(perms);
		return hybrid2fsal_error(rc);
	}

	memset(&stx, 0, sizeof(stx));
	rc = ceph_ll_getattr(export->cmount, i, &stx,
			     HYBRID_STATX_HANDLE_MASK, /*flags=*/0, perms);
	ceph_userperm_destroy(perms);
	if (rc < 0) {
		(void)ceph_ll_put(export->cmount, i);
		return hybrid2fsal_error(rc);
	}

	construct_handle(export, i, &stx, &obj);
	*pub_handle = &obj->handle;
	if (attrs_out)
		hybrid_statx_to_attrs(&stx, attrs_out);
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

static fsal_status_t get_fs_dynamic_info(struct fsal_export *export_pub,
					 struct fsal_obj_handle *obj_hdl,
					 fsal_dynamicfsinfo_t *info)
{
	struct hybrid_export *export =
		container_of(export_pub, struct hybrid_export, export);
	struct statvfs vfs_st;
	int rc;

	(void)obj_hdl;
	rc = ceph_statfs(export->cmount, "/", &vfs_st);
	if (rc < 0)
		return hybrid2fsal_error(rc);

	memset(info, 0, sizeof(*info));
	info->total_bytes = vfs_st.f_frsize * vfs_st.f_blocks;
	info->free_bytes = vfs_st.f_frsize * vfs_st.f_bfree;
	info->avail_bytes = vfs_st.f_frsize * vfs_st.f_bavail;
	info->total_files = vfs_st.f_files;
	info->free_files = vfs_st.f_ffree;
	info->avail_files = vfs_st.f_favail;
	info->time_delta.tv_sec = 0;
	info->time_delta.tv_nsec = FSAL_DEFAULT_TIME_DELTA_NSEC;
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

void export_ops_init(struct export_ops *ops)
{
	ops->release = release;
	ops->lookup_path = lookup_path;
	ops->wire_to_host = wire_to_host;
	ops->create_handle = create_handle;
	ops->get_fs_dynamic_info = get_fs_dynamic_info;
	/* alloc_state lands in Phase 1.3 with open2/read2. */
}

/*-----------------------------------------------------------------------------
 * create_export -- the entrypoint.
 *---------------------------------------------------------------------------*/

fsal_status_t hybrid_create_export(struct fsal_module *module_in,
				   void *parse_node,
				   struct config_error_type *err_type,
				   const struct fsal_up_vector *up_ops)
{
	struct hybrid_export *export = NULL;
	struct hybrid_handle *root = NULL;
	struct Inode *root_inode = NULL;
	struct ceph_statx stx;
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 };
	int rc;

	export = gsh_calloc(1, sizeof(*export));
	fsal_export_init(&export->export);
	export_ops_init(&export->export.exp_ops);

	if (parse_node) {
		rc = load_config_from_node(parse_node, &export_param_block,
					   export, true, err_type);
		if (rc != 0) {
			gsh_free(export);
			return fsalstat(ERR_FSAL_INVAL, 0);
		}
	}

	/* libcephfs first -- the hot tier is the data path. */
	status = hybrid_cephfs_bringup(export);
	if (FSAL_IS_ERROR(status))
		goto error;

	/* librgw second -- the cold tier is needed for copy-up. */
	status = hybrid_rgw_bringup(export);
	if (FSAL_IS_ERROR(status))
		goto error;

	memset(&stx, 0, sizeof(stx));
	status = hybrid_walk_export_root(export, &root_inode, &stx);
	if (FSAL_IS_ERROR(status))
		goto error;

	if (fsal_attach_export(module_in, &export->export.exports) != 0) {
		status.major = ERR_FSAL_SERVERFAULT;
		LogCrit(COMPONENT_FSAL,
			"HYBRID: fsal_attach_export failed for %s",
			CTX_FULLPATH(op_ctx));
		goto error;
	}

	export->export.fsal = module_in;
	export->export.up_ops = up_ops;

	construct_handle(export, root_inode, &stx, &root);
	export->root = root;
	op_ctx->fsal_export = &export->export;

#ifdef USE_FSAL_RGW_ASSUME_ROLE
	/* Spawn the refresh thread last so we never start it for an
	 * export that fails further down. */
	if (export->rgw_role_arn != NULL && *export->rgw_role_arn) {
		rc = hybrid_sts_refresh_start(export);
		if (rc < 0) {
			status = hybrid2fsal_error(rc);
			goto error;
		}
	}
#endif

	LogDebug(COMPONENT_FSAL, "HYBRID: export ready for %s",
		 CTX_FULLPATH(op_ctx));
	return fsalstat(ERR_FSAL_NO_ERROR, 0);

error:
	if (root_inode && export->cmount)
		(void)ceph_ll_put(export->cmount, root_inode);
	if (export->rgw_fs) {
		(void)rgw_umount(export->rgw_fs, RGW_UMOUNT_FLAG_NONE);
		export->rgw_fs = NULL;
	}
	if (export->cmount) {
		(void)ceph_unmount(export->cmount);
		(void)ceph_release(export->cmount);
		export->cmount = NULL;
	}
	gsh_free(export->ceph_user_id);
	gsh_free(export->ceph_secret_key);
	gsh_free(export->ceph_fs_name);
	gsh_free(export->ceph_subtree);
	gsh_free(export->rgw_user_id);
	gsh_free(export->rgw_access_key_id);
	gsh_free(export->rgw_secret_access_key);
	gsh_free(export->rgw_bucket);
	gsh_free(export->rgw_prefix);
	gsh_free(export->rgw_role_arn);
	gsh_free(export->rgw_role_session_name);
	gsh_free(export->sts_access_key);
	gsh_free(export->sts_secret_key);
	gsh_free(export->sts_session_token);
	gsh_free(export);
	return status;
}
