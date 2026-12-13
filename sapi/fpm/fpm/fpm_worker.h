/*
   +----------------------------------------------------------------------+
   | Copyright © The PHP Group and Contributors.                          |
   +----------------------------------------------------------------------+
   | This source file is subject to the Modified BSD License that is      |
   | bundled with this package in the file LICENSE, and is available      |
   | through the World Wide Web at <https://www.php.net/license/>.        |
   |                                                                      |
   | SPDX-License-Identifier: BSD-3-Clause                                |
   +----------------------------------------------------------------------+
*/

#ifndef FPM_WORKER_H
#define FPM_WORKER_H 1

/* fastcgi.h has to be included first, it has no include guard */
#include "zend_types.h"

/* True while a worker mode child runs PHP code that is not tied to a client
 * request: while the worker script boots and between two requests. */
extern ZEND_EXT_TLS bool fpm_worker_idle;

/* Serves requests with the pool's worker script until the child has to exit,
 * up to concurrency of them at once. */
void fpm_worker_run(fcgi_request *request, const char *script, int max_requests, int concurrency);

/* Implemented in fpm_main.c */
void fpm_main_init_request_info(fcgi_request *request);
void fpm_main_close_request_body(void);
/* Puts fd in place of the descriptor of the running request's REQUEST_BODY_FILE and
 * returns the one it replaces: a request that is set aside keeps its own. */
int fpm_main_swap_request_body_fd(int fd);
void fpm_main_apply_error_header(void);

#endif
