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
   | Author: Jason Greene <jason@inetgurus.net>                           |
   +----------------------------------------------------------------------+
 */

#define PCNTL_DEBUG 0

#if PCNTL_DEBUG
#define DEBUG_OUT printf("DEBUG: ");printf
#define IF_DEBUG(z) z
#else
#define IF_DEBUG(z)
#endif

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "php.h"
#include "ext/standard/info.h"
#include "ext/standard/php_filestat.h"
#include "php_signal.h"
#include "php_ticks.h"
#include "zend_exceptions.h"
#include "zend_fibers.h"
#include "zend_async_API.h"
#include "main/php_network.h"
#include "main/php_main.h"

#if defined(HAVE_GETPRIORITY) || defined(HAVE_SETPRIORITY) || defined(HAVE_WAIT3)
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>
#endif

#ifdef HAVE_WAITID
#if defined (HAVE_DECL_P_ALL) && HAVE_DECL_P_ALL == 1
#define HAVE_POSIX_IDTYPES 1
#endif
#if defined (HAVE_DECL_P_PIDFD) && HAVE_DECL_P_PIDFD == 1
#define HAVE_LINUX_IDTYPES 1
#endif
#if defined (HAVE_DECL_P_UID) && HAVE_DECL_P_UID == 1
#define HAVE_NETBSD_IDTYPES 1
#endif
#if defined (HAVE_DECL_P_JAILID) && HAVE_DECL_P_JAILID == 1
#define HAVE_FREEBSD_IDTYPES 1
#endif
#endif

#include "php_pcntl.h"
#include <errno.h>
#if defined(HAVE_UNSHARE) || defined(HAVE_SCHED_SETAFFINITY) || defined(HAVE_SCHED_GETCPU)
#include <sched.h>
#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/cpuset.h>
typedef cpuset_t cpu_set_t;
#endif
 #define PCNTL_CPUSET(mask) &mask
 #define PCNTL_CPUSET_SIZE(mask) sizeof(mask)
 #define PCNTL_CPU_ISSET(i, mask) CPU_ISSET(i, &mask)
 #define PCNTL_CPU_SET(i, mask) CPU_SET(i, &mask)
 #define PCNTL_CPU_ZERO(mask) CPU_ZERO(&mask)
 #define PCNTL_CPU_DESTROY(mask) ((void)0)
#elif defined(__NetBSD__)
#include <sys/syscall.h>
#include <sched.h>
typedef cpuset_t *cpu_set_t;
 #define sched_getaffinity(p, c, m) syscall(SYS__sched_getaffinity, p, 0, c, m)
 #define sched_setaffinity(p, c, m) syscall(SYS__sched_setaffinity, p, 0, c, m)
 #define PCNTL_CPUSET(mask) mask
 #define PCNTL_CPUSET_SIZE(mask) cpuset_size(mask)
 #define PCNTL_CPU_ISSET(i, mask) cpuset_isset((cpuid_t)i, mask)
 #define PCNTL_CPU_SET(i, mask) cpuset_set((cpuid_t)i, mask)
 #define PCNTL_CPU_ZERO(mask)										\
	do {												\
		mask = cpuset_create(); 								\
		if (UNEXPECTED(!mask)) {								\
			php_error_docref(NULL, E_WARNING, "cpuset_create: Insufficient memory");	\
			RETURN_FALSE;   								\
		}											\
		cpuset_zero(mask);									\
	} while(0)
 #define PCNTL_CPU_DESTROY(mask) cpuset_destroy(mask)
 #define HAVE_SCHED_SETAFFINITY 1
#elif defined(HAVE_PSET_BIND)
#include <sys/pset.h>
typedef psetid_t cpu_set_t;
 #define sched_getaffinity(p, c, m) pset_bind(PS_QUERY, P_PID, p, &m)
 #define sched_setaffinity(p, c, m) pset_bind(m, P_PID, (p <= 0 ? getpid() : p), NULL)
 #define PCNTL_CPUSET(mask) mask
 #define PCNTL_CPU_ISSET(i, mask) (pset_assign(PS_QUERY, (processorid_t)i, &query) == 0 && query == mask)
 #define PCNTL_CPU_SET(i, mask) pset_assign(mask, (processorid_t)i, NULL)
 #define PCNTL_CPU_ZERO(mask) 														\
	psetid_t query;																	\
	do {																			\
		if (UNEXPECTED(pset_create(&mask) != 0)) {									\
			php_error_docref(NULL, E_WARNING, "pset_create: %s", strerror(errno));	\
			RETURN_FALSE;															\
		}																			\
	 } while (0)
 #define PCNTL_CPU_DESTROY(mask) 													\
	do {																			\
		if (UNEXPECTED(mask != PS_NONE && pset_destroy(mask) != 0)) {				\
			php_error_docref(NULL, E_WARNING, "pset_destroy: %s", strerror(errno));	\
		}																			\
	} while (0)
 #define HAVE_SCHED_SETAFFINITY 1
#endif

#if defined(HAVE_GETCPUID)
#include <sys/processor.h>
#define sched_getcpu getcpuid
#define HAVE_SCHED_GETCPU 1
#endif

#if defined(HAVE_PTHREAD_SET_QOS_CLASS_SELF_NP)
#include <pthread/qos.h>
#endif

#if defined(__linux__) && defined(HAVE_SYSCALL)
#  include <sys/syscall.h>
#  if defined(HAVE_DECL_SYS_WAITID) && HAVE_DECL_SYS_WAITID == 1
#    define HAVE_LINUX_RAW_SYSCALL_WAITID 1
#  endif
#  if defined(HAVE_DECL_SYS_PIDFD_OPEN) && HAVE_DECL_SYS_PIDFD_OPEN == 1
#    define HAVE_LINUX_RAW_SYSCALL_PIDFD_OPEN 1
#  endif
#endif

#if defined(HAVE_LINUX_RAW_SYSCALL_WAITID)
#include <unistd.h>
#endif

#ifdef HAVE_FORKX
#include <sys/fork.h>
#endif

#ifndef NSIG
# define NSIG 32
#endif

#define LONG_CONST(c) (zend_long) c

#include "Zend/zend_enum.h"
#include "Zend/zend_max_execution_timer.h"

#include "pcntl_arginfo.h"
#include "pcntl_decl.h"
static zend_class_entry *QosClass_ce;

ZEND_DECLARE_MODULE_GLOBALS(pcntl)
static PHP_GINIT_FUNCTION(pcntl);

zend_module_entry pcntl_module_entry = {
	STANDARD_MODULE_HEADER,
	"pcntl",
	ext_functions,
	PHP_MINIT(pcntl),
	NULL,
	PHP_RINIT(pcntl),
	PHP_RSHUTDOWN(pcntl),
	PHP_MINFO(pcntl),
	PHP_PCNTL_VERSION,
	PHP_MODULE_GLOBALS(pcntl),
	PHP_GINIT(pcntl),
	NULL,
	NULL,
	STANDARD_MODULE_PROPERTIES_EX
};

#ifdef COMPILE_DL_PCNTL
#ifdef ZTS
ZEND_TSRMLS_CACHE_DEFINE()
#endif
ZEND_GET_MODULE(pcntl)
#endif

static void (*orig_interrupt_function)(zend_execute_data *execute_data);

static void pcntl_signal_handler(int, siginfo_t*, void*);
static void pcntl_siginfo_to_zval(int, siginfo_t*, zval*);
static void pcntl_signal_dispatch(void);
static void pcntl_signal_dispatch_tick_function(int dummy_int, void *dummy_pointer);
static void pcntl_interrupt_function(zend_execute_data *execute_data);

static PHP_GINIT_FUNCTION(pcntl)
{
#if defined(COMPILE_DL_PCNTL) && defined(ZTS)
	ZEND_TSRMLS_CACHE_UPDATE();
#endif
	memset(pcntl_globals, 0, sizeof(*pcntl_globals));
}

PHP_RINIT_FUNCTION(pcntl)
{
	php_add_tick_function(pcntl_signal_dispatch_tick_function, NULL);
	zend_hash_init(&PCNTL_G(php_signal_table), 16, NULL, ZVAL_PTR_DTOR, 0);
	PCNTL_G(head) = PCNTL_G(tail) = PCNTL_G(spares) = NULL;
	PCNTL_G(async_signals) = 0;
	PCNTL_G(last_error) = 0;
	sigemptyset(&PCNTL_G(interrupting));
	PCNTL_G(num_signals) = NSIG;
#ifdef SIGRTMAX
	/* At least FreeBSD reports an incorrect NSIG that does not include realtime signals.
	 * As SIGRTMAX may be a dynamic value, adjust the value in INIT. */
	if (NSIG < SIGRTMAX + 1) {
		PCNTL_G(num_signals) = SIGRTMAX + 1;
	}
#endif
	return SUCCESS;
}

PHP_MINIT_FUNCTION(pcntl)
{
	QosClass_ce = register_class_Pcntl_QosClass();
	register_pcntl_symbols(module_number);
	orig_interrupt_function = zend_interrupt_function;
	zend_interrupt_function = pcntl_interrupt_function;

	return SUCCESS;
}

PHP_RSHUTDOWN_FUNCTION(pcntl)
{
	struct php_pcntl_pending_signal *sig;
	zend_long signo;
	zval *handle;

	/* Reset all signals to their default disposition */
	ZEND_HASH_FOREACH_NUM_KEY_VAL(&PCNTL_G(php_signal_table), signo, handle) {
		if (Z_TYPE_P(handle) != IS_LONG || Z_LVAL_P(handle) != (zend_long)SIG_DFL) {
			php_signal(signo, (Sigfunc *)(zend_long)SIG_DFL, false);
		}
	} ZEND_HASH_FOREACH_END();

	zend_hash_destroy(&PCNTL_G(php_signal_table));

	while (PCNTL_G(head)) {
		sig = PCNTL_G(head);
		PCNTL_G(head) = sig->next;
		efree(sig);
	}
	while (PCNTL_G(spares)) {
		sig = PCNTL_G(spares);
		PCNTL_G(spares) = sig->next;
		efree(sig);
	}

	return SUCCESS;
}

PHP_MINFO_FUNCTION(pcntl)
{
	php_info_print_table_start();
	php_info_print_table_row(2, "pcntl support", "enabled");
	php_info_print_table_end();
}

/* {{{ Forks the currently running process following the same behavior as the UNIX fork() system call*/
PHP_FUNCTION(pcntl_fork)
{
	pid_t id;

	ZEND_PARSE_PARAMETERS_NONE();

	/* Refuse to fork while non-main coroutines are running: their in-flight
	 * reactor state and worker threads cannot survive fork(). Throws on refusal. */
	if (UNEXPECTED(!ZEND_ASYNC_BEFORE_FORK())) {
		RETURN_THROWS();
	}

	id = fork();
	if (id == -1) {
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case EAGAIN:
				php_error_docref(NULL, E_WARNING, "Error %d: Reached the maximum limit of number of processes", errno);
				break;
			case ENOMEM:
				php_error_docref(NULL, E_WARNING, "Error %d: Insufficient memory", errno);
				break;
			// unlikely, especially nowadays.
			case ENOSYS:
				php_error_docref(NULL, E_WARNING, "Error %d: Unimplemented", errno);
				break;
			// QNX is the only platform returning it so far and is a different case from EAGAIN.
			// Retries can be handled with sleep eventually.
			case EBADF:
				php_error_docref(NULL, E_WARNING, "Error %d: File descriptor concurrency issue", errno);
				break;
			default:
				php_error_docref(NULL, E_WARNING, "Error %d", errno);

		}
	} else if (id == 0) {
		php_child_init();
		/* Give the child an independent reactor: its inherited libuv loop shares
		 * the parent's epoll, so leave it untouched and reinitialize in the child. */
		ZEND_ASYNC_AFTER_FORK_CHILD();
	}

	RETURN_LONG((zend_long) id);
}
/* }}} */

/* {{{ Set an alarm clock for delivery of a signal*/
PHP_FUNCTION(pcntl_alarm)
{
	zend_long seconds;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(seconds);
	ZEND_PARSE_PARAMETERS_END();

	if (seconds < 0 || seconds > UINT_MAX) {
		zend_argument_value_error(1, "must be between 0 and %u", UINT_MAX);
		RETURN_THROWS();
	}

	RETURN_LONG((zend_long) alarm(seconds));
}
/* }}} */

#define PHP_RUSAGE_PARA(from, to, field) \
	add_assoc_long(to, #field, from.field)
#ifndef _OSD_POSIX
	#define PHP_RUSAGE_SPECIAL(from, to) \
		PHP_RUSAGE_PARA(from, to, ru_oublock); \
		PHP_RUSAGE_PARA(from, to, ru_inblock); \
		PHP_RUSAGE_PARA(from, to, ru_msgsnd); \
		PHP_RUSAGE_PARA(from, to, ru_msgrcv); \
		PHP_RUSAGE_PARA(from, to, ru_maxrss); \
		PHP_RUSAGE_PARA(from, to, ru_ixrss); \
		PHP_RUSAGE_PARA(from, to, ru_idrss); \
		PHP_RUSAGE_PARA(from, to, ru_minflt); \
		PHP_RUSAGE_PARA(from, to, ru_majflt); \
		PHP_RUSAGE_PARA(from, to, ru_nsignals); \
		PHP_RUSAGE_PARA(from, to, ru_nvcsw); \
		PHP_RUSAGE_PARA(from, to, ru_nivcsw); \
		PHP_RUSAGE_PARA(from, to, ru_nswap);
#else /*_OSD_POSIX*/
	#define PHP_RUSAGE_SPECIAL(from, to)
#endif

#define PHP_RUSAGE_COMMON(from ,to) \
	PHP_RUSAGE_PARA(from, to, ru_utime.tv_usec); \
	PHP_RUSAGE_PARA(from, to, ru_utime.tv_sec); \
	PHP_RUSAGE_PARA(from, to, ru_stime.tv_usec); \
	PHP_RUSAGE_PARA(from, to, ru_stime.tv_sec);

#define PHP_RUSAGE_TO_ARRAY(from, to) \
	if (to) { \
		PHP_RUSAGE_SPECIAL(from, to) \
		PHP_RUSAGE_COMMON(from, to); \
	}

/* A parked wait is retried at this interval even when no event wakes it: the reactor does not learn
 * that a signal handler has run. Without a pidfd the retries begin at 1 ms and slow down to it. */
#define PCNTL_ASYNC_POLL_NS (50 * 1000000)
/* A turn of the reactor: it handles the pidfds that are ready before a timer fires. Where there are
 * none, it checks its children every 10 ms. */
#define PCNTL_ASYNC_TURN_NS 1000000
#define PCNTL_ASYNC_TURN_NO_PIDFD_NS (25 * 1000000)

/* Whether a blocking wait may suspend the current coroutine instead of the thread. A pcntl
 * signal handler may not: it runs with every signal masked, and fiber switches are blocked. */
static bool pcntl_can_suspend(void)
{
	if (!ZEND_ASYNC_IS_ACTIVE || ZEND_ASYNC_IS_SCHEDULER_CONTEXT || zend_fiber_switch_blocked()) {
		return false;
	}

	const zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	return coroutine != NULL && !ZEND_COROUTINE_IS_BAILOUT(coroutine)
		&& (!ZEND_COROUTINE_IS_FINISHED(coroutine) || ZEND_COROUTINE_IS_IN_HANDLER(coroutine));
}

/* A descriptor that becomes readable when the process exits, whatever happens to SIGCHLD. Returns
 * -1 where there is none: before Linux 5.3, on other systems, or when a container forbids it. */
static int pcntl_open_pidfd(pid_t pid)
{
#ifdef HAVE_LINUX_RAW_SYSCALL_PIDFD_OPEN
	return (int) syscall(SYS_pidfd_open, pid, 0);
#else
	return -1;
#endif
}

/* Suspends the coroutine for timeout_ns, or until pidfd, unless it is -1, reports the exit.
 * Returns false with an exception set when the coroutine was cancelled. */
static bool pcntl_park(int pidfd, zend_ulong timeout_ns)
{
	zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	ZEND_ASYNC_WAKER_NEW(coroutine);

	/* The waker owns both events, so a bailout releases them with the coroutine. */
	if (EXPECTED(EG(exception) == NULL)) {
		zend_async_timer_event_t *timer = ZEND_ASYNC_NEW_TIMER_EVENT_NS(0, timeout_ns, false);

		if (EXPECTED(timer != NULL)) {
			zend_async_resume_when(coroutine, &timer->base, true, zend_async_waker_callback_resolve, NULL);
		}
	}

	if (pidfd != -1 && EXPECTED(EG(exception) == NULL)) {
		zend_async_poll_event_t *exited = ZEND_ASYNC_NEW_POLL_EVENT(pidfd, 0, ASYNC_READABLE);

		if (EXPECTED(exited != NULL)) {
			zend_async_resume_when(coroutine, &exited->base, true, zend_async_waker_callback_resolve, NULL);
		}
	}

	if (EXPECTED(EG(exception) == NULL)) {
		ZEND_ASYNC_SUSPEND();
	}

	zend_async_waker_clean(coroutine);

	return EG(exception) == NULL;
}

/* What a probe found. A probe repeats the caller's wait with WNOHANG. */
typedef enum {
	PCNTL_PROBE_NOTHING,
	/* A child is there, but the reactor goes first, see pcntl_pick_child() */
	PCNTL_PROBE_SOON,
	/* The wait is over, with success or with an error in errno */
	PCNTL_PROBE_DONE,
} pcntl_probe_result;

typedef pcntl_probe_result (*pcntl_probe_t)(void *arg);

#if defined(HAVE_WAITID) && defined(HAVE_POSIX_IDTYPES) && defined(WNOWAIT)
#define PCNTL_CAN_PICK_CHILD 1

/* Looks for the child that a wait for any child of a group would take. exec() and proc_close() in
 * other coroutines have children too, and exec() never returns when its child is taken. So a child
 * is taken only if it is still there after the reactor had a turn to reap its own: the first
 * probe that sees it returns PCNTL_PROBE_SOON, the next one PCNTL_PROBE_DONE with it in *seen, or
 * with 0 there when the wait has failed. */
static pcntl_probe_result pcntl_pick_child(idtype_t idtype, id_t id, int options, pid_t *seen)
{
	const pid_t previous = *seen;
	siginfo_t siginfo;

	memset(&siginfo, 0, sizeof(siginfo));
	*seen = 0;

	if (waitid(idtype, id, &siginfo, options | WNOHANG | WNOWAIT) != 0) {
		return PCNTL_PROBE_DONE;
	}

	if (siginfo.si_pid == 0) {
		return PCNTL_PROBE_NOTHING;
	}

	*seen = siginfo.si_pid;
	return siginfo.si_pid == previous ? PCNTL_PROBE_DONE : PCNTL_PROBE_SOON;
}
#endif

/* Waits for a child in the current coroutine only. pid is the only process that can end the wait, or
 * 0. Returns false with an exception set when the coroutine was cancelled; the children are left as
 * they are. *interrupted is set, with EINTR in errno, when a handler installed without
 * restart_syscalls ran before the wait was over: it would have ended the system call too. */
static bool pcntl_wait_async(pcntl_probe_t probe, void *arg, pid_t pid, bool *interrupted)
{
	const uint32_t interrupts = PCNTL_G(interrupts);
	zend_ulong delay_ns = PCNTL_ASYNC_TURN_NS;
	int pidfd = -1;
	bool parked = true;

	*interrupted = false;

	while (true) {
		const pcntl_probe_result found = probe(arg);

		if (found == PCNTL_PROBE_DONE) {
			break;
		}

		if (found == PCNTL_PROBE_SOON) {
			const int self = pcntl_open_pidfd(getpid());

			if (self != -1) {
				close(self);
			}

			parked = pcntl_park(-1, self != -1 ? PCNTL_ASYNC_TURN_NS : PCNTL_ASYNC_TURN_NO_PIDFD_NS);
		} else if (PCNTL_G(interrupts) != interrupts) {
			*interrupted = true;
			break;
		} else {
			/* The child was there when the first probe looked, so the pid is still its own. */
			if (pid > 0) {
				pidfd = pcntl_open_pidfd(pid);
				pid = 0;
			}

			/* The process has exited but the wait does not report it: a debugger holds it, or the
			 * options ask for stops only. The descriptor would wake the coroutine without end. */
			if (pidfd != -1 && php_pollfd_for_ms(pidfd, POLLIN, 0) > 0) {
				close(pidfd);
				pidfd = -1;
			}

			parked = pcntl_park(pidfd, pidfd != -1 ? PCNTL_ASYNC_POLL_NS : delay_ns);
			delay_ns = MIN(delay_ns * 2, PCNTL_ASYNC_POLL_NS);
		}

		if (UNEXPECTED(!parked)) {
			break;
		}
	}

	if (pidfd != -1) {
		const int saved_errno = errno;

		close(pidfd);
		errno = saved_errno;
	}

	if (*interrupted) {
		errno = EINTR;
	}

	return parked;
}

typedef struct {
	pid_t pid;
	int status;
	int options;
#if defined(HAVE_WAIT4) || defined(HAVE_WAIT3)
	/* NULL: not requested */
	struct rusage *rusage;
#endif
	/* The child that the last probe saw, see pcntl_pick_child() */
	pid_t seen;
	pid_t result;
} pcntl_waitpid_args;

static pid_t pcntl_waitpid_call(pcntl_waitpid_args *args, pid_t pid, int options)
{
#if defined(HAVE_WAIT4)
	if (args->rusage != NULL) {
		return wait4(pid, &args->status, options, args->rusage);
	}
#elif defined(HAVE_WAIT3)
	if (args->rusage != NULL) {
		return wait3(&args->status, options, args->rusage);
	}
#endif
	return waitpid(pid, &args->status, options);
}

#ifdef PCNTL_CAN_PICK_CHILD
/* Whether the wait is for any child of a group and waitid() can look for it first. */
static bool pcntl_waitpid_picks(const pcntl_waitpid_args *args)
{
	int known = WUNTRACED;

#ifdef WCONTINUED
	known |= WCONTINUED;
#endif
#ifdef __WCLONE
	known |= __WCLONE | __WALL | __WNOTHREAD;
#endif
#if !defined(HAVE_WAIT4) && defined(HAVE_WAIT3)
	/* wait3() takes any child */
	if (args->rusage != NULL) {
		return false;
	}
#endif

	/* waitpid() reports an unknown option. The lowest pid has no positive counterpart. */
	return args->pid <= 0 && args->pid >= -INT_MAX && (args->options & ~known) == 0;
}
#endif

static pcntl_probe_result pcntl_waitpid_probe(void *arg)
{
	pcntl_waitpid_args *args = arg;
	pid_t pid = args->pid;

#ifdef PCNTL_CAN_PICK_CHILD
	if (pcntl_waitpid_picks(args)) {
		const idtype_t idtype = pid == -1 ? P_ALL : P_PGID;
		const id_t id = pid == -1 ? 0 : (id_t) (pid == 0 ? getpgrp() : -pid);
		int options = (args->options & ~WUNTRACED) | WEXITED;

		if (args->options & WUNTRACED) {
			options |= WSTOPPED;
		}

		const pcntl_probe_result found = pcntl_pick_child(idtype, id, options, &args->seen);

		if (found != PCNTL_PROBE_DONE) {
			return found;
		}

		if (args->seen != 0) {
			pid = args->seen;
		}
	}
#endif

	args->result = pcntl_waitpid_call(args, pid, args->options | WNOHANG);

	/* Another thread was faster to take the child that was picked. */
	if (pid != args->pid && args->result == -1 && errno == ECHILD) {
		args->result = 0;
	}

	return args->result != 0 ? PCNTL_PROBE_DONE : PCNTL_PROBE_NOTHING;
}

/* Returns false with an exception set when the waiting coroutine was cancelled. */
static bool pcntl_waitpid_run(pcntl_waitpid_args *args)
{
	if ((args->options & WNOHANG) || !pcntl_can_suspend()) {
		args->result = pcntl_waitpid_call(args, args->pid, args->options);
		return true;
	}

	bool interrupted;

	if (UNEXPECTED(!pcntl_wait_async(pcntl_waitpid_probe, args, args->pid, &interrupted))) {
		return false;
	}

	if (interrupted) {
		args->result = -1;
	}

	return true;
}

/* {{{ Waits on or returns the status of a forked child as defined by the waitpid() system call */
PHP_FUNCTION(pcntl_waitpid)
{
	zend_long pid, options = 0;
	zval *z_status = NULL, *z_rusage = NULL;
	pid_t child_id;
#ifdef HAVE_WAIT4
	struct rusage rusage;
#endif

	ZEND_PARSE_PARAMETERS_START(2, 4)
		Z_PARAM_LONG(pid)
		Z_PARAM_ZVAL(z_status)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG(options)
		Z_PARAM_ZVAL(z_rusage)
	ZEND_PARSE_PARAMETERS_END();

	pcntl_waitpid_args args = {
		.pid = (pid_t) pid,
		.status = zval_get_long(z_status),
		.options = (int) options,
	};

#ifdef HAVE_WAIT4
	if (z_rusage) {
		if (!zend_try_array_init(z_rusage)) {
			RETURN_THROWS();
		}

		memset(&rusage, 0, sizeof(struct rusage));
		args.rusage = &rusage;
	}
#endif

	if (UNEXPECTED(!pcntl_waitpid_run(&args))) {
		RETURN_THROWS();
	}

	child_id = args.result;

	if (child_id < 0) {
		PCNTL_G(last_error) = errno;
	}

#ifdef HAVE_WAIT4
	if (child_id > 0 && z_rusage) {
		/* Again: another coroutine may have changed the variable during the wait. */
		z_rusage = zend_try_array_init(z_rusage);
		if (z_rusage) {
			PHP_RUSAGE_TO_ARRAY(rusage, z_rusage);
		}
	}
#endif

	ZEND_TRY_ASSIGN_REF_LONG(z_status, args.status);

	RETURN_LONG((zend_long) child_id);
}
/* }}} */

#if defined (HAVE_WAITID) && defined (HAVE_POSIX_IDTYPES) && defined (HAVE_DECL_WEXITED) && HAVE_DECL_WEXITED == 1
typedef struct {
	idtype_t idtype;
	id_t id;
	int options;
	siginfo_t siginfo;
#if defined(HAVE_WAIT6) || defined(HAVE_LINUX_RAW_SYSCALL_WAITID)
	bool want_rusage;
	struct rusage rusage;
#endif
	/* The child that the last probe saw, see pcntl_pick_child() */
	pid_t seen;
	int result;
} pcntl_waitid_args;

static int pcntl_waitid_call(pcntl_waitid_args *args, idtype_t idtype, id_t id, int options)
{
	/* si_pid tells a probe whether there was anything to report */
	memset(&args->siginfo, 0, sizeof(siginfo_t));

#if defined(HAVE_WAIT6) || defined(HAVE_LINUX_RAW_SYSCALL_WAITID)
	if (args->want_rusage) {
# if defined(HAVE_WAIT6) /* FreeBSD */
		int status;
		struct __wrusage wrusage;
		memset(&wrusage, 0, sizeof(struct __wrusage));
		pid_t pid = wait6(idtype, id, &status, options, &wrusage, &args->siginfo);
		memcpy(&args->rusage, &wrusage.wru_self, sizeof(struct rusage));

		/* The kernel fills siginfo in for a child that still runs, too. */
		if (pid == 0) {
			memset(&args->siginfo, 0, sizeof(siginfo_t));
		}

		return pid > 0 ? 0 : pid;
# else /* Linux */
		return syscall(SYS_waitid, idtype, id, &args->siginfo, options, &args->rusage);
# endif
	}
#endif
	/* POSIX */
	return waitid(idtype, id, &args->siginfo, options);
}

/* Whether the ids name one process, which the caller then means whoever else waits for it. */
static bool pcntl_waitid_is_single(idtype_t idtype)
{
#ifdef HAVE_LINUX_IDTYPES
	if (idtype == P_PIDFD) {
		return true;
	}
#endif
	return idtype == P_PID;
}

static pcntl_probe_result pcntl_waitid_probe(void *arg)
{
	pcntl_waitid_args *args = arg;
	idtype_t idtype = args->idtype;
	id_t id = args->id;

#ifdef PCNTL_CAN_PICK_CHILD
	/* With WNOWAIT the child stays for its owner. */
	const bool picks = !pcntl_waitid_is_single(idtype) && !(args->options & WNOWAIT);

	if (picks) {
		const pcntl_probe_result found = pcntl_pick_child(idtype, id, args->options, &args->seen);

		if (found != PCNTL_PROBE_DONE) {
			return found;
		}

		if (args->seen != 0) {
			idtype = P_PID;
			id = (id_t) args->seen;
		}
	}
#endif

	args->result = pcntl_waitid_call(args, idtype, id, args->options | WNOHANG);

#ifdef PCNTL_CAN_PICK_CHILD
	/* Another thread was faster to take the child that was picked. */
	if (picks && args->seen != 0 && args->result == -1 && errno == ECHILD) {
		return PCNTL_PROBE_NOTHING;
	}
#endif

	return args->result != 0 || args->siginfo.si_pid != 0 ? PCNTL_PROBE_DONE : PCNTL_PROBE_NOTHING;
}

PHP_FUNCTION(pcntl_waitid)
{
	zend_long idtype = P_ALL;
	zend_long id = 0;
	bool id_is_null = 1;
	zval *user_siginfo = NULL;
	zend_long options = WEXITED;
	zval *z_rusage = NULL;

	ZEND_PARSE_PARAMETERS_START(0, 5)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG(idtype)
		Z_PARAM_LONG_OR_NULL(id, id_is_null)
		Z_PARAM_ZVAL(user_siginfo)
		Z_PARAM_LONG(options)
		Z_PARAM_ZVAL(z_rusage)
	ZEND_PARSE_PARAMETERS_END();

	pcntl_waitid_args args = {
		.idtype = (idtype_t) idtype,
		.id = (id_t) id,
		.options = (int) options,
	};

#if defined(HAVE_WAIT6) || defined(HAVE_LINUX_RAW_SYSCALL_WAITID)
	if (z_rusage) {
		if (!zend_try_array_init(z_rusage)) {
			RETURN_THROWS();
		}

		args.want_rusage = true;
	}
#endif

	errno = 0;

	if ((args.options & WNOHANG) || !pcntl_can_suspend()) {
		args.result = pcntl_waitid_call(&args, args.idtype, args.id, args.options);
	} else {
		bool interrupted;

		const pid_t pid = args.idtype == P_PID ? (pid_t) args.id : 0;

		if (UNEXPECTED(!pcntl_wait_async(pcntl_waitid_probe, &args, pid, &interrupted))) {
			RETURN_THROWS();
		}

		if (interrupted) {
			args.result = -1;
		}
	}

#if defined(HAVE_WAIT6) || defined(HAVE_LINUX_RAW_SYSCALL_WAITID)
	if (args.result == 0 && z_rusage) {
		/* Again: another coroutine may have changed the variable during the wait. */
		z_rusage = zend_try_array_init(z_rusage);
		if (z_rusage) {
			PHP_RUSAGE_TO_ARRAY(args.rusage, z_rusage);
		}
	}
#endif

	if (args.result == -1) {
		PCNTL_G(last_error) = errno;
		RETURN_FALSE;
	}

	pcntl_siginfo_to_zval(SIGCHLD, &args.siginfo, user_siginfo);

	RETURN_TRUE;
}
#endif

/* {{{ Waits on or returns the status of a forked child as defined by the waitpid() system call */
PHP_FUNCTION(pcntl_wait)
{
	zend_long options = 0;
	zval *z_status = NULL, *z_rusage = NULL;
	pid_t child_id;
#ifdef HAVE_WAIT3
	struct rusage rusage;
#endif

	ZEND_PARSE_PARAMETERS_START(1, 3)
		Z_PARAM_ZVAL(z_status)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG(options)
		Z_PARAM_ZVAL(z_rusage)
	ZEND_PARSE_PARAMETERS_END();

	/* wait() and wait3() are waitpid() and wait4() for any child */
	pcntl_waitpid_args args = {
		.pid = -1,
		.status = zval_get_long(z_status),
#ifdef HAVE_WAIT3
		.options = (int) options,
#endif
	};

#ifdef HAVE_WAIT3
	if (z_rusage) {
		if (!zend_try_array_init(z_rusage)) {
			RETURN_THROWS();
		}

		memset(&rusage, 0, sizeof(struct rusage));
		args.rusage = &rusage;
	}
#endif

	if (UNEXPECTED(!pcntl_waitpid_run(&args))) {
		RETURN_THROWS();
	}

	child_id = args.result;

	if (child_id < 0) {
		PCNTL_G(last_error) = errno;
	}

#ifdef HAVE_WAIT3
	if (child_id > 0 && z_rusage) {
		/* Again: another coroutine may have changed the variable during the wait. */
		z_rusage = zend_try_array_init(z_rusage);
		if (z_rusage) {
			PHP_RUSAGE_TO_ARRAY(rusage, z_rusage);
		}
	}
#endif

	ZEND_TRY_ASSIGN_REF_LONG(z_status, args.status);

	RETURN_LONG((zend_long) child_id);
}
/* }}} */

#undef PHP_RUSAGE_PARA
#undef PHP_RUSAGE_SPECIAL
#undef PHP_RUSAGE_COMMON
#undef PHP_RUSAGE_TO_ARRAY

/* {{{ Returns true if the child status code represents a successful exit */
PHP_FUNCTION(pcntl_wifexited)
{
	zend_long status_word;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(status_word)
	ZEND_PARSE_PARAMETERS_END();

#ifdef WIFEXITED
	int int_status_word = (int) status_word;
	if (WIFEXITED(int_status_word)) {
		RETURN_TRUE;
	}
#endif

	RETURN_FALSE;
}
/* }}} */

/* {{{ Returns true if the child status code represents a stopped process (WUNTRACED must have been used with waitpid) */
PHP_FUNCTION(pcntl_wifstopped)
{
	zend_long status_word;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(status_word)
	ZEND_PARSE_PARAMETERS_END();

#ifdef WIFSTOPPED
	int int_status_word = (int) status_word;
	if (WIFSTOPPED(int_status_word)) {
		RETURN_TRUE;
	}
#endif

	RETURN_FALSE;
}
/* }}} */

/* {{{ Returns true if the child status code represents a process that was terminated due to a signal */
PHP_FUNCTION(pcntl_wifsignaled)
{
	zend_long status_word;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(status_word)
	ZEND_PARSE_PARAMETERS_END();

#ifdef WIFSIGNALED
	int int_status_word = (int) status_word;
	if (WIFSIGNALED(int_status_word)) {
		RETURN_TRUE;
	}
#endif

	RETURN_FALSE;
}
/* }}} */

/* {{{ Returns true if the child status code represents a process that was resumed due to a SIGCONT signal */
PHP_FUNCTION(pcntl_wifcontinued)
{
	zend_long status_word;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(status_word)
	ZEND_PARSE_PARAMETERS_END();

#ifdef HAVE_WCONTINUED
	int int_status_word = (int) status_word;
	if (WIFCONTINUED(int_status_word)) {
		RETURN_TRUE;
	}
#endif
	RETURN_FALSE;
}
/* }}} */


/* {{{ Returns the status code of a child's exit */
PHP_FUNCTION(pcntl_wexitstatus)
{
	zend_long status_word;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(status_word)
	ZEND_PARSE_PARAMETERS_END();

#ifdef WEXITSTATUS
	int int_status_word = (int) status_word;
	RETURN_LONG(WEXITSTATUS(int_status_word));
#else
	RETURN_FALSE;
#endif
}
/* }}} */

/* {{{ Returns the number of the signal that terminated the process who's status code is passed  */
PHP_FUNCTION(pcntl_wtermsig)
{
	zend_long status_word;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(status_word)
	ZEND_PARSE_PARAMETERS_END();

#ifdef WTERMSIG
	int int_status_word = (int) status_word;
	RETURN_LONG(WTERMSIG(int_status_word));
#else
	RETURN_FALSE;
#endif
}
/* }}} */

/* {{{ Returns the number of the signal that caused the process to stop who's status code is passed */
PHP_FUNCTION(pcntl_wstopsig)
{
	zend_long status_word;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(status_word)
	ZEND_PARSE_PARAMETERS_END();

#ifdef WSTOPSIG
	int int_status_word = (int) status_word;
	RETURN_LONG(WSTOPSIG(int_status_word));
#else
	RETURN_FALSE;
#endif
}
/* }}} */

/* {{{ Executes specified program in current process space as defined by exec(2) */
PHP_FUNCTION(pcntl_exec)
{
	zval *args = NULL;
	HashTable *env_vars_ht = NULL;
	zval *element;
	char **argv = NULL, **envp = NULL;
	char *path;
	size_t path_len;

	ZEND_PARSE_PARAMETERS_START(1, 3)
		Z_PARAM_PATH(path, path_len)
		Z_PARAM_OPTIONAL
		Z_PARAM_ARRAY(args)
		Z_PARAM_ARRAY_HT(env_vars_ht)
	ZEND_PARSE_PARAMETERS_END();

	if (args != NULL) {
		if (!zend_array_is_list(Z_ARRVAL_P(args))) {
			zend_argument_value_error(2, "must be a list array");
			RETURN_THROWS();
		}

		/* Build argument list */
		SEPARATE_ARRAY(args);
		const HashTable *args_ht = Z_ARRVAL_P(args);
		uint32_t argc = zend_hash_num_elements(args_ht);

		/* We want a NULL terminated array of char* with the first entry being the path,
		 * followed by the arguments */
		argv = safe_emalloc((argc + 2), sizeof(char *), 0);
		argv[0] = path;
		char **current_arg = argv+1;
		ZEND_HASH_FOREACH_VAL(args_ht, element) {
			if (!try_convert_to_string(element)) {
				efree(argv);
				RETURN_THROWS();
			}
			if (zend_str_has_nul_byte(Z_STR_P(element))) {
				zend_argument_value_error(2, "individual argument must not contain null bytes");
				efree(argv);
				RETURN_THROWS();
			}

			*current_arg = Z_STRVAL_P(element);
			current_arg++;
		} ZEND_HASH_FOREACH_END();
		*current_arg = NULL;
	} else {
		argv = emalloc(2 * sizeof(char *));
		argv[0] = path;
		argv[1] = NULL;
	}

	if (env_vars_ht != NULL) {
		/* Build environment pair list */
		char **pair;
		zend_ulong key_num;
		zend_string *key;

		/* We want a NULL terminated array of char* */
		size_t envp_len = zend_hash_num_elements(env_vars_ht) + 1;
		pair = envp = safe_emalloc(envp_len, sizeof(char *), 0);
		memset(envp, 0, sizeof(char *) * envp_len);
		ZEND_HASH_FOREACH_KEY_VAL(env_vars_ht, key_num, key, element) {
			zend_string *element_str = zval_try_get_string(element);
			if (element_str == NULL) {
				goto cleanup_env_vars;
			}

			if (zend_str_has_nul_byte(element_str)) {
				zend_argument_value_error(3, "value for environment variable must not contain null bytes");
				zend_string_release_ex(element_str, false);
				goto cleanup_env_vars;
			}

			/* putenv() allows integer environment variables */
			if (!key) {
				key = zend_long_to_str((zend_long) key_num);
			} else {
				if (zend_str_has_nul_byte(key)) {
					zend_argument_value_error(3, "name for environment variable must not contain null bytes");
					zend_string_release_ex(element_str, false);
					goto cleanup_env_vars;
				}
				zend_string_addref(key);
			}

			*pair = zend_cstr_concat3(
				ZSTR_VAL(key), ZSTR_LEN(key),
				"=", 1,
				ZSTR_VAL(element_str), ZSTR_LEN(element_str));

			/* Cleanup */
			zend_string_release_ex(key, false);
			zend_string_release_ex(element_str, false);
			pair++;
		} ZEND_HASH_FOREACH_END();
		*(pair) = NULL;

		/* The new program keeps PHP's stdio: it must not inherit O_NONBLOCK. */
		php_stream_prepare_stdio_for_child();
		if (execve(path, argv, envp) == -1) {
			PCNTL_G(last_error) = errno;
			php_error_docref(NULL, E_WARNING, "Error has occurred: (errno %d) %s", errno, strerror(errno));
		}

cleanup_env_vars:
		/* Cleanup */
		for (pair = envp; *pair != NULL; pair++) efree(*pair);
		efree(envp);
	} else {
		php_stream_prepare_stdio_for_child();
		if (execv(path, argv) == -1) {
			PCNTL_G(last_error) = errno;
			php_error_docref(NULL, E_WARNING, "Error has occurred: (errno %d) %s", errno, strerror(errno));
		}
	}

	efree(argv);

	RETURN_FALSE;
}
/* }}} */

/* {{{ Assigns a system signal handler to a PHP function */
PHP_FUNCTION(pcntl_signal)
{
	zval *handle;
	zend_long signo;
	bool restart_syscalls = 1;
	bool restart_syscalls_is_null = 1;

	ZEND_PARSE_PARAMETERS_START(2, 3)
		Z_PARAM_LONG(signo)
		Z_PARAM_ZVAL(handle)
		Z_PARAM_OPTIONAL
		Z_PARAM_BOOL_OR_NULL(restart_syscalls, restart_syscalls_is_null)
	ZEND_PARSE_PARAMETERS_END();

	if (signo < 1) {
		zend_argument_value_error(1, "must be greater than or equal to 1");
		RETURN_THROWS();
	}

	if (signo >= PCNTL_G(num_signals)) {
		zend_argument_value_error(1, "must be less than %d", PCNTL_G(num_signals));
		RETURN_THROWS();
	}

	if (Z_TYPE_P(handle) == IS_LONG) {
		if (Z_LVAL_P(handle) != (zend_long) SIG_DFL && Z_LVAL_P(handle) != (zend_long) SIG_IGN) {
			zend_argument_value_error(2, "must be either SIG_DFL or SIG_IGN when an integer value is given");
			RETURN_THROWS();
		}
	} else if (!zend_is_callable_ex(handle, NULL, 0, NULL, NULL, NULL)) {
		PCNTL_G(last_error) = EINVAL;

		zend_argument_type_error(2, "must be of type callable|int, %s given", zend_zval_value_name(handle));
		RETURN_THROWS();
	}

	/* sigaction() always fails for these, and zend_sigaction() turns that into a fatal error */
	if (signo == SIGKILL || signo == SIGSTOP) {
		PCNTL_G(last_error) = EINVAL;
		php_error_docref(NULL, E_WARNING, "Error assigning signal");
		RETURN_FALSE;
	}

	if (!PCNTL_G(spares)) {
		/* since calling malloc() from within a signal handler is not portable,
		 * pre-allocate a few records for recording signals */
		for (unsigned int i = 0; i < PCNTL_G(num_signals); i++) {
			struct php_pcntl_pending_signal *psig;

			psig = emalloc(sizeof(*psig));
			psig->next = PCNTL_G(spares);
			PCNTL_G(spares) = psig;
		}
	}

	/* If restart_syscalls was not explicitly specified and the signal is SIGALRM, then default
	 * restart_syscalls to false. PHP used to enforce that restart_syscalls is false for SIGALRM,
	 * so we keep this differing default to reduce the degree of BC breakage. */
	if (restart_syscalls_is_null && signo == SIGALRM) {
		restart_syscalls = 0;
	}

	/* Special long value case for SIG_DFL and SIG_IGN */
	if (Z_TYPE_P(handle) == IS_LONG) {
		if (php_signal(signo, (Sigfunc *) Z_LVAL_P(handle), restart_syscalls) == (void *)SIG_ERR) {
			PCNTL_G(last_error) = errno;
			php_error_docref(NULL, E_WARNING, "Error assigning signal");
			RETURN_FALSE;
		}
		zend_hash_index_update(&PCNTL_G(php_signal_table), signo, handle);
		RETURN_TRUE;
	}

	/* Before the handler can run */
	if (restart_syscalls) {
		sigdelset(&PCNTL_G(interrupting), (int) signo);
	} else {
		sigaddset(&PCNTL_G(interrupting), (int) signo);
	}

	/* Register with the OS first so that on failure we don't record a handler that was never installed */
	if (php_signal4(signo, pcntl_signal_handler, (int) restart_syscalls, 1) == (void *)SIG_ERR) {
		PCNTL_G(last_error) = errno;
		php_error_docref(NULL, E_WARNING, "Error assigning signal");
		RETURN_FALSE;
	}

	/* Add the function name to our signal table */
	handle = zend_hash_index_update(&PCNTL_G(php_signal_table), signo, handle);
	Z_TRY_ADDREF_P(handle);
	RETURN_TRUE;
}
/* }}} */

/* {{{ Gets signal handler */
PHP_FUNCTION(pcntl_signal_get_handler)
{
	zval *prev_handle;
	zend_long signo;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(signo)
	ZEND_PARSE_PARAMETERS_END();

	if (signo < 1 || signo >= PCNTL_G(num_signals)) {
		zend_argument_value_error(1, "must be between 1 and %d", PCNTL_G(num_signals) - 1);
		RETURN_THROWS();
	}

	if ((prev_handle = zend_hash_index_find(&PCNTL_G(php_signal_table), signo)) != NULL) {
		RETURN_COPY(prev_handle);
	} else {
		RETURN_LONG((zend_long)SIG_DFL);
	}
}

/* {{{ Dispatch signals to signal handlers */
PHP_FUNCTION(pcntl_signal_dispatch)
{
	ZEND_PARSE_PARAMETERS_NONE();

	pcntl_signal_dispatch();
	RETURN_TRUE;
}
/* }}} */

/* Common helper function for these 3 wrapper functions */
#if defined(HAVE_SIGWAITINFO) || defined(HAVE_SIGTIMEDWAIT) || defined(HAVE_SIGPROCMASK)
static bool php_pcntl_set_user_signal_infos(
	/* const */ HashTable *const user_signals,
	sigset_t *const set,
	size_t arg_num,
	bool allow_empty_signal_array
) {
	if (!allow_empty_signal_array && zend_hash_num_elements(user_signals) == 0) {
		zend_argument_must_not_be_empty_error(arg_num);
		return false;
	}

	errno = 0;
	if (sigemptyset(set) != 0) {
		PCNTL_G(last_error) = errno;
		php_error_docref(NULL, E_WARNING, "%s", strerror(errno));
		return false;
	}

	zval *user_signal_no;
	ZEND_HASH_FOREACH_VAL(user_signals, user_signal_no) {
		bool failed;
		zend_long tmp = zval_try_get_long(user_signal_no, &failed);

		if (failed) {
			zend_argument_type_error(arg_num, "signals must be of type int, %s given", zend_zval_value_name(user_signal_no));
			return false;
		}
		/* Signals are positive integers */
		if (tmp < 1 || tmp >= PCNTL_G(num_signals)) {
			/* PCNTL_G(num_signals) stores +1 from the last valid signal */
			zend_argument_value_error(arg_num, "signals must be between 1 and %d", PCNTL_G(num_signals)-1);
			return false;
		}

		int signal_no = (int) tmp;
		errno = 0;
		if (sigaddset(set, signal_no) != 0) {
			PCNTL_G(last_error) = errno;
			php_error_docref(NULL, E_WARNING, "%s", strerror(errno));
			return false;
		}
	} ZEND_HASH_FOREACH_END();
	return true;
}
#endif

#ifdef HAVE_SIGPROCMASK
/* {{{ Examine and change blocked signals */
PHP_FUNCTION(pcntl_sigprocmask)
{
	zend_long how;
	HashTable *user_set;
	/* Optional by-ref out-param array of old signals */
	zval *user_old_set = NULL;

	ZEND_PARSE_PARAMETERS_START(2, 3)
		Z_PARAM_LONG(how)
		Z_PARAM_ARRAY_HT(user_set)
		Z_PARAM_OPTIONAL
		Z_PARAM_ZVAL(user_old_set)
	ZEND_PARSE_PARAMETERS_END();

	if (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) {
		zend_argument_value_error(1, "must be one of SIG_BLOCK, SIG_UNBLOCK, or SIG_SETMASK");
		RETURN_THROWS();
	}

	errno = 0;
	sigset_t old_set;
	if (sigemptyset(&old_set) != 0) {
		PCNTL_G(last_error) = errno;
		php_error_docref(NULL, E_WARNING, "%s", strerror(errno));
		RETURN_FALSE;
	}

	sigset_t set;
	bool status = php_pcntl_set_user_signal_infos(user_set, &set, 2, /* allow_empty_signal_array */ how == SIG_SETMASK);
	/* Some error occurred */
	if (!status) {
		RETURN_FALSE;
	}

	if (sigprocmask(how, &set, &old_set) != 0) {
		PCNTL_G(last_error) = errno;
		php_error_docref(NULL, E_WARNING, "%s", strerror(errno));
		RETURN_FALSE;
	}

	if (user_old_set != NULL) {
		user_old_set = zend_try_array_init(user_old_set);
		if (!user_old_set) {
			RETURN_THROWS();
		}

		zend_hash_real_init_packed(Z_ARRVAL_P(user_old_set));
		for (unsigned int signal_no = 1; signal_no < PCNTL_G(num_signals); ++signal_no) {
			if (sigismember(&old_set, signal_no) != 1) {
				continue;
			}
			add_next_index_long(user_old_set, signal_no);
		}
	}

	RETURN_TRUE;
}
/* }}} */
#endif

#ifdef HAVE_SIGWAITINFO

/* {{{ Synchronously wait for queued signals */
PHP_FUNCTION(pcntl_sigwaitinfo)
{
	HashTable *user_set;
	/* Optional by-ref array of ints */
	zval *user_siginfo = NULL;

	ZEND_PARSE_PARAMETERS_START(1, 2)
		Z_PARAM_ARRAY_HT(user_set)
		Z_PARAM_OPTIONAL
		Z_PARAM_ZVAL(user_siginfo)
	ZEND_PARSE_PARAMETERS_END();

	sigset_t set;
	bool status = php_pcntl_set_user_signal_infos(user_set, &set, 1, /* allow_empty_signal_array */ false);
	/* Some error occurred */
	if (!status) {
		RETURN_FALSE;
	}

	errno = 0;
	siginfo_t siginfo;
	int signal_no = sigwaitinfo(&set, &siginfo);
	/* sigwaitinfo() never sets errno to EAGAIN according to POSIX */
	if (signal_no == -1) {
		PCNTL_G(last_error) = errno;
		php_error_docref(NULL, E_WARNING, "%s", strerror(errno));
		RETURN_FALSE;
	}

	/* sigwaitinfo can return 0 on success on some platforms, e.g. NetBSD */
	if (!signal_no && siginfo.si_signo) {
		signal_no = siginfo.si_signo;
	}

	pcntl_siginfo_to_zval(signal_no, &siginfo, user_siginfo);

	RETURN_LONG(signal_no);
}
/* }}} */
#endif

#ifdef HAVE_SIGTIMEDWAIT
/* {{{ Wait for queued signals */
PHP_FUNCTION(pcntl_sigtimedwait)
{
	HashTable *user_set;
	/* Optional by-ref array of ints */
	zval *user_siginfo = NULL;
	zend_long tv_sec = 0;
	zend_long tv_nsec = 0;

	ZEND_PARSE_PARAMETERS_START(1, 4)
		Z_PARAM_ARRAY_HT(user_set)
		Z_PARAM_OPTIONAL
		Z_PARAM_ZVAL(user_siginfo)
		Z_PARAM_LONG(tv_sec)
		Z_PARAM_LONG(tv_nsec)
	ZEND_PARSE_PARAMETERS_END();

	sigset_t set;
	bool status = php_pcntl_set_user_signal_infos(user_set, &set, 1, /* allow_empty_signal_array */ false);
	/* Some error occurred */
	if (!status) {
		RETURN_FALSE;
	}
	if (tv_sec < 0) {
		zend_argument_value_error(3, "must be greater than or equal to 0");
		RETURN_THROWS();
	}
	/* Nanosecond between 0 and 1e9 */
	if (tv_nsec < 0 || tv_nsec >= 1000000000) {
		zend_argument_value_error(4, "must be between 0 and 1e9");
		RETURN_THROWS();
	}
	if (UNEXPECTED(tv_sec == 0 && tv_nsec == 0)) {
		zend_value_error("pcntl_sigtimedwait(): At least one of argument #3 ($seconds) or argument #4 ($nanoseconds) must be greater than 0");
		RETURN_THROWS();
	}

	errno = 0;
	siginfo_t siginfo;
	struct timespec timeout;
	timeout.tv_sec  = (time_t) tv_sec;
	timeout.tv_nsec = tv_nsec;
	int signal_no = sigtimedwait(&set, &siginfo, &timeout);
	if (signal_no == -1) {
		if (errno != EAGAIN) {
			PCNTL_G(last_error) = errno;
			php_error_docref(NULL, E_WARNING, "%s", strerror(errno));
		}
		RETURN_FALSE;
	}

	/* sigtimedwait can return 0 on success on some platforms, e.g. NetBSD */
	if (!signal_no && siginfo.si_signo) {
		signal_no = siginfo.si_signo;
	}

	pcntl_siginfo_to_zval(signal_no, &siginfo, user_siginfo);

	RETURN_LONG(signal_no);
}
/* }}} */
#endif

static void pcntl_siginfo_to_zval(int signo, siginfo_t *siginfo, zval *user_siginfo) /* {{{ */
{
	if (signo > 0 && user_siginfo) {
		user_siginfo = zend_try_array_init(user_siginfo);
		if (!user_siginfo) {
			return;
		}

		add_assoc_long_ex(user_siginfo, "signo", sizeof("signo")-1, siginfo->si_signo);
		add_assoc_long_ex(user_siginfo, "errno", sizeof("errno")-1, siginfo->si_errno);
		add_assoc_long_ex(user_siginfo, "code",  sizeof("code")-1,  siginfo->si_code);
		switch(signo) {
#ifdef SIGCHLD
			case SIGCHLD:
				add_assoc_long_ex(user_siginfo,   "status", sizeof("status")-1, siginfo->si_status);
# ifdef si_utime
				add_assoc_double_ex(user_siginfo, "utime",  sizeof("utime")-1,  siginfo->si_utime);
# endif
# ifdef si_stime
				add_assoc_double_ex(user_siginfo, "stime",  sizeof("stime")-1,  siginfo->si_stime);
# endif
				add_assoc_long_ex(user_siginfo,   "pid",    sizeof("pid")-1,    siginfo->si_pid);
				add_assoc_long_ex(user_siginfo,   "uid",    sizeof("uid")-1,    siginfo->si_uid);
				break;
			case SIGUSR1:
			case SIGUSR2:
				add_assoc_long_ex(user_siginfo,   "pid",    sizeof("pid")-1,    siginfo->si_pid);
				add_assoc_long_ex(user_siginfo,   "uid",    sizeof("uid")-1,    siginfo->si_uid);
				break;
#endif
			case SIGILL:
			case SIGFPE:
			case SIGSEGV:
			case SIGBUS:
				add_assoc_long_ex(user_siginfo, "addr", sizeof("addr")-1, (zend_long)siginfo->si_addr);
				break;
#if defined(SIGPOLL) && !defined(__CYGWIN__)
			case SIGPOLL:
				add_assoc_long_ex(user_siginfo, "band", sizeof("band")-1, siginfo->si_band);
# ifdef si_fd
				add_assoc_long_ex(user_siginfo, "fd",   sizeof("fd")-1,   siginfo->si_fd);
# endif
				break;
#endif

#ifdef SIGTRAP
			case SIGTRAP:
# if defined(si_syscall) && defined(__FreeBSD__)
				if (siginfo->si_code == TRAP_CAP) {
					add_assoc_long_ex(user_siginfo, "syscall", sizeof("syscall")-1, (zend_long)siginfo->si_syscall);
				} else {
					add_assoc_long_ex(user_siginfo, "trapno", sizeof("trapno")-1, (zend_long)siginfo->si_trapno);
				}

# endif
				break;

#endif
		}
#if defined(SIGRTMIN) && defined(SIGRTMAX)
		if (SIGRTMIN <= signo && signo <= SIGRTMAX) {
			add_assoc_long_ex(user_siginfo, "pid", sizeof("pid")-1, siginfo->si_pid);
			add_assoc_long_ex(user_siginfo, "uid", sizeof("uid")-1, siginfo->si_uid);
		}
#endif
	}
}
/* }}} */

#ifdef HAVE_GETPRIORITY
/* {{{ Get the priority of any process */
PHP_FUNCTION(pcntl_getpriority)
{
	zend_long who = PRIO_PROCESS;
	zend_long pid;
	bool pid_is_null = 1;
	int pri;

	ZEND_PARSE_PARAMETERS_START(0, 2)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG_OR_NULL(pid, pid_is_null)
		Z_PARAM_LONG(who)
	ZEND_PARSE_PARAMETERS_END();

	/* needs to be cleared, since any returned value is valid */
	errno = 0;

	pid = pid_is_null ? 0 : pid;
	pri = getpriority(who, pid);

	if (errno) {
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case ESRCH:
				php_error_docref(NULL, E_WARNING, "Error %d: No process was located using the given parameters", errno);
				break;
			case EINVAL:
#ifdef PRIO_DARWIN_BG
				if (who != PRIO_PGRP && who != PRIO_USER && who != PRIO_PROCESS && who != PRIO_DARWIN_THREAD) {
					zend_argument_value_error(2, "must be one of PRIO_PGRP, PRIO_USER, PRIO_PROCESS or PRIO_DARWIN_THREAD");
					RETURN_THROWS();
				} else if (who == PRIO_DARWIN_THREAD && pid != 0) {
					zend_argument_value_error(1, "must be 0 (zero) if PRIO_DARWIN_THREAD is provided as second parameter");
					RETURN_THROWS();
				} else {
					zend_argument_value_error(1, "is not a valid process, process group, or user ID");
					RETURN_THROWS();
				}
#else
				zend_argument_value_error(2, "must be one of PRIO_PGRP, PRIO_USER, or PRIO_PROCESS");
				RETURN_THROWS();
#endif

			default:
				php_error_docref(NULL, E_WARNING, "Unknown error %d has occurred", errno);
				break;
		}
		RETURN_FALSE;
	}

	RETURN_LONG(pri);
}
/* }}} */
#endif

#ifdef HAVE_SETPRIORITY
/* {{{ Change the priority of any process */
PHP_FUNCTION(pcntl_setpriority)
{
	zend_long who = PRIO_PROCESS;
	zend_long pid;
	bool pid_is_null = 1;
	zend_long pri;

	ZEND_PARSE_PARAMETERS_START(1, 3)
		Z_PARAM_LONG(pri)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG_OR_NULL(pid, pid_is_null)
		Z_PARAM_LONG(who)
	ZEND_PARSE_PARAMETERS_END();

	pid = pid_is_null ? 0 : pid;

	if (setpriority(who, pid, pri)) {
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case ESRCH:
				php_error_docref(NULL, E_WARNING, "Error %d: No process was located using the given parameters", errno);
				break;
			case EINVAL:
#ifdef PRIO_DARWIN_BG
				if (who != PRIO_PGRP && who != PRIO_USER && who != PRIO_PROCESS && who != PRIO_DARWIN_THREAD) {
					zend_argument_value_error(3, "must be one of PRIO_PGRP, PRIO_USER, PRIO_PROCESS or PRIO_DARWIN_THREAD");
					RETURN_THROWS();
				} else if (who == PRIO_DARWIN_THREAD && pid != 0) {
					zend_argument_value_error(2, "must be 0 (zero) if PRIO_DARWIN_THREAD is provided as second parameter");
					RETURN_THROWS();
				} else if (who == PRIO_DARWIN_THREAD && pid == 0 && (pri != 0 && pri != PRIO_DARWIN_BG)) {
					zend_argument_value_error(1, "must be either 0 (zero) or PRIO_DARWIN_BG, for mode PRIO_DARWIN_THREAD");
					RETURN_THROWS();
				} else {
					zend_argument_value_error(2, "is not a valid process, process group, or user ID");
					RETURN_THROWS();
				}
#else
				zend_argument_value_error(3, "must be one of PRIO_PGRP, PRIO_USER, or PRIO_PROCESS");
				RETURN_THROWS();
#endif
			case EPERM:
				php_error_docref(NULL, E_WARNING, "Error %d: A process was located, but neither its effective nor real user ID matched the effective user ID of the caller", errno);
				break;
			case EACCES:
				php_error_docref(NULL, E_WARNING, "Error %d: Only a super user may attempt to increase the process priority", errno);
				break;
			default:
				php_error_docref(NULL, E_WARNING, "Unknown error %d has occurred", errno);
				break;
		}
		RETURN_FALSE;
	}

	RETURN_TRUE;
}
/* }}} */
#endif

/* {{{ Retrieve the error number set by the last pcntl function which failed. */
PHP_FUNCTION(pcntl_get_last_error)
{
	ZEND_PARSE_PARAMETERS_NONE();

	RETURN_LONG(PCNTL_G(last_error));
}
/* }}} */

/* {{{ Retrieve the system error message associated with the given errno. */
PHP_FUNCTION(pcntl_strerror)
{
	zend_long error;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(error)
	ZEND_PARSE_PARAMETERS_END();

	RETURN_STRING(strerror(error));
}
/* }}} */

/* Our custom signal handler that calls the appropriate php_function */
static void pcntl_signal_handler(int signo, siginfo_t *siginfo, void *context)
{
	if (sigismember(&PCNTL_G(interrupting), signo) == 1) {
		PCNTL_G(interrupts)++;
	}

	struct php_pcntl_pending_signal *psig = PCNTL_G(spares);
	if (!psig) {
		/* oops, too many signals for us to track, so we'll forget about this one */
		return;
	}
	PCNTL_G(spares) = psig->next;

	psig->signo = signo;
	psig->next = NULL;

	psig->siginfo = *siginfo;

	/* the head check is important, as the tick handler cannot atomically clear both
	 * the head and tail */
	if (PCNTL_G(head) && PCNTL_G(tail)) {
		PCNTL_G(tail)->next = psig;
	} else {
		PCNTL_G(head) = psig;
	}
	PCNTL_G(tail) = psig;
	PCNTL_G(pending_signals) = true;
	if (PCNTL_G(async_signals)) {
		zend_atomic_bool_store_ex(&EG(vm_interrupt), true);
	}
}

void pcntl_signal_dispatch(void)
{
	zval params[2], *handle, retval;
	struct php_pcntl_pending_signal *queue, *next;
	zend_object *old_exception;
	const zend_op *old_opline_before_exception = NULL;
	const zend_op *old_opline = NULL;
	sigset_t mask;
	sigset_t old_mask;

	if(!PCNTL_G(pending_signals)) {
		return;
	}

	/* Mask all signals */
	sigfillset(&mask);
	sigprocmask(SIG_BLOCK, &mask, &old_mask);

	/* Bail if the queue is empty or if we are already playing the queue */
	if (!PCNTL_G(head) || PCNTL_G(processing_signal_queue)) {
		sigprocmask(SIG_SETMASK, &old_mask, NULL);
		return;
	}

	/* Prevent switching fibers when handling signals */
	zend_fiber_switch_block();

	/* Prevent reentrant handler calls */
	PCNTL_G(processing_signal_queue) = true;

	queue = PCNTL_G(head);
	PCNTL_G(head) = NULL; /* simple stores are atomic */
	PCNTL_G(tail) = NULL;

	/* Dispatching can happen with an exception pending, e.g. from the interrupt check that runs
	 * right after an internal function threw. call_user_function() does nothing in that state,
	 * so set the exception aside while the handlers run. The frame is left as found: depending
	 * on the caller, the exception may not be registered on it yet, or may already be on its
	 * way to a catch block, and the caller takes it from there once we return. */
	old_exception = EG(exception);
	if (old_exception) {
		if (EG(current_execute_data)) {
			old_opline = EG(current_execute_data)->opline;
		}
		old_opline_before_exception = EG(opline_before_exception);
		EG(exception) = NULL;
	}

	/* Allocate */
	while (queue) {
		bool handler_threw = false;

		if ((handle = zend_hash_index_find(&PCNTL_G(php_signal_table), queue->signo)) != NULL) {
			if (Z_TYPE_P(handle) != IS_LONG) {
				ZVAL_LONG(&params[0], queue->signo);
				array_init(&params[1]);
				pcntl_siginfo_to_zval(queue->signo, &queue->siginfo, &params[1]);

				/* Call php signal handler - Note that we do not report errors, and we ignore the return value */
				call_user_function(NULL, NULL, handle, &retval, 2, params);
				zval_ptr_dtor(&retval);
				zval_ptr_dtor(&params[1]);

				handler_threw = NULL != EG(exception);
			}
		}

		next = queue->next;
		queue->next = PCNTL_G(spares);
		PCNTL_G(spares) = queue;
		queue = next;

		/* No other handler can be called while the exception propagates */
		if (handler_threw) {
			break;
		}
	}

	if (old_exception) {
		if (EG(current_execute_data)) {
			EG(current_execute_data)->opline = old_opline;
		}
		EG(opline_before_exception) = old_opline_before_exception;
		if (EG(exception)) {
			zend_exception_set_previous(EG(exception), old_exception);
		} else {
			EG(exception) = old_exception;
		}
	}

	if (UNEXPECTED(queue)) {
		/* Put back what the throwing handler did not get to, instead of dropping it, and ask
		 * the engine to come back once the exception has been handled. Signals are still
		 * blocked here, so PCNTL_G(head) cannot have been repopulated in the meantime. */
		next = queue;

		while (next->next) {
			next = next->next;
		}

		PCNTL_G(head) = queue;
		PCNTL_G(tail) = next;

		if (PCNTL_G(async_signals)) {
			zend_atomic_bool_store_ex(&EG(vm_interrupt), true);
		}
	} else {
		PCNTL_G(pending_signals) = false;
	}

	/* Re-enable queue */
	PCNTL_G(processing_signal_queue) = false;

	/* Re-enable fiber switching */
	zend_fiber_switch_unblock();

	/* return signal mask to previous state */
	sigprocmask(SIG_SETMASK, &old_mask, NULL);
}

static void pcntl_signal_dispatch_tick_function(int dummy_int, void *dummy_pointer)
{
	return pcntl_signal_dispatch();
}

/* {{{ Enable/disable asynchronous signal handling and return the old setting. */
PHP_FUNCTION(pcntl_async_signals)
{
	bool on, on_is_null = 1;

	ZEND_PARSE_PARAMETERS_START(0, 1)
		Z_PARAM_OPTIONAL
		Z_PARAM_BOOL_OR_NULL(on, on_is_null)
	ZEND_PARSE_PARAMETERS_END();

	if (on_is_null) {
		RETURN_BOOL(PCNTL_G(async_signals));
	}

	RETVAL_BOOL(PCNTL_G(async_signals));
	PCNTL_G(async_signals) = on;
}
/* }}} */

#ifdef HAVE_UNSHARE
/* {{{ disassociate parts of the process execution context */
PHP_FUNCTION(pcntl_unshare)
{
	zend_long flags;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(flags)
	ZEND_PARSE_PARAMETERS_END();

	if (unshare(flags) == -1) {
		PCNTL_G(last_error) = errno;
		switch (errno) {
#ifdef EINVAL
			case EINVAL:
				zend_argument_value_error(1, "must be a combination of CLONE_* flags, or at least one flag is unsupported by the kernel");
				RETURN_THROWS();
#endif
#ifdef ENOMEM
			case ENOMEM:
				php_error_docref(NULL, E_WARNING, "Error %d: Insufficient memory for unshare", errno);
				break;
#endif
#ifdef EPERM
			case EPERM:
				php_error_docref(NULL, E_WARNING, "Error %d: No privilege to use these flags", errno);
				break;
#endif
#ifdef ENOSPC
			case ENOSPC:
				php_error_docref(NULL, E_WARNING, "Error %d: Reached the maximum nesting limit for one of the specified namespaces", errno);
				break;
#endif
#ifdef EUSERS
			case EUSERS:
				php_error_docref(NULL, E_WARNING, "Error %d: Reached the maximum nesting limit for the user namespace", errno);
				break;
#endif
			default:
				php_error_docref(NULL, E_WARNING, "Unknown error %d has occurred", errno);
				break;
		}
		RETURN_FALSE;
	}

	RETURN_TRUE;
}
/* }}} */
#endif

#ifdef HAVE_RFORK
/* {{{ proto bool pcntl_rfork(int flags [, int signal])
   More control over the process creation is given over fork/vfork. */
PHP_FUNCTION(pcntl_rfork)
{
	zend_long flags;
	zend_long csignal = 0;
	pid_t pid;

	ZEND_PARSE_PARAMETERS_START(1, 2)
		Z_PARAM_LONG(flags)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG(csignal)
	ZEND_PARSE_PARAMETERS_END();

	/* This is a flag to use with great caution in general, preferably not within PHP */
	if ((flags & RFMEM) != 0) {
		zend_argument_value_error(1, "must not include RFMEM value, not allowed within this context");
		RETURN_THROWS();
	}

	if ((flags & RFSIGSHARE) != 0) {
		zend_argument_value_error(1, "must not include RFSIGSHARE value, not allowed within this context");
		RETURN_THROWS();
	}

	if ((flags & (RFFDG | RFCFDG)) == (RFFDG | RFCFDG)) {
		zend_argument_value_error(1, "must not include both RFFDG and RFCFDG, because these flags are mutually exclusive");
		RETURN_THROWS();
	}

	/* A new pid is required */
	if (!(flags & (RFPROC))) {
		flags |= RFPROC;
	}

#ifdef RFTSIGZMB
	if ((flags & RFTSIGZMB) != 0) {
		flags |= RFTSIGFLAGS(csignal);
	}
#endif

	pid = rfork(flags);

	if (pid == -1) {
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case EAGAIN:
			php_error_docref(NULL, E_WARNING, "Maximum process creations limit reached\n");
		break;

		default:
			php_error_docref(NULL, E_WARNING, "Error %d", errno);
		}
	} else if (pid == 0) {
		php_child_init();
	}

	RETURN_LONG((zend_long) pid);
}
#endif
/* }}} */

#ifdef HAVE_FORKX
/* {{{ proto bool pcntl_forkx(int flags)
   More elaborated version of fork with the following settings.
   FORK_WAITPID: forbid the parent process to wait for multiple pid but one only
   FORK_NOSIGCHLD: SIGCHLD signal ignored when the child terminates */
PHP_FUNCTION(pcntl_forkx)
{
	zend_long flags;
	pid_t pid;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_LONG(flags)
	ZEND_PARSE_PARAMETERS_END();

	if (flags < FORK_NOSIGCHLD || flags > FORK_WAITPID) {
		zend_argument_value_error(1, "must be FORK_NOSIGCHLD or FORK_WAITPID");
		RETURN_THROWS();
	}

	pid = forkx(flags);

	if (pid == -1) {
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case EAGAIN:
			php_error_docref(NULL, E_WARNING, "Maximum process creations limit reached\n");
		break;
			case EPERM:
			php_error_docref(NULL, E_WARNING, "Calling process not having the proper privileges\n");
		break;
			case ENOMEM:
			php_error_docref(NULL, E_WARNING, "No swap space left\n");
		break;
		default:
			php_error_docref(NULL, E_WARNING, "Error %d", errno);
		}
	} else if (pid == 0) {
		php_child_init();
	}

	RETURN_LONG((zend_long) pid);
}
#endif
/* }}} */

#ifdef HAVE_LINUX_RAW_SYSCALL_PIDFD_OPEN
// The `pidfd_open` syscall is available since 5.3
// and `setns` since 3.0.
PHP_FUNCTION(pcntl_setns)
{
	zend_long pid, nstype = CLONE_NEWNET;
	bool pid_is_null = 1;
	int fd, ret;

	ZEND_PARSE_PARAMETERS_START(0, 2)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG_OR_NULL(pid, pid_is_null)
		Z_PARAM_LONG(nstype)
	ZEND_PARSE_PARAMETERS_END();

	pid = pid_is_null ? getpid() : pid;
	fd = syscall(SYS_pidfd_open, pid, 0);
	if (fd == -1) {
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case EINVAL:
			case ESRCH:
				zend_argument_value_error(1, "is not a valid process (" ZEND_LONG_FMT ")", pid);
				RETURN_THROWS();

			case ENFILE:
				php_error_docref(NULL, E_WARNING, "Error %d: File descriptors per-process limit reached", errno);
				break;

			case ENODEV:
				php_error_docref(NULL, E_WARNING, "Error %d: Anonymous inode fs unsupported", errno);
				break;

			case ENOMEM:
				php_error_docref(NULL, E_WARNING, "Error %d: Insufficient memory for pidfd_open", errno);
				break;

			default:
			        php_error_docref(NULL, E_WARNING, "Error %d", errno);
		}
		RETURN_FALSE;
	}
	ret = setns(fd, (int)nstype);
	int setns_errno = errno;
	close(fd);

	if (ret == -1) {
		PCNTL_G(last_error) = setns_errno;
		switch (setns_errno) {
			case ESRCH:
				zend_argument_value_error(1, "process no longer available (" ZEND_LONG_FMT ")", pid);
				RETURN_THROWS();

			case EINVAL:
				zend_argument_value_error(2, "is an invalid nstype (%d)", nstype);
				RETURN_THROWS();

			case EPERM:
				php_error_docref(NULL, E_WARNING, "Error %d: No required capability for this process", setns_errno);
				break;

			default:
			        php_error_docref(NULL, E_WARNING, "Error %d", setns_errno);
		}
		RETURN_FALSE;
	} else {
		RETURN_TRUE;
	}
}
#endif

#ifdef HAVE_SCHED_SETAFFINITY
PHP_FUNCTION(pcntl_getcpuaffinity)
{
	zend_long pid;
	bool pid_is_null = 1;
	cpu_set_t mask;

	ZEND_PARSE_PARAMETERS_START(0, 1)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG_OR_NULL(pid, pid_is_null)
	ZEND_PARSE_PARAMETERS_END();

	// 0 == getpid in this context, we're just saving a syscall
	pid = pid_is_null ? 0 : pid;

	PCNTL_CPU_ZERO(mask);

	if (sched_getaffinity(pid, PCNTL_CPUSET_SIZE(mask), PCNTL_CPUSET(mask)) != 0) {
		PCNTL_CPU_DESTROY(mask);
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case ESRCH:
				zend_argument_value_error(1, "invalid process (" ZEND_LONG_FMT ")", pid);
				RETURN_THROWS();
			case EPERM:
				php_error_docref(NULL, E_WARNING, "Calling process not having the proper privileges");
				break;
			case EINVAL:
				zend_value_error("invalid cpu affinity mask size");
				RETURN_THROWS();
			default:
				php_error_docref(NULL, E_WARNING, "Error %d", errno);
		}

		RETURN_FALSE;
	}

	zend_ulong maxcpus = (zend_ulong)sysconf(_SC_NPROCESSORS_CONF);
	array_init(return_value);
	zend_hash_real_init_packed(Z_ARRVAL_P(return_value));

	for (zend_ulong i = 0; i < maxcpus; i ++) {
		if (PCNTL_CPU_ISSET(i, mask)) {
			add_next_index_long(return_value, i);
		}
	}
	PCNTL_CPU_DESTROY(mask);
}

PHP_FUNCTION(pcntl_setcpuaffinity)
{
	zend_long pid;
	bool pid_is_null = 1;
	cpu_set_t mask;
	zval *hmask = NULL, *ncpu;

	ZEND_PARSE_PARAMETERS_START(0, 2)
		Z_PARAM_OPTIONAL
		Z_PARAM_LONG_OR_NULL(pid, pid_is_null)
		Z_PARAM_ARRAY(hmask)
	ZEND_PARSE_PARAMETERS_END();

	// TODO Why are the arguments optional?
	if (!hmask || zend_hash_num_elements(Z_ARRVAL_P(hmask)) == 0) {
		zend_argument_must_not_be_empty_error(2);
		RETURN_THROWS();
	}

	// 0 == getpid in this context, we're just saving a syscall
	pid = pid_is_null ? 0 : pid;
	zend_long maxcpus = sysconf(_SC_NPROCESSORS_CONF);
	PCNTL_CPU_ZERO(mask);

	ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(hmask), ncpu) {
		ZVAL_DEREF(ncpu);
		zend_long cpu;
		if (Z_TYPE_P(ncpu) != IS_LONG) {
			if (Z_TYPE_P(ncpu) == IS_STRING) {
				zend_ulong tmp;
				if (!ZEND_HANDLE_NUMERIC(Z_STR_P(ncpu), tmp)) {
					zend_argument_value_error(2, "cpu id invalid value (%pS)", Z_STR_P(ncpu));
					PCNTL_CPU_DESTROY(mask);
					RETURN_THROWS();
				}

				cpu = (zend_long)tmp;
			} else {
				zend_argument_type_error(2, "value must be of type int|string, %s given", zend_zval_value_name(ncpu));
				PCNTL_CPU_DESTROY(mask);
				RETURN_THROWS();
			}
		} else {
			cpu = Z_LVAL_P(ncpu);
		}

		if (cpu < 0 || cpu >= maxcpus) {
			zend_argument_value_error(2, "cpu id must be between 0 and " ZEND_LONG_FMT " (" ZEND_LONG_FMT ")", maxcpus - 1, cpu);
			PCNTL_CPU_DESTROY(mask);
			RETURN_THROWS();
		}

		if (!PCNTL_CPU_ISSET(cpu, mask)) {
			PCNTL_CPU_SET(cpu, mask);
		}
	} ZEND_HASH_FOREACH_END();

	if (sched_setaffinity(pid, PCNTL_CPUSET_SIZE(mask), PCNTL_CPUSET(mask)) != 0) {
		PCNTL_CPU_DESTROY(mask);
		PCNTL_G(last_error) = errno;
		switch (errno) {
			case ESRCH:
				zend_argument_value_error(1, "invalid process (" ZEND_LONG_FMT ")", pid);
				RETURN_THROWS();
			case EPERM:
				php_error_docref(NULL, E_WARNING, "Calling process not having the proper privileges");
				break;
			case EINVAL:
				zend_argument_value_error(2, "invalid cpu affinity mask size or unmapped cpu id(s)");
				RETURN_THROWS();
			default:
				php_error_docref(NULL, E_WARNING, "Error %d", errno);
		}
		RETURN_FALSE;
	} else {
		PCNTL_CPU_DESTROY(mask);
		RETURN_TRUE;
	}
}
#endif

#if defined(HAVE_SCHED_GETCPU)
PHP_FUNCTION(pcntl_getcpu)
{
	ZEND_PARSE_PARAMETERS_NONE();

	RETURN_LONG(sched_getcpu());
}
#endif

#if defined(HAVE_PTHREAD_SET_QOS_CLASS_SELF_NP)
static qos_class_t qos_enum_to_pthread(zend_enum_Pcntl_QosClass entry)
{
	switch (entry) {
	case ZEND_ENUM_Pcntl_QosClass_UserInteractive:
		return QOS_CLASS_USER_INTERACTIVE;
	case ZEND_ENUM_Pcntl_QosClass_UserInitiated:
		return QOS_CLASS_USER_INITIATED;
	case ZEND_ENUM_Pcntl_QosClass_Utility:
		return QOS_CLASS_UTILITY;
	case ZEND_ENUM_Pcntl_QosClass_Background:
		return QOS_CLASS_BACKGROUND;
	case ZEND_ENUM_Pcntl_QosClass_Default:
		return QOS_CLASS_DEFAULT;
	}

	ZEND_UNREACHABLE();
}

static zend_object *qos_lval_to_zval(qos_class_t qos_class)
{
	int entry_id;
	switch (qos_class)
	{
	case QOS_CLASS_USER_INTERACTIVE:
		entry_id = ZEND_ENUM_Pcntl_QosClass_UserInteractive;
		break;
	case QOS_CLASS_USER_INITIATED:
		entry_id = ZEND_ENUM_Pcntl_QosClass_UserInitiated;
		break;
	case QOS_CLASS_UTILITY:
		entry_id = ZEND_ENUM_Pcntl_QosClass_Utility;
		break;
	case QOS_CLASS_BACKGROUND:
		entry_id = ZEND_ENUM_Pcntl_QosClass_Background;
		break;
	case QOS_CLASS_DEFAULT:
	default:
		entry_id = ZEND_ENUM_Pcntl_QosClass_Default;
		break;
	}

	return zend_enum_get_case_by_id(QosClass_ce, entry_id);
}

PHP_FUNCTION(pcntl_getqos_class)
{
	qos_class_t qos_class;

	ZEND_PARSE_PARAMETERS_NONE();

	if (UNEXPECTED(pthread_get_qos_class_np(pthread_self(), &qos_class, NULL) != 0))
	{
		// unlikely unless an external tool set the QOS class with a wrong value
		PCNTL_G(last_error) = errno;
		zend_throw_error(NULL, "invalid QOS class %u", qos_class);
		RETURN_THROWS();
	}

	RETURN_OBJ_COPY(qos_lval_to_zval(qos_class));
}

PHP_FUNCTION(pcntl_setqos_class)
{
	zend_enum_Pcntl_QosClass qos = ZEND_ENUM_Pcntl_QosClass_Default;

	ZEND_PARSE_PARAMETERS_START(0, 1)
		Z_PARAM_OPTIONAL
		Z_PARAM_ENUM(qos, QosClass_ce)
	ZEND_PARSE_PARAMETERS_END();

	qos_class_t qos_class = qos_enum_to_pthread(qos);

	if (UNEXPECTED(pthread_set_qos_class_self_np((qos_class_t)qos_class, 0) != 0))
	{
		// unlikely, unless it is a new os issue, as we draw from the specified enum values
		PCNTL_G(last_error) = errno;
		zend_throw_error(NULL, "pcntl_setqos_class failed");
		RETURN_THROWS();
	}
}
#endif

static void pcntl_interrupt_function(zend_execute_data *execute_data)
{
	pcntl_signal_dispatch();
	if (orig_interrupt_function) {
		orig_interrupt_function(execute_data);
	}
}
