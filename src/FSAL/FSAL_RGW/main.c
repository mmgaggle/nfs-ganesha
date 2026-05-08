// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * vim:noexpandtab:shiftwidth=8:tabstop=8:
 *
 * Copyright (C) Red Hat, 2015
 * Author: Orit Wasserman <owasserm@redhat.com>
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
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA
 *
 * -------------
 */

/* main.c
 * Module core functions
 */

#include <stdlib.h>
#include <assert.h>
#include "gsh_list.h"
#include "fsal.h"
#include "fsal_types.h"
#include "FSAL/fsal_init.h"
#include "FSAL/fsal_commonlib.h"
#include "fsal_api.h"
#include "internal.h"
#include "abstract_mem.h"
#include "nfs_exports.h"
#include "export_mgr.h"

static const char *module_name = "RGW";

/**
 * RGW global module object.
 */
struct rgw_fsal_module
	RGWFSM = { .fsal = {
			   .fs_info = {
				   .maxfilesize = INT64_MAX,
				   .maxlink = _POSIX_LINK_MAX,
				   .maxnamelen = 1024,
				   .maxpathlen = 1024,
				   .no_trunc = true,
				   .chown_restricted = false,
				   .case_insensitive = false,
				   .case_preserving = true,
				   .link_support = false,
				   .symlink_support = false,
				   .lock_support = false,
				   .lock_support_async_block = false,
				   .named_attr = true, /* XXX */
				   .unique_handles = true,
				   .acl_support = 0,
				   .cansettime = true,
				   .homogenous = true,
				   .supported_attrs = RGW_SUPPORTED_ATTRIBUTES,
				   .maxread = FSAL_MAXIOSIZE,
				   .maxwrite = FSAL_MAXIOSIZE,
				   .umask = 0,
				   .rename_changes_key = true,
				   .compute_readdir_cookie = true,
				   .whence_is_name = true,
				   .expire_time_parent = -1,
#ifdef USE_FSAL_RGW_XATTRS
				   .xattr_support = true,
#endif
				   .readdir_mode = FSAL_RDDIR_CHUNK_ALWAYS,
			   } } };

static struct config_item rgw_items[] = {
	CONF_ITEM_PATH("ceph_conf", 1, MAXPATHLEN, NULL, rgw_fsal_module,
		       conf_path),
	CONF_ITEM_STR("name", 1, MAXPATHLEN, NULL, rgw_fsal_module, name),
	CONF_ITEM_STR("cluster", 1, MAXPATHLEN, NULL, rgw_fsal_module, cluster),
	CONF_ITEM_STR("init_args", 1, MAXPATHLEN, NULL, rgw_fsal_module,
		      init_args),
	CONF_ITEM_STR("sts_endpoint", 1, MAXENDPOINTLEN, NULL,
		      rgw_fsal_module, sts_endpoint),
	CONF_ITEM_MODE("umask", 0, rgw_fsal_module, fsal.fs_info.umask),
	CONFIG_EOL
};

struct config_block rgw_block = {
	.dbus_interface_name = "org.ganesha.nfsd.config.fsal.rgw",
	.blk_desc.name = "RGW",
	.blk_desc.type = CONFIG_BLOCK,
	.blk_desc.flags = CONFIG_UNIQUE, /* too risky to have more */
	.blk_desc.u.blk.init = noop_conf_init,
	.blk_desc.u.blk.params = rgw_items,
	.blk_desc.u.blk.commit = noop_conf_commit
};

static pthread_mutex_t init_mtx;

/* Module methods
 */

/* init_config
 * must be called with a reference taken (via lookup_fsal)
 */

static fsal_status_t init_config(struct fsal_module *module_in,
				 config_file_t config_struct,
				 struct config_error_type *err_type)
{
	struct rgw_fsal_module *myself =
		container_of(module_in, struct rgw_fsal_module, fsal);

	LogDebug(COMPONENT_FSAL, "RGW module setup.");

	(void)load_config_from_parse(config_struct, &rgw_block, myself, true,
				     err_type);
	if (!config_error_is_harmless(err_type))
		return fsalstat(ERR_FSAL_INVAL, 0);

	display_fsinfo(&myself->fsal);
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Create a new export under this FSAL
 *
 * This function creates a new export object for the RGW FSAL.
 *
 * @todo ACE: We do not handle re-exports of the same cluster in a
 * sane way.  Currently we create multiple handles and cache objects
 * pointing to the same one.  This is not necessarily wrong, but it is
 * inefficient.  It may also not be something we expect to use enough
 * to care about.
 *
 * @param[in]     module_in  The supplied module handle
 * @param[in]     path       The path to export
 * @param[in]     options    Export specific options for the FSAL
 * @param[in,out] list_entry Our entry in the export list
 * @param[in]     next_fsal  Next stacked FSAL
 * @param[out]    pub_export Newly created FSAL export object
 *
 * @return FSAL status.
 */

static struct config_item export_params[] = {
	CONF_ITEM_NOOP("name"),
	CONF_MAND_STR("user_id", 0, MAXUIDLEN, NULL, rgw_export, rgw_user_id),
	CONF_MAND_STR("access_key_id", 0, MAXKEYLEN, NULL, rgw_export,
		      rgw_access_key_id),
	CONF_MAND_STR("secret_access_key", 0, MAXSECRETLEN, NULL, rgw_export,
		      rgw_secret_access_key),
	/* Optional STS / role-assumption configuration. When role_arn is
	 * set, access_key_id/secret_access_key above act as the bootstrap
	 * credentials used to call sts:AssumeRole; the issued temporary
	 * credentials are passed to librgw via rgw_mount3. */
	CONF_ITEM_STR("role_arn", 0, MAXARNLEN, NULL, rgw_export,
		      rgw_role_arn),
	CONF_ITEM_STR("role_session_name", 0, MAXSESSIONLEN, NULL,
		      rgw_export, rgw_role_session_name),
	/* How long before token expiry to call AssumeRole again. Default
	 * 600 (i.e. refresh 10 minutes before the typical 1-hour STS
	 * session expires). */
	CONF_ITEM_UI32("refresh_interval_seconds", 60, 3600, 600,
		       rgw_export, rgw_refresh_interval_seconds),
	CONFIG_EOL
};

static struct config_block export_param_block = {
	.dbus_interface_name = "org.ganesha.nfsd.config.fsal.rgw-export%d",
	.blk_desc.name = "FSAL",
	.blk_desc.type = CONFIG_BLOCK,
	.blk_desc.u.blk.init = noop_conf_init,
	.blk_desc.u.blk.params = export_params,
	.blk_desc.u.blk.commit = noop_conf_commit
};

/*
 * Split an export path into a bucket name (first component) and an optional
 * prefix (remainder). Returned bucket/prefix point into the caller-owned
 * rgw_fullpath copy and are not separately allocated.
 *
 *   "/"                -> bucket=NULL,    prefix=NULL
 *   "/bucket"          -> bucket="bucket", prefix=NULL
 *   "bucket"           -> bucket="bucket", prefix=NULL
 *   "/bucket/foo"      -> bucket="bucket", prefix="foo"
 *   "/bucket/foo/bar"  -> bucket="bucket", prefix="foo/bar"
 *
 * The caller must NUL-terminate the bucket in the supplied buffer.
 */
static void rgw_split_path(char *buf, char **bucket_out, char **prefix_out)
{
	char *p = buf;
	char *slash;

	*bucket_out = NULL;
	*prefix_out = NULL;

	if (p == NULL || *p == '\0')
		return;

	/* Skip leading '/'. */
	while (*p == '/')
		p++;

	if (*p == '\0')
		return;

	*bucket_out = p;

	slash = strchr(p, '/');
	if (slash == NULL)
		return;

	*slash = '\0';
	p = slash + 1;

	/* Skip any extra '/'. */
	while (*p == '/')
		p++;

	if (*p == '\0')
		return;

	*prefix_out = p;
}

#ifdef USE_FSAL_RGW_ASSUME_ROLE
/* Refresh-thread loop. Sleeps until refresh_interval_seconds before the
 * cached STS expiration, calls rgw_assume_role to mint a new session,
 * and rgw_set_credentials to swap them in on the live rgw_fs. Wakes
 * early on shutdown via the condvar.  Logs and retries on transient
 * failures with a backoff so a misconfigured role doesn't hot-loop. */
static void *rgw_sts_refresh_loop(void *arg)
{
	struct rgw_export *export = arg;
	const char *session_name = export->rgw_role_session_name;
	uint32_t backoff = 5;

	if (session_name == NULL || *session_name == '\0') {
		session_name = "ganesha-fsal-rgw";
	}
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
		if (wait_secs < 1) {
			wait_secs = 1;
		}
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
		rc = rgw_assume_role(RGWFSM.rgw,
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
				"STS refresh: AssumeRole failed for role=%s rc=%d; retrying in %us",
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
			if (backoff < 60) {
				backoff *= 2;
			}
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
				"STS refresh: rgw_set_credentials failed rc=%d; will retry",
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
			rgw_iso8601_to_time(new_creds.expiration);
		PTHREAD_MUTEX_unlock(&export->sts_mtx);
		LogInfo(COMPONENT_FSAL,
			"STS refresh: rotated credentials for role=%s exp=%s",
			export->rgw_role_arn, new_creds.expiration);
	}
	return NULL;
}

static int rgw_sts_refresh_start(struct rgw_export *export)
{
	int rc;

	PTHREAD_MUTEX_init(&export->sts_mtx, NULL);
	pthread_cond_init(&export->sts_cv, NULL);
	export->sts_shutdown = false;
	rc = pthread_create(&export->sts_refresh_thread, NULL,
			    rgw_sts_refresh_loop, export);
	if (rc != 0) {
		PTHREAD_MUTEX_destroy(&export->sts_mtx);
		pthread_cond_destroy(&export->sts_cv);
		LogCrit(COMPONENT_FSAL,
			"Failed to start STS refresh thread (errno=%d)", rc);
		return -rc;
	}
	export->sts_refresh_thread_running = true;
	return 0;
}
#endif /* USE_FSAL_RGW_ASSUME_ROLE */

static fsal_status_t create_export(struct fsal_module *module_in,
				   void *parse_node,
				   struct config_error_type *err_type,
				   const struct fsal_up_vector *up_ops)
{
	/* The status code to return */
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 };
	/* The internal export object */
	struct rgw_export *export = NULL;
	/* The 'private' root handle */
	struct rgw_handle *handle = NULL;
	/* Stat for root */
	struct stat st;
	/* Return code */
	int rc = 0;
	/* Return code from RGW calls */
	int rgw_status;
	/* True if we have called fsal_export_init */
	bool initialized = false;
	/* Mutable copy of the export path so we can split it in place. */
	char *path_buf = NULL;
	/* Pointers into path_buf produced by rgw_split_path. */
	char *bucket = NULL;
	char *prefix = NULL;

	/* once */
	if (!RGWFSM.rgw) {
		PTHREAD_MUTEX_lock(&init_mtx);
		if (!RGWFSM.rgw) {
			char *conf_path = NULL;
			char *inst_name = NULL;
			char *cluster = NULL;

			int argc = 1;
			char *argv[5] = { "nfs-ganesha", NULL, NULL, NULL,
					  NULL };
			int clen;

			if (RGWFSM.conf_path) {
				if (access(RGWFSM.conf_path, F_OK)) {
					LogCrit(COMPONENT_FSAL,
						"ceph.conf path does not exist");
				}
				clen = strlen(RGWFSM.conf_path) + 8;
				conf_path = (char *)gsh_malloc(clen);
				(void)sprintf(conf_path, "--conf=%s",
					      RGWFSM.conf_path);
				argv[argc] = conf_path;
				++argc;
			}

			if (RGWFSM.name) {
				clen = strlen(RGWFSM.name) + 8;
				inst_name = (char *)gsh_malloc(clen);
				(void)sprintf(inst_name, "--name=%s",
					      RGWFSM.name);
				argv[argc] = inst_name;
				++argc;
			}

			if (RGWFSM.cluster) {
				clen = strlen(RGWFSM.cluster) + 8;
				cluster = (char *)gsh_malloc(clen);
				(void)sprintf(cluster, "--cluster=%s",
					      RGWFSM.cluster);
				argv[argc] = cluster;
				++argc;
			}

			if (RGWFSM.init_args) {
				argv[argc] = RGWFSM.init_args;
				++argc;
			}

			rc = librgw_create(&RGWFSM.rgw, argc, argv);
			if (rc != 0) {
				LogCrit(COMPONENT_FSAL,
					"RGW module: librgw init failed (%d)",
					rc);
			}

			gsh_free(conf_path);
			gsh_free(inst_name);
			gsh_free(cluster);
		}
		PTHREAD_MUTEX_unlock(&init_mtx);
	}

	if (rc != 0) {
		status.major = ERR_FSAL_BAD_INIT;
		goto error;
	}

	export = gsh_calloc(1, sizeof(struct rgw_export));
	fsal_export_init(&export->export);
	export_ops_init(&export->export.exp_ops);

	/* get params for this export, if any */
	if (parse_node) {
		rc = load_config_from_node(parse_node, &export_param_block,
					   export, true, err_type);

		if (rc != 0) {
			gsh_free(export);
			return fsalstat(ERR_FSAL_INVAL, 0);
		}
	}

	initialized = true;

	{
		const char *rgw_fullpath = CTX_FULLPATH(op_ctx);

		path_buf = gsh_strdup(rgw_fullpath);
		rgw_split_path(path_buf, &bucket, &prefix);
	}

	/* If RoleArn is set, the user_id/access_key_id/secret_access_key in
	 * the export config are bootstrap credentials. Call sts:AssumeRole
	 * (in-process via librgw) and use the issued temporary credentials
	 * for the actual mount. The bootstrap creds are not handed to
	 * librgw -- only the STS-issued session is. */
	const char *mount_uid = export->rgw_user_id;
	const char *mount_ak = export->rgw_access_key_id;
	const char *mount_sk = export->rgw_secret_access_key;
	const char *mount_session_token = NULL;
#ifdef USE_FSAL_RGW_ASSUME_ROLE
	struct rgw_sts_credentials sts_creds;

	if (export->rgw_role_arn != NULL && *export->rgw_role_arn) {
		const char *session_name = export->rgw_role_session_name;

		if (session_name == NULL || *session_name == '\0') {
			session_name = "ganesha-fsal-rgw";
		}
		memset(&sts_creds, 0, sizeof(sts_creds));
		rc = rgw_assume_role(RGWFSM.rgw,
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
				"AssumeRole failed for export %s role=%s rc=%d",
				CTX_FULLPATH(op_ctx), export->rgw_role_arn, rc);
			status = rgw2fsal_error(rc);
			goto error;
		}
		export->sts_access_key = gsh_strdup(sts_creds.access_key_id);
		export->sts_secret_key = gsh_strdup(sts_creds.secret_access_key);
		export->sts_session_token = gsh_strdup(sts_creds.session_token);
		export->sts_expiration =
			rgw_iso8601_to_time(sts_creds.expiration);
		LogInfo(COMPONENT_FSAL,
			"AssumeRole ok for export %s role=%s session=%s exp=%s",
			CTX_FULLPATH(op_ctx), export->rgw_role_arn,
			session_name, sts_creds.expiration);
		mount_ak = export->sts_access_key;
		mount_sk = export->sts_secret_key;
		mount_session_token = export->sts_session_token;
	}
#else
	if (export->rgw_role_arn != NULL && *export->rgw_role_arn) {
		LogCrit(COMPONENT_FSAL,
			"role_arn set but FSAL_RGW was built against librgw "
			"without rgw_assume_role (need >=1.4.0)");
		status.major = ERR_FSAL_INVAL;
		goto error;
	}
#endif

#ifdef USE_FSAL_RGW_MOUNT3
	/* Always go through rgw_mount3.  When mount_session_token is NULL
	 * it behaves identically to rgw_mount2; when set, librgw decodes
	 * and validates the STS token at mount. */
	rgw_status = rgw_mount3(RGWFSM.rgw, mount_uid, mount_ak, mount_sk,
				mount_session_token,
				bucket != NULL ? bucket : "/",
				&export->rgw_fs, RGW_MOUNT_FLAG_NONE);
#elif defined(USE_FSAL_RGW_MOUNT2)
	/* mount2 lets us root the librgw fs at a specific bucket so that
	 * account-owned buckets work without depending on the user's bucket
	 * list (which is empty for an account root user — accounts own
	 * buckets, users do not). */
	if (bucket != NULL) {
		rgw_status = rgw_mount2(RGWFSM.rgw, mount_uid, mount_ak, mount_sk,
					bucket, &export->rgw_fs,
					RGW_MOUNT_FLAG_NONE);
	} else {
		rgw_status = rgw_mount(RGWFSM.rgw, mount_uid, mount_ak, mount_sk,
				       &export->rgw_fs, RGW_MOUNT_FLAG_NONE);
	}
#else
	/* Without mount2, librgw always roots at the user namespace and we
	 * resolve bucket/prefix below via rgw_lookup. */
	rgw_status = rgw_mount(RGWFSM.rgw, mount_uid, mount_ak, mount_sk,
			       &export->rgw_fs, RGW_MOUNT_FLAG_NONE);
#endif
	if (rgw_status != 0) {
		status.major = ERR_FSAL_SERVERFAULT;
		LogCrit(COMPONENT_FSAL, "Unable to mount RGW cluster for %s.",
			CTX_FULLPATH(op_ctx));
		if (rgw_status == -EINVAL) {
			LogCrit(COMPONENT_FSAL,
				"Authorization Failed for user %s ",
				export->rgw_user_id);
		}
		goto error;
	}

	export->root_fh = export->rgw_fs->root_fh;

#ifndef USE_FSAL_RGW_MOUNT2
	/* No mount2: descend into the bucket from the user namespace. */
	if (bucket != NULL) {
		struct rgw_file_handle *next_fh = NULL;

		rc = rgw_lookup(export->rgw_fs, export->root_fh, bucket,
				&next_fh, NULL, 0, RGW_LOOKUP_FLAG_NONE);
		if (rc < 0) {
			LogCrit(COMPONENT_FSAL,
				"Unable to look up bucket '%s' for export %s (%d).",
				bucket, CTX_FULLPATH(op_ctx), rc);
			status = rgw2fsal_error(rc);
			goto error;
		}
		export->root_fh = next_fh;
	}
#endif

	/* Walk any remaining prefix components so the export root presents
	 * the contents of s3://bucket/<prefix>/ to NFS clients. */
	if (prefix != NULL) {
		char *save = NULL;
		char *component;
		char *prefix_copy = gsh_strdup(prefix);

		for (component = strtok_r(prefix_copy, "/", &save);
		     component != NULL;
		     component = strtok_r(NULL, "/", &save)) {
			struct rgw_file_handle *next_fh = NULL;
			struct rgw_file_handle *prev_fh = export->root_fh;

			rc = rgw_lookup(export->rgw_fs, prev_fh, component,
					&next_fh, NULL, 0,
					RGW_LOOKUP_FLAG_NONE);
			if (rc < 0) {
				LogCrit(COMPONENT_FSAL,
					"Unable to resolve prefix component '%s' for export %s (%d).",
					component, CTX_FULLPATH(op_ctx), rc);
				gsh_free(prefix_copy);
				status = rgw2fsal_error(rc);
				goto error;
			}

			/* Drop the ref on any intermediate fh — only librgw's
			 * own root and the eventual deepest fh persist. */
			if (prev_fh != export->rgw_fs->root_fh) {
				(void)rgw_fh_rele(export->rgw_fs, prev_fh, 0);
			}
			export->root_fh = next_fh;
		}
		gsh_free(prefix_copy);
	}

	if (fsal_attach_export(module_in, &export->export.exports) != 0) {
		status.major = ERR_FSAL_SERVERFAULT;
		LogCrit(COMPONENT_FSAL, "Unable to attach export for %s.",
			CTX_FULLPATH(op_ctx));
		goto error;
	}

	if (rgw_register_invalidate(export->rgw_fs, rgw_fs_invalidate,
				    up_ops->up_fsal_export,
				    RGW_REG_INVALIDATE_FLAG_NONE) != 0) {
		LogCrit(COMPONENT_FSAL,
			"Unable to register invalidates for %s.",
			CTX_FULLPATH(op_ctx));
		goto error;
	}

	export->export.fsal = module_in;

	LogDebug(COMPONENT_FSAL, "RGW module export %s.", CTX_FULLPATH(op_ctx));

	rc = rgw_getattr(export->rgw_fs, export->root_fh, &st,
			 RGW_GETATTR_FLAG_NONE);
	if (rc < 0) {
		status = rgw2fsal_error(rc);
		goto error;
	}

	rc = construct_handle(export, export->root_fh, &st, &handle);
	if (rc < 0) {
		status = rgw2fsal_error(rc);
		goto error;
	}

	op_ctx->fsal_export = &export->export;

	export->root = handle;
	export->export.up_ops = up_ops;

#ifdef USE_FSAL_RGW_ASSUME_ROLE
	/* Spawn the refresh thread now that the mount is fully set up.
	 * Do this last so we never start the thread for an export that
	 * fails further down. */
	if (export->rgw_role_arn != NULL && *export->rgw_role_arn) {
		rc = rgw_sts_refresh_start(export);
		if (rc < 0) {
			status = rgw2fsal_error(rc);
			goto error;
		}
	}
#endif

	gsh_free(path_buf);
	return status;

error:
	gsh_free(path_buf);
	gsh_free(export);

	if (initialized)
		initialized = false;

	return status;
}

/**
 * @brief Initialize and register the FSAL
 *
 * This function initializes the FSAL module handle, being called
 * before any configuration or even mounting of a RGW cluster.  It
 * exists solely to produce a properly constructed FSAL module
 * handle.
 */

MODULE_INIT void init(void)
{
	struct fsal_module *myself = &RGWFSM.fsal;

	PTHREAD_MUTEX_init(&init_mtx, NULL);

	LogDebug(COMPONENT_FSAL, "RGW module registering.");

	if (register_fsal(myself, module_name, FSAL_MAJOR_VERSION,
			  FSAL_MINOR_VERSION, FSAL_ID_RGW) != 0) {
		/* The register_fsal function prints its own log
		   message if it fails */
		LogCrit(COMPONENT_FSAL, "RGW module failed to register.");
	}

	/* Set up module operations */
	myself->m_ops.create_export = create_export;
	myself->m_ops.init_config = init_config;

	/* Initialize the fsal_obj_handle ops for FSAL RGW */
	handle_ops_init(&RGWFSM.handle_ops);
}

/**
 * @brief Release FSAL resources
 *
 * This function unregisters the FSAL and frees its module handle.  The
 * FSAL also has an open instance of the rgw library, so we also need to
 * release that.
 */

MODULE_FINI void finish(void)
{
	int ret;

	LogDebug(COMPONENT_FSAL, "RGW module finishing.");

	ret = unregister_fsal(&RGWFSM.fsal);
	if (ret != 0) {
		LogCrit(COMPONENT_FSAL, "RGW: unregister_fsal failed (%d)",
			ret);
	}

	/* release the library */
	if (RGWFSM.rgw) {
		librgw_shutdown(RGWFSM.rgw);
	}

	PTHREAD_MUTEX_destroy(&init_mtx);
}
