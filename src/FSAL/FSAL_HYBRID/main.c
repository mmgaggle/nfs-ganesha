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
 * FSAL_HYBRID/main.c -- module init / register / config.
 *
 * Phase 1 scope: load + register the module; init_config + create_export
 * are wired up but create_export currently rejects the export with
 * ENOTSUP until Phase 1.1 lands the libcephfs + librgw bring-up.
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

static const char *module_name = "HYBRID";

/**
 * HYBRID global module object.  Capability flags mirror FSAL_CEPH where
 * possible (since the upper edge is cephfs-backed for everything except
 * stub-read copy-up).
 */
struct hybrid_fsal_module HYBRIDFSM = { .fsal = {
	.fs_info = {
		.maxfilesize = INT64_MAX,
		.maxlink = _POSIX_LINK_MAX,
		.maxnamelen = 1024,
		.maxpathlen = 1024,
		.no_trunc = true,
		.chown_restricted = false,
		.case_insensitive = false,
		.case_preserving = true,
		.link_support = true,
		.symlink_support = true,
		.lock_support = false,
		.lock_support_async_block = false,
		.named_attr = true,
		.unique_handles = true,
		.acl_support = 0,
		.cansettime = true,
		.homogenous = true,
		.supported_attrs = HYBRID_SUPPORTED_ATTRS,
		.maxread = FSAL_MAXIOSIZE,
		.maxwrite = FSAL_MAXIOSIZE,
		.umask = 0,
		.rename_changes_key = false,
		.compute_readdir_cookie = false,
		.whence_is_name = false,
		.expire_time_parent = -1,
		.xattr_support = true,
		.readdir_mode = FSAL_RDDIR_CHUNK_ALWAYS,
	},
} };

/* Module-level config items.  ceph_conf is shared between libcephfs
 * and librgw -- they both read the same ceph.conf. */
static struct config_item hybrid_items[] = {
	CONF_ITEM_PATH("ceph_conf", 1, MAXPATHLEN, NULL,
		       hybrid_fsal_module, conf_path),
	CONF_ITEM_STR("rgw_name", 1, MAXPATHLEN, NULL,
		      hybrid_fsal_module, rgw_name),
	CONF_ITEM_STR("rgw_cluster", 1, MAXPATHLEN, NULL,
		      hybrid_fsal_module, rgw_cluster),
	CONF_ITEM_STR("rgw_init_args", 1, MAXPATHLEN, NULL,
		      hybrid_fsal_module, rgw_init_args),
	CONF_ITEM_STR("sts_endpoint", 1, HYBRID_MAX_ENDPOINT, NULL,
		      hybrid_fsal_module, sts_endpoint),
	CONF_ITEM_MODE("umask", 0, hybrid_fsal_module, fsal.fs_info.umask),
	CONFIG_EOL
};

static struct config_block hybrid_block = {
	.dbus_interface_name = "org.ganesha.nfsd.config.fsal.hybrid",
	.blk_desc.name = "HYBRID",
	.blk_desc.type = CONFIG_BLOCK,
	.blk_desc.flags = CONFIG_UNIQUE,
	.blk_desc.u.blk.init = noop_conf_init,
	.blk_desc.u.blk.params = hybrid_items,
	.blk_desc.u.blk.commit = noop_conf_commit,
};

/**
 * @brief Module-level init_config.
 */
static fsal_status_t init_config(struct fsal_module *module_in,
				 config_file_t config_struct,
				 struct config_error_type *err_type)
{
	struct hybrid_fsal_module *myself =
		container_of(module_in, struct hybrid_fsal_module, fsal);

	LogDebug(COMPONENT_FSAL, "HYBRID module setup.");

	(void)load_config_from_parse(config_struct, &hybrid_block, myself,
				     true, err_type);
	if (!config_error_is_harmless(err_type))
		return fsalstat(ERR_FSAL_INVAL, 0);

	display_fsinfo(&myself->fsal);
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief create_export -- Phase 1 stub.
 *
 * Phase 1.1 will fill this in with libcephfs + librgw bring-up.  For
 * now we reject the export so Ganesha startup fails loudly rather than
 * appearing to succeed.
 */
static fsal_status_t create_export(struct fsal_module *module_in,
				   void *parse_node,
				   struct config_error_type *err_type,
				   const struct fsal_up_vector *up_ops)
{
	LogCrit(COMPONENT_FSAL,
		"FSAL_HYBRID create_export: not yet implemented (Phase 1.1)");
	return fsalstat(ERR_FSAL_NOTSUPP, ENOTSUP);
}

/**
 * @brief Initialize and register the HYBRID FSAL module.
 *
 * NOTE: we register with FSAL_ID_EXPERIMENTAL pending an official
 * fsal_id allocation in src/include/fsal_pnfs.h.  An EXPERIMENTAL
 * registration will collide on the wire with any other FSAL using the
 * same id, but Ganesha-internally that just means we can't load two
 * such FSALs in the same daemon -- fine for Phase 1.
 */
MODULE_INIT void init(void)
{
	struct fsal_module *myself = &HYBRIDFSM.fsal;

	LogDebug(COMPONENT_FSAL, "HYBRID module registering.");

	if (register_fsal(myself, module_name, FSAL_MAJOR_VERSION,
			  FSAL_MINOR_VERSION, FSAL_ID_EXPERIMENTAL) != 0) {
		LogCrit(COMPONENT_FSAL,
			"HYBRID module failed to register.");
		return;
	}

	myself->m_ops.create_export = create_export;
	myself->m_ops.init_config = init_config;

	handle_ops_init(&HYBRIDFSM.handle_ops);
}

/**
 * @brief Release FSAL resources.
 */
MODULE_FINI void finish(void)
{
	int ret;

	LogDebug(COMPONENT_FSAL, "HYBRID module finishing.");

	ret = unregister_fsal(&HYBRIDFSM.fsal);
	if (ret != 0) {
		LogCrit(COMPONENT_FSAL,
			"HYBRID: unregister_fsal failed (%d)", ret);
	}

	if (HYBRIDFSM.rgw) {
		librgw_shutdown(HYBRIDFSM.rgw);
		HYBRIDFSM.rgw = NULL;
	}
}
