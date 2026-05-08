/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Copyright © Red Hat 2015
 * Author: Orit Wasserman <owasserm@redhat.com>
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
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA
 *
 * -------------
 */

/**
 * @file   internal.h
 * @brief Internal declarations for the RGW FSAL
 *
 * This file includes declarations of data types, functions,
 * variables, and constants for the RGW FSAL.
 */

#ifndef FSAL_RGW_INTERNAL_INTERNAL
#define FSAL_RGW_INTERNAL_INTERNAL

#include <stdbool.h>
#include <uuid/uuid.h>
#include <dirent.h> /* NAME_MAX */

#include "fsal.h"
#include "fsal_types.h"
#include "fsal_api.h"
#include "fsal_convert.h"
#include "sal_data.h"

#include <include/rados/librgw.h>
#include <include/rados/rgw_file.h>

#if (!GSH_CHECK_VERSION(1, 2, 1, LIBRGW_FILE_VER_MAJOR, LIBRGW_FILE_VER_MINOR, \
			LIBRGW_FILE_VER_EXTRA))
#error rados/rgw_file.h version unsupported (require >= 1.2.1)
#endif

/**
 * RGW Main (global) module object
 */

struct rgw_fsal_module {
	struct fsal_module fsal;
	struct fsal_obj_ops handle_ops;
	char *conf_path;
	char *name;
	char *cluster;
	char *init_args;
	/* HTTP(S) endpoint to use when calling sts:AssumeRole for any
	 * export that has a RoleArn set. Required when at least one export
	 * uses RoleArn; ignored otherwise. */
	char *sts_endpoint;
	librgw_t rgw;
};
extern struct rgw_fsal_module RGWFSM;

/* user_id may be an RGW account-root identity (e.g. an IAM-style ARN), so
 * size it generously rather than the legacy 32 chars. */
#define MAXUIDLEN 256
#define MAXKEYLEN 20
#define MAXSECRETLEN 40
/* AWS limits role ARNs to 2048 chars; sized to match. */
#define MAXARNLEN 2048
/* AWS limits role session names to 64 chars. */
#define MAXSESSIONLEN 64
/* AWS limits STS endpoint URLs to <=1024 chars. */
#define MAXENDPOINTLEN 1024
/* STS-issued temporary credentials are typically 32-char access key,
 * 64-char secret, and ~512-char base64 session token. Size generously. */
#define MAXSTSKEYLEN 64
#define MAXSTSSECRETLEN 96
#define MAXSTSTOKENLEN 4096

/**
 * RGW internal export object
 */

struct rgw_export {
	struct fsal_export export; /*< The public export object */
	struct rgw_fs *rgw_fs; /*< "Opaque" fs handle */
	struct rgw_handle *root; /*< root handle */
	struct rgw_file_handle *root_fh; /*< Effective root for this export.
					   *  Equals rgw_fs->root_fh when no
					   *  prefix walk was done; otherwise
					   *  the deepest walked prefix dir. */
	char *rgw_name;
	char *rgw_user_id;
	char *rgw_access_key_id;     /*< bootstrap or permanent access key */
	char *rgw_secret_access_key; /*< bootstrap or permanent secret */

	/* STS / role-assumption configuration. When rgw_role_arn is set, the
	 * Access_Key_Id / Secret_Access_Key above are treated as bootstrap
	 * credentials used to AssumeRole; the STS-issued temporary creds are
	 * what we hand to librgw via rgw_mount3.
	 */
	char *rgw_role_arn;
	char *rgw_role_session_name;
	uint32_t rgw_refresh_interval_seconds;

	/* Cached STS-issued credentials and refresh-thread state. Only used
	 * when rgw_role_arn is set. */
	char *sts_access_key;
	char *sts_secret_key;
	char *sts_session_token;
	time_t sts_expiration;          /*< absolute, seconds since epoch */
	pthread_t sts_refresh_thread;
	bool sts_refresh_thread_running;
	bool sts_shutdown;
	pthread_mutex_t sts_mtx;
	pthread_cond_t sts_cv;
};

/**
 * The RGW FSAL internal handle
 */

struct rgw_handle {
	struct fsal_obj_handle handle; /*< The public handle */
	struct rgw_file_handle *rgw_fh; /*< RGW-internal file handle */
	/* XXXX remove ptr to up-ops--we can always follow export! */
	const struct fsal_up_vector *up_ops; /*< Upcall operations */
	struct rgw_export *export; /*< The first export this handle
					 *< belongs to */
	struct fsal_share share;
	fsal_openflags_t openflags;
};

/**
 * RGW "file descriptor"
 */
struct rgw_open_state {
	struct state_t gsh_open;
	fsal_openflags_t openflags;
};

/**
 * The attributes this FSAL can interpret or supply.
 * Currently FSAL_RGW uses posix2fsal_attributes, so we should indicate support
 * for at least those attributes.
 */
#ifdef USE_FSAL_RGW_XATTRS
#define RGW_SUPPORTED_ATTRIBUTES ((ATTRS_POSIX | ATTR4_XATTR))
#else
#define RGW_SUPPORTED_ATTRIBUTES (ATTRS_POSIX)
#endif

/**
 * The attributes this FSAL can set.
 */
#ifdef USE_FSAL_RGW_XATTRS
#define RGW_SETTABLE_ATTRIBUTES                                                \
	((const attrmask_t)(ATTR_MODE | ATTR_OWNER | ATTR_GROUP | ATTR_ATIME | \
			    ATTR_CTIME | ATTR_MTIME | ATTR_SIZE |              \
			    ATTR_MTIME_SERVER | ATTR_ATIME_SERVER |            \
			    ATTR4_XATTR))
#else
#define RGW_SETTABLE_ATTRIBUTES                                                \
	((const attrmask_t)(ATTR_MODE | ATTR_OWNER | ATTR_GROUP | ATTR_ATIME | \
			    ATTR_CTIME | ATTR_MTIME | ATTR_SIZE |              \
			    ATTR_MTIME_SERVER | ATTR_ATIME_SERVER))
#endif

/**
 * Linux supports a stripe pattern with no more than 4096 stripes, but
 * for now we stick to 1024 to keep them da_addrs from being too
 * gigantic.
 */

static const size_t BIGGEST_PATTERN = 1024;

/* Prototypes */
int construct_handle(struct rgw_export *export,
		     struct rgw_file_handle *rgw_file_handle, struct stat *st,
		     struct rgw_handle **obj);
void deconstruct_handle(struct rgw_handle *obj);

fsal_status_t rgw2fsal_error(const int errorcode);

/* Parse an ISO 8601 UTC timestamp like "2026-05-09T00:27:47Z" or
 * "2026-05-09T00:27:47.135185700Z" into seconds-since-epoch.  Returns 0
 * on parse failure (caller treats that as "no expiration known"). */
time_t rgw_iso8601_to_time(const char *iso);
void export_ops_init(struct export_ops *ops);
void handle_ops_init(struct fsal_obj_ops *ops);
struct state_t *rgw_alloc_state(struct fsal_export *exp_hdl,
				enum state_type state_type,
				struct state_t *related_state);
void rgw_fs_invalidate(void *handle, struct rgw_fh_hk fh_hk);
#endif /* !FSAL_RGW_INTERNAL_INTERNAL */
