/*
   +----------------------------------------------------------------------+
   | Zend Engine                                                          |
   +----------------------------------------------------------------------+
   | Copyright © Zend Technologies Ltd., a subsidiary company of          |
   |     Perforce Software, Inc., and Contributors.                       |
   +----------------------------------------------------------------------+
   | This source file is subject to the Modified BSD License that is      |
   | bundled with this package in the file LICENSE, and is available      |
   | through the World Wide Web at <https://www.php.net/license/>.        |
   |                                                                      |
   | SPDX-License-Identifier: BSD-3-Clause                                |
   +----------------------------------------------------------------------+
   | Authors: Gina Peter Banyard <girgias@php.net>                        |
   +----------------------------------------------------------------------+
*/

#ifndef _ZEND_AUTOLOAD_H
#define _ZEND_AUTOLOAD_H

#include "zend_string.h"
#include "zend_hash.h"
#include "zend_API.h"
#include "zend.h"

ZEND_API zend_class_entry *zend_perform_class_autoload(zend_string *class_name, zend_string *lc_name);
ZEND_API void zend_autoload_register_class_loader(zend_fcall_info_cache *fcc, bool prepend);
ZEND_API bool zend_autoload_unregister_class_loader(const zend_fcall_info_cache *fcc);
ZEND_API void zend_autoload_fcc_map_to_callable_zval_map(zval *return_value);
/* Only for deprecated strange behaviour of spl_autoload_unregister() */
ZEND_API void zend_autoload_clean_class_loaders(void);
/* The registered class loaders, set aside (for a SAPI that serves several
 * requests with one script). The snapshot is a table owned by the caller. */
typedef HashTable zend_autoload_snapshot;
ZEND_API zend_autoload_snapshot *zend_autoload_snapshot_create(void);
/* Replaces the registered loaders with the snapshot's and frees the snapshot. */
ZEND_API void zend_autoload_snapshot_restore(zend_autoload_snapshot *snapshot);
ZEND_API void zend_autoload_snapshot_free(zend_autoload_snapshot *snapshot);
ZEND_API zend_autoload_snapshot *zend_autoload_snapshot_dup(const zend_autoload_snapshot *snapshot);
/* Installs the snapshot (or a copy of one, may be NULL) as the registered
 * loaders and returns the ones that were registered, as a snapshot. */
ZEND_API zend_autoload_snapshot *zend_autoload_snapshot_swap(zend_autoload_snapshot *snapshot);
void zend_autoload_shutdown(void);

#endif
