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
   | Authors: Aaron Piotrowski <aaron@trowski.com>                        |
   |          Martin Schröder <m.schroeder2007@gmail.com>                 |
   +----------------------------------------------------------------------+
*/

#include "zend.h"
#include "zend_API.h"
#include "zend_gc.h"
#include "zend_ini.h"
#include "zend_variables.h"
#include "zend_vm.h"
#include "zend_exceptions.h"
#include "zend_builtin_functions.h"
#include "zend_observer.h"
#include "zend_mmap.h"
#include "zend_compile.h"
#include "zend_closures.h"
#include "zend_generators.h"

#include "zend_fibers.h"

#include "zend_async_API.h"
#include "zend_call_marks.h"
#include "zend_fibers_arginfo.h"

#ifdef HAVE_VALGRIND
# include <valgrind/valgrind.h>
#endif

#ifdef ZEND_FIBER_UCONTEXT
# include <ucontext.h>
#endif

#ifndef ZEND_WIN32
# include <unistd.h>
# include <sys/mman.h>
# include <limits.h>

# if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#  define MAP_ANONYMOUS MAP_ANON
# endif

/* FreeBSD require a first (i.e. addr) argument of mmap(2) is not NULL
 * if MAP_STACK is passed.
 * http://www.FreeBSD.org/cgi/query-pr.cgi?pr=158755 */
# if !defined(MAP_STACK) || defined(__FreeBSD__) || defined(__FreeBSD_kernel__)
#  undef MAP_STACK
#  define MAP_STACK 0
# endif

# ifndef MAP_FAILED
#  define MAP_FAILED ((void * ) -1)
# endif
#endif

#ifdef __SANITIZE_ADDRESS__
# include <sanitizer/asan_interface.h>
# include <sanitizer/common_interface_defs.h>
#endif

# if defined __CET__
#  include <cet.h>
#  define SHSTK_ENABLED (__CET__ & 0x2)
#  define BOOST_CONTEXT_SHADOW_STACK (SHSTK_ENABLED && SHADOW_STACK_SYSCALL)
#  define __NR_map_shadow_stack 451
# ifndef SHADOW_STACK_SET_TOKEN
#  define SHADOW_STACK_SET_TOKEN 0x1
#endif
#endif

/* Encapsulates the fiber C stack with extension for debugging tools. */
struct _zend_fiber_stack {
	void *pointer;
	size_t size;

#ifdef HAVE_VALGRIND
	unsigned int valgrind_stack_id;
#endif

#ifdef __SANITIZE_ADDRESS__
	const void *asan_pointer;
	size_t asan_size;
#endif

#ifdef ZEND_FIBER_UCONTEXT
	/* Embedded ucontext to avoid unnecessary memory allocations. */
	ucontext_t ucontext;
#elif BOOST_CONTEXT_SHADOW_STACK
	/* Shadow stack: base, size */
	void *ss_base;
	size_t ss_size;
#endif
};

/* Zend VM state that needs to be captured / restored during fiber context switch. */
typedef struct _zend_fiber_vm_state {
	zend_vm_stack vm_stack;
	zval *vm_stack_top;
	zval *vm_stack_end;
	size_t vm_stack_page_size;
	zend_execute_data *current_execute_data;
	int error_reporting;
	/* An EH_THROW window (zend_replace_error_handling) belongs to the code that
	 * opened it: left global, a fiber suspended inside one turns every warning
	 * raised elsewhere into an exception of that window's class. */
	zend_error_handling_t error_handling;
	zend_class_entry *exception_class;
	uint32_t jit_trace_num;
	JMP_BUF *bailout;
	zend_execute_data *unwinding_frame;
	zend_fiber *active_fiber;
	zend_call_mark *call_marks;
#ifdef ZEND_CHECK_STACK_LIMIT
	void *stack_base;
	void *stack_limit;
#endif
} zend_fiber_vm_state;

static zend_always_inline void zend_fiber_capture_vm_state(zend_fiber_vm_state *state)
{
	state->vm_stack = EG(vm_stack);
	state->vm_stack_top = EG(vm_stack_top);
	state->vm_stack_end = EG(vm_stack_end);
	state->vm_stack_page_size = EG(vm_stack_page_size);
	state->current_execute_data = EG(current_execute_data);
	state->error_reporting = EG(error_reporting);
	state->error_handling = EG(error_handling);
	state->exception_class = EG(exception_class);
	state->jit_trace_num = EG(jit_trace_num);
	state->bailout = EG(bailout);
	state->unwinding_frame = ZEND_ASYNC_G(unwinding_frame);
	state->active_fiber = EG(active_fiber);
	state->call_marks = EG(call_marks);
#ifdef ZEND_CHECK_STACK_LIMIT
	state->stack_base = EG(stack_base);
	state->stack_limit = EG(stack_limit);
#endif
}

static zend_always_inline void zend_fiber_restore_vm_state(zend_fiber_vm_state *state)
{
	EG(vm_stack) = state->vm_stack;
	EG(vm_stack_top) = state->vm_stack_top;
	EG(vm_stack_end) = state->vm_stack_end;
	EG(vm_stack_page_size) = state->vm_stack_page_size;
	EG(current_execute_data) = state->current_execute_data;
	EG(error_reporting) = state->error_reporting;
	EG(error_handling) = state->error_handling;
	EG(exception_class) = state->exception_class;
	EG(jit_trace_num) = state->jit_trace_num;
	EG(bailout) = state->bailout;
	ZEND_ASYNC_G(unwinding_frame) = state->unwinding_frame;
	EG(active_fiber) = state->active_fiber;
	EG(call_marks) = state->call_marks;
#ifdef ZEND_CHECK_STACK_LIMIT
	EG(stack_base) = state->stack_base;
	EG(stack_limit) = state->stack_limit;
#endif
}

#ifdef ZEND_FIBER_UCONTEXT
ZEND_TLS zend_fiber_transfer *transfer_data;
#else
/* boost_context_data is our customized definition of struct transfer_t as
 * provided by boost.context in fcontext.hpp:
 *
 * typedef void* fcontext_t;
 *
 * struct transfer_t {
 *     fcontext_t fctx;
 *     void *data;
 * }; */

typedef struct {
	void *handle;
	zend_fiber_transfer *transfer;
} boost_context_data;

/* These functions are defined in assembler files provided by boost.context (located in "Zend/asm"). */
extern void *make_fcontext(void *sp, size_t size, void (*fn)(boost_context_data));
extern ZEND_INDIRECT_RETURN boost_context_data jump_fcontext(void *to, zend_fiber_transfer *transfer);
#endif

ZEND_API zend_class_entry *zend_ce_fiber;
static zend_class_entry *zend_ce_fiber_error;

static zend_object_handlers zend_fiber_handlers;

static zend_function zend_fiber_function = { ZEND_INTERNAL_FUNCTION };

ZEND_TLS uint32_t zend_fiber_switch_blocking = 0;

#define ZEND_FIBER_DEFAULT_PAGE_SIZE 4096

static size_t zend_fiber_get_page_size(void)
{
	static size_t page_size = 0;

	if (!page_size) {
		page_size = zend_get_page_size();
		if (!page_size || (page_size & (page_size - 1))) {
			/* anyway, we have to return a valid result */
			page_size = ZEND_FIBER_DEFAULT_PAGE_SIZE;
		}
	}

	return page_size;
}

static zend_fiber_stack *zend_fiber_stack_allocate(size_t size)
{
	void *pointer;
	const size_t page_size = zend_fiber_get_page_size();
	const size_t minimum_stack_size = page_size + ZEND_FIBER_GUARD_PAGES * page_size
#ifdef __SANITIZE_ADDRESS__
	// necessary correction due to ASAN redzones
	* 6
#endif
	;

	if (size < minimum_stack_size) {
		zend_throw_exception_ex(NULL, 0, "Fiber stack size is too small, it needs to be at least %zu bytes", minimum_stack_size);
		return NULL;
	}

	const size_t stack_size = (size + page_size - 1) / page_size * page_size;
	const size_t alloc_size = stack_size + ZEND_FIBER_GUARD_PAGES * page_size;

#ifdef ZEND_WIN32
	pointer = VirtualAlloc(0, alloc_size, MEM_COMMIT, PAGE_READWRITE);

	if (!pointer) {
		DWORD err = GetLastError();
		char *errmsg = php_win32_error_to_msg(err);
		zend_throw_exception_ex(NULL, 0, "Fiber stack allocate failed: VirtualAlloc failed: [0x%08lx] %s", err, errmsg[0] ? errmsg : "Unknown");
		php_win32_error_msg_free(errmsg);
		return NULL;
	}

# if ZEND_FIBER_GUARD_PAGES
	DWORD protect;

	if (!VirtualProtect(pointer, ZEND_FIBER_GUARD_PAGES * page_size, PAGE_READWRITE | PAGE_GUARD, &protect)) {
		DWORD err = GetLastError();
		char *errmsg = php_win32_error_to_msg(err);
		zend_throw_exception_ex(NULL, 0, "Fiber stack protect failed: VirtualProtect failed: [0x%08lx] %s", err, errmsg[0] ? errmsg : "Unknown");
		php_win32_error_msg_free(errmsg);
		VirtualFree(pointer, 0, MEM_RELEASE);
		return NULL;
	}
# endif
#else
	pointer = mmap(NULL, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);

	if (pointer == MAP_FAILED) {
		zend_throw_exception_ex(NULL, 0, "Fiber stack allocate failed: mmap failed: %s (%d)", strerror(errno), errno);
		return NULL;
	}

#if defined(MADV_NOHUGEPAGE)
	/* Multiple reasons to fail, ignore all errors only needed
	 * for linux < 6.8 */
	(void) madvise(pointer, alloc_size, MADV_NOHUGEPAGE);
#endif

	zend_mmap_set_name(pointer, alloc_size, "zend_fiber_stack");

# if ZEND_FIBER_GUARD_PAGES
	if (mprotect(pointer, ZEND_FIBER_GUARD_PAGES * page_size, PROT_NONE) < 0) {
		zend_throw_exception_ex(NULL, 0, "Fiber stack protect failed: mprotect failed: %s (%d)", strerror(errno), errno);
		munmap(pointer, alloc_size);
		return NULL;
	}
# endif
#endif

	zend_fiber_stack *stack = emalloc(sizeof(zend_fiber_stack));

	stack->pointer = (void *) ((uintptr_t) pointer + ZEND_FIBER_GUARD_PAGES * page_size);
	stack->size = stack_size;

#if !defined(ZEND_FIBER_UCONTEXT) && BOOST_CONTEXT_SHADOW_STACK
	/* shadow stack saves ret address only, need less space */
	stack->ss_size= stack_size >> 5;

	/* align shadow stack to 8 bytes. */
	stack->ss_size = (stack->ss_size + 7) & ~7;

	/* issue syscall to create shadow stack for the new fcontext */
	/* SHADOW_STACK_SET_TOKEN option will put "restore token" on the new shadow stack */
	stack->ss_base = (void *)syscall(__NR_map_shadow_stack, 0, stack->ss_size, SHADOW_STACK_SET_TOKEN);

	if (stack->ss_base == MAP_FAILED) {
		zend_throw_exception_ex(NULL, 0, "Fiber shadow stack allocate failed: mmap failed: %s (%d)", strerror(errno), errno);
		return NULL;
	}
#endif

#ifdef VALGRIND_STACK_REGISTER
	uintptr_t base = (uintptr_t) stack->pointer;
	stack->valgrind_stack_id = VALGRIND_STACK_REGISTER(base, base + stack->size);
#endif

#ifdef __SANITIZE_ADDRESS__
	stack->asan_pointer = stack->pointer;
	stack->asan_size = stack->size;
#endif

	return stack;
}

static void zend_fiber_stack_free(zend_fiber_stack *stack)
{
#ifdef VALGRIND_STACK_DEREGISTER
	VALGRIND_STACK_DEREGISTER(stack->valgrind_stack_id);
#endif

	const size_t page_size = zend_fiber_get_page_size();

	void *pointer = (void *) ((uintptr_t) stack->pointer - ZEND_FIBER_GUARD_PAGES * page_size);

#ifdef __SANITIZE_ADDRESS__
	/* If another mmap happens after unmapping, it may trigger the stale stack red zones
	 * so we have to unpoison it before unmapping. */
	ASAN_UNPOISON_MEMORY_REGION(pointer, stack->size + ZEND_FIBER_GUARD_PAGES * page_size);
#endif

#ifdef ZEND_WIN32
	VirtualFree(pointer, 0, MEM_RELEASE);
#else
	munmap(pointer, stack->size + ZEND_FIBER_GUARD_PAGES * page_size);
#endif

#if !defined(ZEND_FIBER_UCONTEXT) && BOOST_CONTEXT_SHADOW_STACK
	munmap(stack->ss_base, stack->ss_size);
#endif

	efree(stack);
}

#ifdef ZEND_CHECK_STACK_LIMIT
ZEND_API void* zend_fiber_stack_limit(zend_fiber_stack *stack)
{
	zend_ulong reserve = EG(reserved_stack_size);

#ifdef __APPLE__
	/* On Apple Clang, the stack probing function ___chkstk_darwin incorrectly
	 * probes a location that is twice the entered function's stack usage away
	 * from the stack pointer, when using an alternative stack.
	 * https://openradar.appspot.com/radar?id=5497722702397440
	 */
	reserve = reserve * 2;
#endif

	/* stack->pointer is the end of the stack */
	return (int8_t*)stack->pointer + reserve;
}

ZEND_API void* zend_fiber_stack_base(zend_fiber_stack *stack)
{
	return (void*)((uintptr_t)stack->pointer + stack->size);
}
#endif

#ifdef ZEND_FIBER_UCONTEXT
static ZEND_NORETURN void zend_fiber_trampoline(void)
#else
static ZEND_NORETURN void zend_fiber_trampoline(boost_context_data data)
#endif
{
	/* Initialize transfer struct with a copy of passed data. */
#ifdef ZEND_FIBER_UCONTEXT
	zend_fiber_transfer transfer = *transfer_data;
#else
	zend_fiber_transfer transfer = *data.transfer;
#endif

	zend_fiber_context *from = transfer.context;

#ifdef __SANITIZE_ADDRESS__
	__sanitizer_finish_switch_fiber(NULL, &from->stack->asan_pointer, &from->stack->asan_size);
#endif

#ifndef ZEND_FIBER_UCONTEXT
	/* Get the context that resumed us and update its handle to allow for symmetric coroutines. */
	from->handle = data.handle;
#endif

	/* Ensure that previous fiber will be cleaned up (needed by symmetric coroutines). */
	if (from->status == ZEND_FIBER_STATUS_DEAD) {
		zend_fiber_destroy_context(from);
	}

	zend_fiber_context *context = EG(current_fiber_context);

	context->function(&transfer);
	context->status = ZEND_FIBER_STATUS_DEAD;

	/* Final context switch, the fiber must not be resumed afterwards! */
	zend_fiber_switch_context(&transfer);

	/* Abort here because we are in an inconsistent program state. */
	abort();
}

ZEND_API void zend_fiber_switch_block(void)
{
	++zend_fiber_switch_blocking;
}

ZEND_API void zend_fiber_switch_unblock(void)
{
	ZEND_ASSERT(zend_fiber_switch_blocking && "Fiber switching was not blocked");
	--zend_fiber_switch_blocking;
}

ZEND_API bool zend_fiber_switch_blocked(void)
{
	return zend_fiber_switch_blocking;
}

ZEND_API zend_result zend_fiber_init_context(zend_fiber_context *context, void *kind, zend_fiber_coroutine coroutine, size_t stack_size)
{
	context->stack = zend_fiber_stack_allocate(stack_size);

	if (UNEXPECTED(!context->stack)) {
		return FAILURE;
	}

#ifdef ZEND_FIBER_UCONTEXT
	ucontext_t *handle = &context->stack->ucontext;

	getcontext(handle);

	handle->uc_stack.ss_size = context->stack->size;
	handle->uc_stack.ss_sp = context->stack->pointer;
	handle->uc_stack.ss_flags = 0;
	handle->uc_link = NULL;

	makecontext(handle, (void (*)(void)) zend_fiber_trampoline, 0);

	context->handle = handle;
#else
	// Stack grows down, calculate the top of the stack. make_fcontext then shifts pointer to lower 16-byte boundary.
	void *stack = (void *) ((uintptr_t) context->stack->pointer + context->stack->size);

#if BOOST_CONTEXT_SHADOW_STACK
	// pass the shadow stack pointer to make_fcontext
	// i.e., link the new shadow stack with the new fcontext
	// TODO should be a better way?
	*((unsigned long*) (stack - 8)) = (unsigned long)context->stack->ss_base + context->stack->ss_size;
#endif

	context->handle = make_fcontext(stack, context->stack->size, zend_fiber_trampoline);
	ZEND_ASSERT(context->handle != NULL && "make_fcontext() never returns NULL");
#endif

	context->kind = kind;
	context->function = coroutine;

	// Set status in case memory has not been zeroed.
	context->status = ZEND_FIBER_STATUS_INIT;

	zend_observer_fiber_init_notify(context);

	return SUCCESS;
}

ZEND_API void zend_fiber_destroy_context(zend_fiber_context *context)
{
	zend_observer_fiber_destroy_notify(context);

	// This code allows freeing the memory of the context independently of the stack memory.
	zend_fiber_stack *stack = context->stack;

	if (context->cleanup) {
		context->cleanup(context);
	}

	zend_fiber_stack_free(stack);
}

ZEND_API void zend_fiber_switch_context(zend_fiber_transfer *transfer)
{
	zend_fiber_context *from = EG(current_fiber_context);
	zend_fiber_context *to = transfer->context;
	zend_fiber_vm_state state;

	ZEND_ASSERT(to && to->handle && to->status != ZEND_FIBER_STATUS_DEAD && "Invalid fiber context");
	ZEND_ASSERT(from && "From fiber context must be present");
	ZEND_ASSERT(to != from && "Cannot switch into the running fiber context");

	/* Assert that all error transfers hold a Throwable value. */
	ZEND_ASSERT((
		!(transfer->flags & ZEND_FIBER_TRANSFER_FLAG_ERROR) ||
		(Z_TYPE(transfer->value) == IS_OBJECT && (
			zend_is_unwind_exit(Z_OBJ(transfer->value)) ||
			zend_is_graceful_exit(Z_OBJ(transfer->value)) ||
			instanceof_function(Z_OBJCE(transfer->value), zend_ce_throwable)
		))
	) && "Error transfer requires a throwable value");

	if (UNEXPECTED(ZEND_OBSERVER_FIBER_SWITCH_ENABLED)) {
		zend_observer_fiber_switch_notify(from, to);
	}

	zend_fiber_capture_vm_state(&state);

	/* Leave our EH_THROW window behind: it belongs to whoever opened it. A context
	 * resumed by this switch restores its own below, in its own frame of this
	 * function; a context entered for the first time never reaches that restore,
	 * and without this would run inside a window it never opened. */
	EG(error_handling) = EH_NORMAL;
	EG(exception_class) = NULL;
	ZEND_ASYNC_G(unwinding_frame) = NULL;
	/* The marks of this fiber stay on, as those of a call that a nested one interrupts. */
	EG(call_marks) = NULL;

	to->status = ZEND_FIBER_STATUS_RUNNING;

	if (EXPECTED(from->status == ZEND_FIBER_STATUS_RUNNING)) {
		from->status = ZEND_FIBER_STATUS_SUSPENDED;
	}

	/* Update transfer context with the current fiber before switching. */
	transfer->context = from;

	EG(current_fiber_context) = to;

#ifdef __SANITIZE_ADDRESS__
	void *fake_stack = NULL;
	__sanitizer_start_switch_fiber(
		from->status != ZEND_FIBER_STATUS_DEAD ? &fake_stack : NULL,
		to->stack->asan_pointer,
		to->stack->asan_size);
#endif

#ifdef ZEND_FIBER_UCONTEXT
	transfer_data = transfer;

	swapcontext(from->handle, to->handle);

	/* Copy transfer struct because it might live on the other fiber's stack that will eventually be destroyed. */
	*transfer = *transfer_data;
#else
	boost_context_data data = jump_fcontext(to->handle, transfer);

	/* Copy transfer struct because it might live on the other fiber's stack that will eventually be destroyed. */
	*transfer = *data.transfer;
#endif

	to = transfer->context;

#ifndef ZEND_FIBER_UCONTEXT
	/* Get the context that resumed us and update its handle to allow for symmetric coroutines. */
	to->handle = data.handle;
#endif

#ifdef __SANITIZE_ADDRESS__
	__sanitizer_finish_switch_fiber(fake_stack, &to->stack->asan_pointer, &to->stack->asan_size);
#endif

	EG(current_fiber_context) = from;

	zend_fiber_restore_vm_state(&state);

	/* Destroy prior context if it has been marked as dead. */
	if (to->status == ZEND_FIBER_STATUS_DEAD) {
		zend_fiber_destroy_context(to);
	}
}

static void zend_fiber_cleanup(zend_fiber_context *context)
{
	zend_fiber *fiber = zend_fiber_from_context(context);

	zend_vm_stack current_stack = EG(vm_stack);
	EG(vm_stack) = fiber->vm_stack;
	zend_vm_stack_destroy();
	EG(vm_stack) = current_stack;
	fiber->execute_data = NULL;
	fiber->stack_bottom = NULL;
	fiber->caller = NULL;
}

static void zend_fiber_addref_callable(zend_fiber *fiber)
{
	// Keep a reference to closures or callable objects while the fiber is running.
	Z_TRY_ADDREF(fiber->fci.function_name);

	/* For [A::class, 'm'] or "A::m" inside a method of A, fci.object is the caller's $this. */
	if (fiber->fci.object != NULL) {
		GC_ADDREF(fiber->fci.object);
	}
}

static void zend_fiber_get_gc_callable(zend_fiber *fiber, zend_get_gc_buffer *buf)
{
	zend_get_gc_buffer_add_zval(buf, &fiber->fci.function_name);

	if (fiber->fci.object != NULL) {
		zend_get_gc_buffer_add_obj(buf, fiber->fci.object);
	}
}

static void zend_fiber_release_callable(zend_fiber *fiber)
{
	zval_ptr_dtor(&fiber->fci.function_name);
	ZVAL_UNDEF(&fiber->fci.function_name);
	fiber->fci_cache = empty_fcall_info_cache;

	if (fiber->fci.object != NULL) {
		zend_object *object = fiber->fci.object;
		fiber->fci.object = NULL;
		OBJ_RELEASE(object);
	}
}

static ZEND_STACK_ALIGNED void zend_fiber_execute(zend_fiber_transfer *transfer)
{
	ZEND_ASSERT(Z_TYPE(transfer->value) == IS_NULL && "Initial transfer value to fiber context must be NULL");
	ZEND_ASSERT(!transfer->flags && "No flags should be set on initial transfer");

	zend_fiber *fiber = EG(active_fiber);

	/* We cannot rely on EG(error_reporting) as a silence operator @ may modify the executor global error_reporting
	 * value without changing the underlying INI value */
	zend_long error_reporting = zend_ini_long_literal("error_reporting");

	EG(vm_stack) = NULL;

	zend_first_try {
		zend_vm_stack stack = zend_vm_stack_new_page(ZEND_FIBER_VM_STACK_SIZE, NULL);
		EG(vm_stack) = stack;
		EG(vm_stack_top) = stack->top + ZEND_CALL_FRAME_SLOT;
		EG(vm_stack_end) = stack->end;
		EG(vm_stack_page_size) = ZEND_FIBER_VM_STACK_SIZE;

		fiber->execute_data = (zend_execute_data *) stack->top;
		fiber->stack_bottom = fiber->execute_data;

		memset(fiber->execute_data, 0, sizeof(zend_execute_data));

		fiber->execute_data->func = &zend_fiber_function;
		fiber->stack_bottom->prev_execute_data = EG(current_execute_data);

		EG(current_execute_data) = fiber->execute_data;
		EG(jit_trace_num) = 0;
		EG(error_reporting) = error_reporting;

#ifdef ZEND_CHECK_STACK_LIMIT
		EG(stack_base) = zend_fiber_stack_base(fiber->context.stack);
		EG(stack_limit) = zend_fiber_stack_limit(fiber->context.stack);
#endif

		fiber->fci.retval = &fiber->result;

		zend_call_function(&fiber->fci, &fiber->fci_cache);

		/* Cleanup callback and unset field to prevent GC / duplicate dtor issues. */
		zend_fiber_release_callable(fiber);

		if (EG(exception)) {
			if (!(fiber->flags & ZEND_FIBER_FLAG_DESTROYED) || !zend_is_graceful_exit(EG(exception))) {
				fiber->flags |= ZEND_FIBER_FLAG_THREW;
				transfer->flags = ZEND_FIBER_TRANSFER_FLAG_ERROR;

				ZVAL_OBJ_COPY(&transfer->value, EG(exception));
			}

			zend_clear_exception();
		}
	} zend_catch {
		fiber->flags |= ZEND_FIBER_FLAG_BAILOUT;
		transfer->flags = ZEND_FIBER_TRANSFER_FLAG_BAILOUT;
	} zend_end_try();

	fiber->context.cleanup = &zend_fiber_cleanup;
	fiber->vm_stack = EG(vm_stack);

	transfer->context = fiber->caller;
}

/* Handles forwarding of result / error from a transfer into the running fiber. */
static zend_always_inline void zend_fiber_delegate_transfer_result(
	zend_fiber_transfer *transfer, INTERNAL_FUNCTION_PARAMETERS
) {
	if (transfer->flags & ZEND_FIBER_TRANSFER_FLAG_ERROR) {
		/* Use internal throw to skip the Throwable-check that would fail for (graceful) exit. */
		zend_throw_exception_internal(Z_OBJ(transfer->value));
		RETURN_THROWS();
	}

	if (return_value != NULL) {
		RETURN_COPY_VALUE(&transfer->value);
	} else {
		zval_ptr_dtor(&transfer->value);
	}
}

static zend_always_inline zend_fiber_transfer zend_fiber_switch_to(
	zend_fiber_context *context, zval *value, bool exception
) {
	zend_fiber_transfer transfer = {
		.context = context,
		.flags = exception ? ZEND_FIBER_TRANSFER_FLAG_ERROR : 0,
	};

	if (value) {
		ZVAL_COPY(&transfer.value, value);
	} else {
		ZVAL_NULL(&transfer.value);
	}

	zend_fiber_switch_context(&transfer);

	/* Forward bailout into current fiber. */
	if (UNEXPECTED(transfer.flags & ZEND_FIBER_TRANSFER_FLAG_BAILOUT)) {
		EG(active_fiber) = NULL;
		zend_bailout();
	}

	return transfer;
}

static zend_always_inline zend_fiber_transfer zend_fiber_resume_internal(zend_fiber *fiber, zval *value, bool exception)
{
	zend_fiber *previous = EG(active_fiber);

	if (previous) {
		previous->execute_data = EG(current_execute_data);
	}

	fiber->caller = EG(current_fiber_context);
	EG(active_fiber) = fiber;

	zend_fiber_transfer transfer = zend_fiber_switch_to(fiber->previous, value, exception);

	EG(active_fiber) = previous;

	return transfer;
}

static zend_always_inline zend_fiber_transfer zend_fiber_suspend_internal(zend_fiber *fiber, zval *value)
{
	ZEND_ASSERT(!(fiber->flags & ZEND_FIBER_FLAG_DESTROYED));
	ZEND_ASSERT(fiber->context.status == ZEND_FIBER_STATUS_RUNNING || fiber->context.status == ZEND_FIBER_STATUS_SUSPENDED);
	ZEND_ASSERT(fiber->caller != NULL);

	zend_fiber_context *caller = fiber->caller;
	fiber->previous = EG(current_fiber_context);
	fiber->caller = NULL;
	fiber->execute_data = EG(current_execute_data);

	return zend_fiber_switch_to(caller, value, false);
}

/////////////////////////////////////////////////////////////////////////////
/// Async Event Integration
/////////////////////////////////////////////////////////////////////////////

static bool zend_fiber_async_event_add_callback(zend_async_event_t *event, zend_async_event_callback_t *callback)
{
	return zend_async_callbacks_push(event, callback);
}

/* {{{ libuv_remove_callback */
static bool zend_fiber_async_event_del_callback(zend_async_event_t *event, zend_async_event_callback_t *callback)
{
	return zend_async_callbacks_remove(event, callback);
}

/* }}} */

static bool zend_fiber_async_event_start(zend_async_event_t *event)
{
	if (UNEXPECTED(ZEND_ASYNC_EVENT_IS_CLOSED(event))) {
		return true;
	}

	event->loop_ref_count++;
	return true;
}

static bool zend_fiber_async_event_stop(zend_async_event_t *event)
{
	if (event->loop_ref_count > 1) {
		event->loop_ref_count--;
	}

	if (UNEXPECTED(ZEND_ASYNC_EVENT_IS_CLOSED(event))) {
		event->loop_ref_count = 0;
	}

	return true;
}

static bool zend_fiber_async_event_dispose(zend_async_event_t *event)
{
	if (ZEND_ASYNC_EVENT_REFCOUNT(event) > 1) {
		ZEND_ASYNC_EVENT_DEL_REF(event);
		return true;
	}

	if (event->loop_ref_count > 0) {
		event->loop_ref_count = 1;
		event->stop(event);
	}

	zend_async_callbacks_free(event);

	efree(event);
	return true;
}

/**
 * The method returns information about the event associated with the Fiber. There are two cases:
 * 1. When a coroutine has started a Fiber. In this case, the coroutine is waiting for it.
 * 2. When the Fiber has stopped and is waiting to be resumed.
 * In this case, the Fiber is not linked to any other coroutines.
 *
 * @param event
 * @return
 */
static zend_string * zend_fiber_async_event_info(zend_async_event_t *event)
{
	const zend_fiber_event * fiber_event = (zend_fiber_event *) event;

	if (UNEXPECTED(fiber_event->fiber->coroutine == NULL)) {
		return zend_strpprintf(0, "The destroyed Fiber %d", fiber_event->fiber->std.handle);
	}

	if (fiber_event->is_suspended)
	{
		const zend_async_waker_t *waker = fiber_event->fiber->coroutine->waker;

		if (waker == NULL) {
			return zend_strpprintf(0,
								   "The suspended Fiber %d waits to be resumed",
								   fiber_event->fiber->std.handle);
		} else {
			return zend_strpprintf(0,
								   "The suspended Fiber %d at %s:%d waits to be resumed",
								   fiber_event->fiber->std.handle,
								   waker->filename ? ZSTR_VAL(waker->filename) : "",
								   waker->lineno);
		}
	}

	const zend_coroutine_t *coroutine = fiber_event->fiber->coroutine;

	// Try to define fiber function
	zend_string *function_name = NULL;

	if (coroutine->fcall) {
		function_name = zend_get_callable_name_ex(&coroutine->fcall->fci.function_name, NULL);
	} else {
		function_name = zend_string_init("internal function", sizeof("internal function") - 1, 0);
	}

	return zend_strpprintf(0,
						   "Fiber %d spawned at %s:%d (%s)",
						   fiber_event->fiber->std.handle,
						   coroutine->filename ? ZSTR_VAL(coroutine->filename) : "",
						   coroutine->lineno,
						   ZSTR_VAL(function_name));
}

static zend_fiber_event* zend_fiber_event_new(zend_fiber *fiber, const bool is_suspended)
{
	zend_fiber_event * event = ecalloc(1, sizeof(zend_fiber_event));
	zend_async_event_t *base = &event->base;

	base->ref_count = 1;
	base->add_callback = zend_fiber_async_event_add_callback;
	base->del_callback = zend_fiber_async_event_del_callback;
	base->start = zend_fiber_async_event_start;
	base->stop = zend_fiber_async_event_stop;
	base->dispose = zend_fiber_async_event_dispose;
	base->info = zend_fiber_async_event_info;

	event->fiber = fiber;
	event->is_suspended = is_suspended;
	return event;
}

/* Between a Fiber and whoever runs it the marks of both stay on, as without coroutines. */
static bool zend_fiber_suspend_coroutine(void)
{
	zend_call_mark *marks = EG(call_marks);
	EG(call_marks) = NULL;

	const bool result = ZEND_ASYNC_SUSPEND();

	EG(call_marks) = marks;

	return result;
}

/**
 * The method suspends the current coroutine until the Fiber returns control.
 *
 * @param fiber
 * @param return_value
 * @return
 */
static zend_result zend_fiber_await(zend_fiber *fiber, zval *return_value)
{
	zend_coroutine_t *current_coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	// When a Fiber starts, it blocks the execution of the current coroutine.
	// That is, the current coroutine enters a waiting state for the Fiber.
	ZEND_ASSERT(current_coroutine != NULL && "There must be a current coroutine if a fiber has a coroutine");

	if (UNEXPECTED(current_coroutine == fiber->coroutine)) {
		zend_throw_error(zend_ce_fiber_error, "A Fiber cannot be awaited from within itself");
		return FAILURE;
	}

	/* Record the caller on the called fiber for backtrace linking. */
	fiber->caller_coroutine = current_coroutine;

	/* Link backtrace chain to caller's execute_data. */
	if (fiber->stack_bottom) {
		/* Resume: root frame exists, update link directly. */
		fiber->stack_bottom->prev_execute_data = EG(current_execute_data);
	} else {
		/* Start: root frame not created yet, save for coroutine_entry_point. */
		fiber->execute_data = EG(current_execute_data);
	}

	if (fiber->yield_event == NULL) {
		fiber->yield_event = zend_fiber_event_new(fiber, false);

		if (UNEXPECTED(fiber->yield_event == NULL)) {
			fiber->caller_coroutine = NULL;
			if (fiber->stack_bottom) {
				fiber->stack_bottom->prev_execute_data = NULL;
			}
			fiber->execute_data = NULL;
			return FAILURE;
		}
	}

	zend_async_waker_t *waker = ZEND_ASYNC_WAKER_NEW(current_coroutine);
	if (UNEXPECTED(waker == NULL)) {
		fiber->caller_coroutine = NULL;
		if (fiber->stack_bottom) {
			fiber->stack_bottom->prev_execute_data = NULL;
		}
		fiber->execute_data = NULL;
		return FAILURE;
	}

	ZVAL_NULL(return_value);

	zend_async_resume_when(
		current_coroutine,
		&fiber->yield_event->base,
		false,
		zend_async_waker_callback_resolve,
		NULL
	);

	const bool is_resumed = zend_fiber_suspend_coroutine();

	/* Forward bailout into the current coroutine, as zend_fiber_switch_to() does without coroutines. */
	if (UNEXPECTED(fiber->flags & ZEND_FIBER_FLAG_BAILOUT)) {
		fiber->caller_coroutine = NULL;
		zend_async_waker_clean(current_coroutine);
		zend_bailout();
	}

	if (UNEXPECTED(fiber->flags & ZEND_FIBER_FLAG_OOM)) {
		fiber->flags &= ~ZEND_FIBER_FLAG_OOM;
		EG(delayed_oom).state = ZEND_OOM_STATE_HANDLED;
	}

	if (!UNEXPECTED(is_resumed)) {
		fiber->caller_coroutine = NULL;
		if (fiber->stack_bottom) {
			fiber->stack_bottom->prev_execute_data = NULL;
		}
		zend_async_waker_clean(current_coroutine);
		return FAILURE;
	}

	fiber->caller_coroutine = NULL;
	if (fiber->stack_bottom) {
		fiber->stack_bottom->prev_execute_data = NULL;
	}

	if (!Z_ISUNDEF_P(&waker->result)) {
		if (fiber->coroutine != NULL && !ZEND_COROUTINE_IS_FINISHED(fiber->coroutine)) {
			/* Fiber yielded — return the suspended value */
			ZVAL_COPY_VALUE(return_value, &waker->result);
		} else {
			/* Fiber completed — start()/resume() returns NULL.
			 * The return value is accessible via getReturn(). */
			zval_ptr_dtor(&waker->result);
		}
		ZVAL_UNDEF(&waker->result);
	}

	zend_async_waker_clean(current_coroutine);

	return SUCCESS;
}

/**
 * The method suspends the Fiber’s internal coroutine until someone resumes it again.
 *
 * @param fiber
 * @param return_value
 * @return
 */
static zend_result zend_fiber_yield(zend_fiber *fiber, zval *value, zval *return_value)
{
	zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	if (UNEXPECTED(coroutine != fiber->coroutine)) {
		zend_throw_error(zend_ce_fiber_error, "The current coroutine must be the fiber's coroutine");
		return FAILURE;
	}

	zend_fiber_event * yield_event = fiber->yield_event;

	if (yield_event == NULL) {
		zend_throw_error(zend_ce_fiber_error, "Cannot yield a fiber that is not running");
		return FAILURE;
	}

	ZEND_COROUTINE_SET_YIELD(fiber->coroutine);

	ZEND_ASYNC_EVENT_CLR_EXCEPTION_HANDLED(&yield_event->base);
	ZEND_ASYNC_EVENT_SET_ZVAL_RESULT(&yield_event->base);
	ZEND_ASYNC_CALLBACKS_NOTIFY(&yield_event->base, value, NULL);

	if (UNEXPECTED(EG(exception))) {
		return FAILURE;
	}

	//
	// Now we create an event that points to this fiber
	// and make the fiber “wait for itself.” In reality, the fiber will be waiting for a resume operation.
	//

	if (fiber->resume_event == NULL) {
		fiber->resume_event = zend_fiber_event_new(fiber, true);

		if (UNEXPECTED(fiber->resume_event == NULL)) {
			return FAILURE;
		}
	}

	zend_async_waker_t *waker = ZEND_ASYNC_WAKER_NEW(coroutine);
	if (UNEXPECTED(waker == NULL)) {
		return FAILURE;
	}

	zend_async_resume_when(
		coroutine,
		&fiber->resume_event->base,
		false,
		zend_async_waker_callback_resolve,
		NULL
	);

	ZVAL_NULL(return_value);

	if (!UNEXPECTED(zend_fiber_suspend_coroutine())) {
		zend_async_waker_clean(coroutine);

		if (EG(exception) && (zend_is_graceful_exit(EG(exception)) || zend_is_unwind_exit(EG(exception)))) {
			/* Re-read fiber pointer: the Fiber object may have been destroyed
			 * while we were suspended (e.g. unset($fiber)). In that case
			 * zend_fiber_release_coroutine already set extended_data = NULL. */
			zend_fiber *current_fiber = (zend_fiber *) coroutine->extended_data;
			if (current_fiber != NULL) {
				current_fiber->flags |= ZEND_FIBER_FLAG_DESTROYED;
			}
		}

		return FAILURE;
	}

	if (!Z_ISUNDEF_P(&waker->result)) {
		ZVAL_COPY_VALUE(return_value, &waker->result);
		ZVAL_UNDEF(&waker->result);
	}

	zend_async_waker_clean(coroutine);

	return SUCCESS;
}

static void zend_fiber_resume_coroutine(zend_fiber *fiber, zval *value, zval *exception, zval *return_value)
{
	if (ZEND_ASYNC_CURRENT_COROUTINE == fiber->coroutine) {
		zend_throw_error(zend_ce_fiber_error, "Cannot resume a fiber that is not suspended");
		return;
	}

	if (ZEND_COROUTINE_IS_FINISHED(fiber->coroutine)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot resume a fiber that is not suspended");
		return;
	}

	if (UNEXPECTED(fiber->resume_event == NULL)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot resume a fiber that is not suspended");
		return;
	}

	ZEND_COROUTINE_CLR_YIELD(fiber->coroutine);

	// Wake up the fiber's coroutine
	if (UNEXPECTED(exception)) {
		ZEND_ASYNC_EVENT_CLR_ZVAL_RESULT(&fiber->resume_event->base);
		ZEND_ASYNC_CALLBACKS_NOTIFY(&fiber->resume_event->base, NULL, Z_OBJ_P(exception));
	} else {
		ZEND_ASYNC_EVENT_SET_ZVAL_RESULT(&fiber->resume_event->base);
		ZEND_ASYNC_CALLBACKS_NOTIFY(&fiber->resume_event->base, value, NULL);
	}

	if (UNEXPECTED(EG(exception))) {
		return;
	}

	if (zend_fiber_await(fiber, return_value) == FAILURE) {
		return;
	}
}

/**
 * Coroutine entry point that executes the Fiber.
 */
static void coroutine_entry_point(void)
{
	zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	if (!ZEND_COROUTINE_IS_FIBER(coroutine)) {
		zend_throw_error(zend_ce_fiber_error, "Coroutine entry point called for non-fiber coroutine");
		return;
	}

	zend_fiber *fiber = coroutine->extended_data;

	if (UNEXPECTED(fiber == NULL || coroutine->fcall == NULL)) {
		zend_throw_error(zend_ce_fiber_error, "Fiber coroutine has no callback function");
		return;
	}

	/* Save root frame and link backtrace to caller. */
	zend_execute_data *const root_frame = EG(current_execute_data);
	fiber->stack_bottom = root_frame;
	if (fiber->execute_data) {
		fiber->stack_bottom->prev_execute_data = fiber->execute_data;
		fiber->execute_data = NULL;
	}

	bool is_bailout = false;
	/* Whoever has started or resumed the fiber waits: a fatal error is theirs, as without coroutines. Not one by which the
	 * script ends already. */
	volatile bool is_forwarded = false;
	zend_object **exception_ptr = &EG(exception);
	zend_object *prev_exception = NULL;
	zend_object **prev_exception_ptr = &prev_exception;
	zend_object *exception = NULL;

	zend_try
	{
		coroutine->fcall->fci.retval = &coroutine->result;
		zend_call_function(&coroutine->fcall->fci, &coroutine->fcall->fci_cache);
		coroutine->fcall->fci.retval = NULL;

		fiber = coroutine->extended_data;
		if (fiber != NULL && fiber->fci.object != NULL) {
			zend_object *object = fiber->fci.object;
			fiber->fci.object = NULL;
			OBJ_RELEASE(object);
		}

		if (UNEXPECTED(ZEND_HAS_OOM())) {
			zend_handle_delayed_oom();
		}
	}
	zend_catch
	{
		is_bailout = true;
		ZEND_ASYNC_WAKER_DESTROY(coroutine);
	}
	zend_end_try();

	zend_try
	{
		// Get fiber again (may have been destroyed)
		fiber = coroutine->extended_data;
		zend_async_event_t *yield_event_base = NULL;

		if (fiber && fiber->yield_event) {
			yield_event_base = &fiber->yield_event->base;
		}

		//
		// There must be a 100% guarantee
		// that the exception will be handled by one of the handlers.
		// We believe that if yield_event has at least one handler, it must properly absorb the exception.
		// So, we need to verify that such handlers exist.
		//
		// If there are no handlers,
		// the exception will reach the coroutine's default handler and continue further along the chain.
		//
		if (EXPECTED(yield_event_base && yield_event_base->callbacks.length > 0)) {
			//
			// Notify any waiters that the fiber has completed
			// and handle propagation of exceptions
			//

			if (UNEXPECTED(*exception_ptr)) {
				if (*prev_exception_ptr) {
					zend_exception_set_previous(*exception_ptr, *prev_exception_ptr);
					*prev_exception_ptr = NULL;
				}

				exception = *exception_ptr;
				GC_ADDREF(exception);

				zend_clear_exception();

				/* exit() goes to the code that resumed the fiber, as without
				 * TrueAsync; a destroyed fiber has no such code waiting. */
				if (zend_is_graceful_exit(exception)
					|| (zend_is_unwind_exit(exception)
						&& (fiber == NULL || (fiber->flags & ZEND_FIBER_FLAG_DESTROYED)))) {
					OBJ_RELEASE(exception);
					exception = NULL;
					ZEND_ASYNC_SHUTDOWN();
				} else if (fiber) {
					fiber->flags |= ZEND_FIBER_FLAG_THREW;

					/* The state of the error goes along with the exit that unwinds: here it would end the script. */
					if (UNEXPECTED(ZEND_HAS_OOM()) && zend_is_unwind_exit(exception)) {
						fiber->flags |= ZEND_FIBER_FLAG_OOM;
						EG(delayed_oom).state = ZEND_OOM_STATE_NONE;
					}
				}
			}

			if (UNEXPECTED(is_bailout) && !ZEND_COROUTINE_IS_BAILOUT(coroutine)) {
				fiber->flags |= ZEND_FIBER_FLAG_BAILOUT;
				is_forwarded = true;
				/* Others may run before the caller. */
				zend_bailout_survived(root_frame);
			}

			// Notify with result from coroutine->result
			ZEND_ASYNC_EVENT_CLR_EXCEPTION_HANDLED(yield_event_base);
			ZEND_ASYNC_EVENT_SET_ZVAL_RESULT(yield_event_base);
			ZEND_ASYNC_CALLBACKS_NOTIFY(yield_event_base, &coroutine->result, exception);
			zend_async_callbacks_free(yield_event_base);

			if (exception && ZEND_ASYNC_EVENT_IS_EXCEPTION_HANDLED(yield_event_base)) {
				OBJ_RELEASE(exception);
				exception = NULL;
			} else if (exception) {
				zend_throw_exception_internal(exception);
			}
		}
	}
	zend_catch
	{
		is_bailout = true;
		ZEND_ASYNC_WAKER_DESTROY(coroutine);
	}
	zend_end_try();

	// Update fiber flags if it still exists
	fiber = coroutine->extended_data;
	if (fiber) {
		/* Unlink the backtrace chain from the caller's execute_data.
		 * coroutine_entry_point linked stack_bottom->prev_execute_data to the
		 * caller's frame for backtrace purposes.  That caller frame may be freed
		 * after the main script finishes (zend_execute_script frees the op_array),
		 * so we must sever the link before the fiber context is reused. */
		if (fiber->stack_bottom) {
			fiber->stack_bottom->prev_execute_data = NULL;
		}
		fiber->stack_bottom = NULL;
		if (is_bailout) {
			fiber->flags |= ZEND_FIBER_FLAG_BAILOUT;
		}
	}

	if (is_bailout && !is_forwarded) {
		zend_bailout();
	}
}

/* A coroutine cancelled after Fiber::start() has queued it never gets to coroutine_entry_point(),
 * which wakes the caller of start(): the cancellation goes to the caller from here. */
static void fiber_coroutine_dispose(zend_coroutine_t *coroutine)
{
	const zend_fiber *fiber = coroutine->extended_data;

	if (EXPECTED(ZEND_COROUTINE_IS_STARTED(coroutine) || coroutine->exception == NULL)
			|| fiber == NULL || fiber->yield_event == NULL) {
		return;
	}

	zend_async_event_t *yield_event = &fiber->yield_event->base;

	ZEND_ASYNC_EVENT_CLR_EXCEPTION_HANDLED(yield_event);
	ZEND_ASYNC_CALLBACKS_NOTIFY(yield_event, NULL, coroutine->exception);
	zend_async_callbacks_free(yield_event);

	if (ZEND_ASYNC_EVENT_IS_EXCEPTION_HANDLED(yield_event)) {
		ZEND_COROUTINE_SET_EXCEPTION_HANDLED(coroutine);
	}
}

ZEND_API zend_result zend_fiber_start(zend_fiber *fiber, zval *return_value)
{
	if (EXPECTED(fiber->coroutine)) {
		if (ZEND_COROUTINE_IS_STARTED(fiber->coroutine)) {
			zend_throw_error(zend_ce_fiber_error, "Cannot start a fiber that has already been started");
			return FAILURE;
		}

		ZEND_ASYNC_ENQUEUE_COROUTINE(fiber->coroutine);

		if (UNEXPECTED(EG(exception))) {
			return FAILURE;
		}

		return zend_fiber_await(fiber, return_value);
	}

	ZEND_ASSERT(fiber->context.status == ZEND_FIBER_STATUS_INIT);

	if (zend_fiber_init_context(&fiber->context, zend_ce_fiber, zend_fiber_execute, EG(fiber_stack_size)) == FAILURE) {
		return FAILURE;
	}

	fiber->previous = &fiber->context;

	zend_fiber_transfer transfer = zend_fiber_resume_internal(fiber, NULL, false);

	zend_fiber_delegate_transfer_result(&transfer, EG(current_execute_data), return_value);

	return SUCCESS;
}

ZEND_API void zend_fiber_resume(zend_fiber *fiber, zval *value, zval *return_value)
{
	if (EXPECTED(fiber->coroutine)) {
		zend_fiber_resume_coroutine(fiber, value, /* exception */ NULL, return_value);
		return;
	}

	ZEND_ASSERT(fiber->context.status == ZEND_FIBER_STATUS_SUSPENDED && fiber->caller == NULL);

	fiber->stack_bottom->prev_execute_data = EG(current_execute_data);

	zend_fiber_transfer transfer = zend_fiber_resume_internal(fiber, value, /* exception */ false);

	zend_fiber_delegate_transfer_result(&transfer, EG(current_execute_data), return_value);
}

ZEND_API void zend_fiber_resume_exception(zend_fiber *fiber, zval *exception, zval *return_value)
{
	if (EXPECTED(fiber->coroutine)) {
		zend_fiber_resume_coroutine(fiber, /* value */ NULL, exception, return_value);
		return;
	}

	ZEND_ASSERT(fiber->context.status == ZEND_FIBER_STATUS_SUSPENDED && fiber->caller == NULL);

	fiber->stack_bottom->prev_execute_data = EG(current_execute_data);

	zend_fiber_transfer transfer = zend_fiber_resume_internal(fiber, exception, /* exception */ true);

	zend_fiber_delegate_transfer_result(&transfer, EG(current_execute_data), return_value);
}

ZEND_API void zend_fiber_suspend(zend_fiber *fiber, zval *value, zval *return_value)
{
	if (EXPECTED(fiber->coroutine)) {
		zend_fiber_yield(fiber, value, return_value);
		return;
	}

	fiber->stack_bottom->prev_execute_data = NULL;

	zend_fiber_transfer transfer = zend_fiber_suspend_internal(fiber, value);

	zend_fiber_delegate_transfer_result(&transfer, EG(current_execute_data), return_value);
}

/* Whether another extension has made the running fiber: it switches fibers without the scheduler, and a Fiber made in it
 * is no coroutine but switches the same way. So does one made in such a Fiber. */
static bool zend_fiber_is_in_foreign_context(void)
{
	const zend_fiber_context *context = EG(current_fiber_context);

	return context != EG(main_fiber_context) && context->kind != ZEND_ASYNC_GET_CE(ZEND_ASYNC_CLASS_COROUTINE);
}

static zend_object *zend_fiber_object_create(zend_class_entry *ce)
{
	zend_fiber *fiber = emalloc(sizeof(zend_fiber));
	memset(fiber, 0, sizeof(zend_fiber));

	if ((ZEND_ASYNC_IS_READY || ZEND_ASYNC_IS_ACTIVE) && UNEXPECTED(zend_fiber_is_in_foreign_context())) {
		zend_object_std_init(&fiber->std, ce);
		return &fiber->std;
	}

	if (UNEXPECTED(ZEND_ASYNC_IS_READY)) {
		ZEND_ASYNC_SCHEDULER_LAUNCH();

		/* The Fiber works as without TrueAsync, and start() throws if there is no stack for it. */
		if (UNEXPECTED(EG(exception) && !ZEND_ASYNC_IS_ACTIVE)) {
			zend_clear_exception();
		}
	}

	if (ZEND_ASYNC_IS_ACTIVE) {
		fiber->coroutine = ZEND_ASYNC_NEW_COROUTINE(NULL);
		if (fiber->coroutine) {
			ZEND_COROUTINE_SET_FIBER(fiber->coroutine);
			fiber->coroutine->extended_data = fiber;
			fiber->coroutine->internal_entry = coroutine_entry_point;
			fiber->coroutine->extended_dispose = fiber_coroutine_dispose;

			/* Initialize coroutine result storage for fiber */
			ZVAL_UNDEF(&fiber->coroutine->result);
		}

		zend_async_scope_t *scope = ZEND_ASYNC_CURRENT_SCOPE;
		zval options;
		ZVAL_UNDEF(&options);
		/* The object must exist. An exception goes to the code that makes it. */
		scope->before_coroutine_enqueue(fiber->coroutine, scope, &options);
		zval_ptr_dtor(&options);
	}

	zend_object_std_init(&fiber->std, ce);
	return &fiber->std;
}

/* Dropping a suspended Fiber does not wait for it: its finally blocks run in its own coroutine, when the current one
 * next waits or ends. An exit() there ends the script from that moment. */
static void zend_fiber_release_coroutine(zend_fiber *fiber)
{
	if (fiber->coroutine == NULL) {
		return;
	}

	//
	// A situation is possible where a Fiber is destroyed earlier than the coroutine,
	// while the coroutine is already running. In this case, we cancel the coroutine.
	//
	zend_coroutine_t *coroutine = fiber->coroutine;
	coroutine->extended_data = NULL;
	fiber->coroutine = NULL;

	if (ZEND_COROUTINE_IS_FINISHED(coroutine) || false == ZEND_COROUTINE_IS_STARTED(coroutine)) {
		/* Only the fiber can start the coroutine: whoever else holds it would wait forever. */
		if (false == ZEND_COROUTINE_IS_FINISHED(coroutine) && false == ZEND_COROUTINE_IS_CANCELLED(coroutine)
				&& ZEND_ASYNC_IS_ACTIVE && ZEND_ASYNC_EVENT_REFCOUNT(&coroutine->event) > 1) {
			zend_object *exception = EG(exception);
			EG(exception) = NULL;
			ZEND_ASYNC_CANCEL(coroutine, NULL, false);

			if (exception != NULL) {
				zend_exception_set_previous(exception, EG(exception));
				EG(exception) = exception;
			}
		}

		ZEND_ASYNC_EVENT_RELEASE(&coroutine->event);
		return;
	}

	ZEND_ASYNC_CANCEL(coroutine, zend_create_graceful_exit(), true);

	//
	// A Fiber shares ownership of a coroutine with the Scheduler. This is important.
	// When a coroutine is running, it belongs to the Scheduler, and its reference count must be greater than 1.
	// The purpose of this code is to ensure that when a Fiber is destroyed,
	// it correctly decrements the coroutine’s reference count without destroying the coroutine itself.
	//
	if (ZEND_COROUTINE_IS_STARTED(coroutine)) {
		ZEND_ASYNC_EVENT_RELEASE(&coroutine->event);
	}
}

static void zend_fiber_object_destroy(zend_object *object)
{
	zend_fiber *fiber = (zend_fiber *) object;

	/* The end of the request destroys every object, used or not. Whoever waits in start() or resume()
	 * holds the fiber, which goes when they let it go. */
	if (UNEXPECTED(fiber->caller_coroutine != NULL && GC_REFCOUNT(object) > 1)) {
		GC_DEL_FLAGS(object, IS_OBJ_DESTRUCTOR_CALLED);
		return;
	}

	if (fiber->resume_event != NULL) {
		ZEND_ASYNC_EVENT_RELEASE(&fiber->resume_event->base);
		fiber->resume_event = NULL;
	}

	if (fiber->yield_event != NULL) {
		ZEND_ASYNC_EVENT_RELEASE(&fiber->yield_event->base);
		fiber->yield_event = NULL;
	}

	/* Free fcall if still owned by fiber (coroutine never started).
	 * Once started, fcall ownership transfers to coroutine. */
	if (fiber->fcall != NULL) {
		zend_fcall_release(fiber->fcall);
		fiber->fcall = NULL;
	}

	zend_fiber_release_coroutine(fiber);

	if (fiber->coroutine != NULL) {
		return;
	}

	if (fiber->context.status != ZEND_FIBER_STATUS_SUSPENDED) {
		return;
	}

	zend_object *exception = EG(exception);
	const zend_op *opline_before_exception = EG(opline_before_exception);
	EG(exception) = NULL;

	zval graceful_exit;
	ZVAL_OBJ(&graceful_exit, zend_create_graceful_exit());

	fiber->flags |= ZEND_FIBER_FLAG_DESTROYED;

	zend_fiber_transfer transfer = zend_fiber_resume_internal(fiber, &graceful_exit, true);

	EG(opline_before_exception) = opline_before_exception;

	zval_ptr_dtor(&graceful_exit);

	if (transfer.flags & ZEND_FIBER_TRANSFER_FLAG_ERROR) {
		EG(exception) = Z_OBJ(transfer.value);

		if (!exception && EG(current_execute_data) && EG(current_execute_data)->func
				&& ZEND_USER_CODE(EG(current_execute_data)->func->common.type)) {
			zend_rethrow_exception(EG(current_execute_data));
		}

		zend_exception_set_previous(EG(exception), exception);

		if (!EG(current_execute_data)) {
			zend_exception_error(EG(exception), E_ERROR);
		}
	} else {
		zval_ptr_dtor(&transfer.value);
		EG(exception) = exception;
	}
}

static void zend_fiber_object_free(zend_object *object)
{
	zend_fiber *fiber = (zend_fiber *) object;

	zend_fiber_release_coroutine(fiber);

	zend_fiber_release_callable(fiber);
	if (fiber->coroutine == NULL) {
		zval_ptr_dtor(&fiber->result);
	}

	zend_object_std_dtor(&fiber->std);
}

static HashTable *zend_fiber_object_gc(zend_object *object, zval **table, int *num)
{
	zend_fiber *fiber = (zend_fiber *) object;
	zend_get_gc_buffer *buf = zend_get_gc_buffer_create();

	/*
	 * Coroutine path: walk execution stack directly without adding the coroutine
	 * object to GC buffer. This avoids involving the coroutine's refcount in
	 * trial deletion (coroutine has extra refs from event system that GC can't track).
	 */
	if (fiber->coroutine != NULL) {
		/* Add fcall if still owned by fiber (not yet started, i.e. not transferred to coroutine) */
		if (fiber->fcall != NULL) {
			zend_get_gc_buffer_add_zval(buf, &fiber->fcall->fci.function_name);
		}

		if (fiber->fci.object != NULL) {
			zend_get_gc_buffer_add_obj(buf, fiber->fci.object);
		}

		/* Expose finished coroutine to GC so Fiber→Coroutine ref is visible
		 * for cycle collection. While running, the scheduler holds an extra
		 * ref that GC can't track, so we only add it after completion. */
		if (ZEND_COROUTINE_IS_FINISHED(fiber->coroutine)) {
			zend_object *coroutine_obj = ZEND_ASYNC_EVENT_TO_OBJECT(&fiber->coroutine->event);
			zend_get_gc_buffer_add_obj(buf, coroutine_obj);
		}

		/* Walk execution stack only if fiber is suspended via Fiber::suspend() (YIELD).
		 * If fiber is running or awaiting a child, its stack is active. */
		zend_execute_data *ex = ZEND_ASYNC_COROUTINE_GET_EXECUTE_DATA(fiber->coroutine);
		if (ex != NULL && ZEND_COROUTINE_IS_YIELD(fiber->coroutine)) {
			HashTable *lastSymTable = NULL;
			/* coroutine_entry_point() links stack_bottom to the caller's frames
			 * for backtraces; those frames belong to the caller, and the main
			 * script's symbol table must not reach the scan as the fiber's. */
			for (; ex; ex = ex == fiber->stack_bottom ? NULL : ex->prev_execute_data) {
				HashTable *symTable;
				if (ZEND_CALL_INFO(ex) & ZEND_CALL_GENERATOR) {
					zend_generator *generator = (zend_generator *) ex->return_value;
					if (!(generator->flags & ZEND_GENERATOR_CURRENTLY_RUNNING)) {
						continue;
					}
					symTable = zend_generator_frame_gc(buf, generator);
				} else {
					symTable = zend_unfinished_execution_gc_ex(
						ex, ex->func && ZEND_USER_CODE(ex->func->type) ? ex->call : NULL, buf, false);
				}
				if (symTable) {
					if (lastSymTable && lastSymTable == symTable) {
						continue;
					}
					if (lastSymTable) {
						zval *val;
						ZEND_HASH_FOREACH_VAL(lastSymTable, val) {
							if (EXPECTED(Z_TYPE_P(val) == IS_INDIRECT)) {
								val = Z_INDIRECT_P(val);
							}
							zend_get_gc_buffer_add_zval(buf, val);
						} ZEND_HASH_FOREACH_END();
					}
					lastSymTable = symTable;
				}
			}
			zend_get_gc_buffer_use(buf, table, num);
			return lastSymTable;
		}

		zend_get_gc_buffer_use(buf, table, num);
		return NULL;
	}

	/* Non-coroutine path: add fci and result to GC */
	zend_fiber_get_gc_callable(fiber, buf);
	zend_get_gc_buffer_add_zval(buf, &fiber->result);

	if (fiber->context.status != ZEND_FIBER_STATUS_SUSPENDED || fiber->caller != NULL) {
		zend_get_gc_buffer_use(buf, table, num);
		return NULL;
	}

	HashTable *lastSymTable = NULL;
	zend_execute_data *ex = fiber->execute_data;
	for (; ex; ex = ex->prev_execute_data) {
		HashTable *symTable;
		if (ZEND_CALL_INFO(ex) & ZEND_CALL_GENERATOR) {
			/* The generator object is stored in ex->return_value */
			zend_generator *generator = (zend_generator*)ex->return_value;
			/* There are two cases to consider:
			 * - If the generator is currently running, the Generator's GC
			 *   handler will ignore it because it is not collectable. However,
			 *   in this context the generator is suspended in Fiber::suspend()
			 *   and may be collectable, so we can inspect it.
			 * - If the generator is not running, the Generator's GC handler
			 *   will inspect it. In this case we have to skip the frame.
			 */
			if (!(generator->flags & ZEND_GENERATOR_CURRENTLY_RUNNING)) {
				continue;
			}
			symTable = zend_generator_frame_gc(buf, generator);
		} else {
			symTable = zend_unfinished_execution_gc_ex(ex, ex->func && ZEND_USER_CODE(ex->func->type) ? ex->call : NULL, buf, false);
		}
		if (symTable) {
			/*
			 * Skip if this is the same symbol_table as previous frame (include shares symbol_table)
			 * Include operators inherit the symbol_table,
			 * which causes the same zval to be registered twice in the garbage collector.
			 * This leads to a double ZVAL_DELREF attempt.
			*/
			if (lastSymTable && lastSymTable == symTable) {
				continue;
			}

			if (lastSymTable) {
				zval *val;
				ZEND_HASH_FOREACH_VAL(lastSymTable, val) {
					if (EXPECTED(Z_TYPE_P(val) == IS_INDIRECT)) {
						val = Z_INDIRECT_P(val);
					}
					zend_get_gc_buffer_add_zval(buf, val);
				} ZEND_HASH_FOREACH_END();
			}
			lastSymTable = symTable;
		}
	}

	zend_get_gc_buffer_use(buf, table, num);

	return lastSymTable;
}

ZEND_METHOD(Fiber, __construct)
{
	zend_fcall_info fci;
	zend_fcall_info_cache fcc;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_FUNC(fci, fcc)
	ZEND_PARSE_PARAMETERS_END();

	zend_fiber *fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine != NULL)) {
		if (UNEXPECTED(fiber->fcall != NULL || ZEND_COROUTINE_IS_STARTED(fiber->coroutine))) {
			zend_throw_error(zend_ce_fiber_error, "Cannot call constructor twice");
			RETURN_THROWS();
		}
	} else if (UNEXPECTED(fiber->context.status != ZEND_FIBER_STATUS_INIT || Z_TYPE(fiber->fci.function_name) != IS_UNDEF)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot call constructor twice");
		RETURN_THROWS();
	}

	if (EXPECTED(fiber->coroutine != NULL)) {
		/* Coroutine path: allocate fcall and store in fiber */
		fiber->fcall = ecalloc(1, sizeof(zend_fcall_t));
		fiber->fcall->fci = fci;
		fiber->fcall->fci_cache = fcc;

		/* Keep a reference to closures or callable objects */
		Z_TRY_ADDREF(fiber->fcall->fci.function_name);

		/* zend_fcall_t does not hold fci.object, the caller's $this for
		 * [A::class, 'm'] or "A::m"; the fiber holds it until the call returns. */
		if (fci.object != NULL) {
			fiber->fci.object = fci.object;
			GC_ADDREF(fci.object);
		}
	} else {
		/* Non-coroutine path: store directly in fiber */
		fiber->fci = fci;
		fiber->fci_cache = fcc;

		zend_fiber_addref_callable(fiber);
	}
}

/* Coroutine path of Fiber::start(). */
static zend_result zend_fiber_start_coroutine(zend_fiber *fiber, zval *params, uint32_t param_count,
		HashTable *named_params, zval *return_value)
{
	zend_coroutine_t *coroutine = fiber->coroutine;

	/* The coroutine takes the callable at the start, before it gets to run. */
	if (UNEXPECTED(ZEND_COROUTINE_IS_STARTED(coroutine) || coroutine->fcall != NULL)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot start a fiber that has already been started");
		return FAILURE;
	}

	/* The scheduler ends such a coroutine without running it: nobody would wake the caller. */
	if (UNEXPECTED(ZEND_COROUTINE_IS_CANCELLED(coroutine) || ZEND_COROUTINE_IS_FINISHED(coroutine))) {
		zend_throw_error(zend_ce_fiber_error, "Cannot start a fiber that has been cancelled");
		return FAILURE;
	}

	if (UNEXPECTED(zend_fiber_switch_blocked())) {
		zend_throw_error(zend_ce_fiber_error, "Cannot switch fibers in current execution context");
		return FAILURE;
	}

	/* A shutdown function or a destructor may run outside any coroutine. */
	if (UNEXPECTED(ZEND_ASYNC_CURRENT_COROUTINE == NULL)) {
		ZEND_ASYNC_SCHEDULER_LAUNCH();

		if (UNEXPECTED(EG(exception))) {
			return FAILURE;
		}
	}

	ZEND_ASSERT(fiber->fcall != NULL && "Fiber fcall must exist after constructor");

	/* The arguments live in the frame of Fiber::start(), which the coroutine may outlive. */
	if (param_count > 0) {
		zval *heap_params = emalloc(sizeof(zval) * param_count);

		for (uint32_t i = 0; i < param_count; i++) {
			ZVAL_COPY(&heap_params[i], &params[i]);
		}

		fiber->fcall->fci.params = heap_params;
		fiber->fcall->fci.param_count = param_count;
	}

	if (named_params != NULL) {
		GC_ADDREF(named_params);
		fiber->fcall->fci.named_params = named_params;
	}

	/* Transfer fcall ownership to coroutine.
	 * Coroutine dispose calls zend_fcall_release(). */
	coroutine->fcall = fiber->fcall;
	fiber->fcall = NULL;

	if (!ZEND_ASYNC_ENQUEUE_COROUTINE(coroutine)) {
		return FAILURE;
	}

	/* Coroutine refcount lifecycle:
	 *   - After construction: refcount=1, the fiber owns it.
	 *   - The queue has a reference of its own: start() hands it the fiber's
	 *     and takes a new one here; the cancellation of a fiber that was not
	 *     started adds one (async_coroutine_cancel()).
	 *   - The fiber's keeps the coroutine alive so that getReturn(),
	 *     isTerminated() etc. can access it after the coroutine finishes.
	 *   - Released in zend_fiber_object_destroy() via ZEND_ASYNC_EVENT_RELEASE. */
	ZEND_ASYNC_EVENT_ADD_REF(&coroutine->event);

	return zend_fiber_await(fiber, return_value);
}

ZEND_METHOD(Fiber, start)
{
	zend_fiber *fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);
	zval *params;
	uint32_t param_count;
	HashTable *named_params;

	ZEND_PARSE_PARAMETERS_START(0, -1)
		Z_PARAM_VARIADIC_WITH_NAMED(params, param_count, named_params);
	ZEND_PARSE_PARAMETERS_END();

	if (EXPECTED(fiber->coroutine != NULL)) {
		if (UNEXPECTED(zend_fiber_start_coroutine(
				fiber, params, param_count, named_params, return_value) == FAILURE)) {
			RETURN_THROWS();
		}

		return;
	}

	fiber->fci.params = params;
	fiber->fci.param_count = param_count;
	fiber->fci.named_params = named_params;

	if (UNEXPECTED(zend_fiber_switch_blocked())) {
		zend_throw_error(zend_ce_fiber_error, "Cannot switch fibers in current execution context");
		RETURN_THROWS();
	}

	if (fiber->context.status != ZEND_FIBER_STATUS_INIT) {
		zend_throw_error(zend_ce_fiber_error, "Cannot start a fiber that has already been started");
		RETURN_THROWS();
	}

	if (zend_fiber_init_context(&fiber->context, zend_ce_fiber, zend_fiber_execute, EG(fiber_stack_size)) == FAILURE) {
		RETURN_THROWS();
	}

	fiber->previous = &fiber->context;

	zend_fiber_transfer transfer = zend_fiber_resume_internal(fiber, NULL, false);

	zend_fiber_delegate_transfer_result(&transfer, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

ZEND_METHOD(Fiber, suspend)
{
	zval *value = NULL;

	ZEND_PARSE_PARAMETERS_START(0, 1)
		Z_PARAM_OPTIONAL
		Z_PARAM_ZVAL(value);
	ZEND_PARSE_PARAMETERS_END();

	zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	if (EXPECTED(coroutine && !EG(active_fiber))) {
		if (UNEXPECTED(!ZEND_COROUTINE_IS_FIBER(coroutine))) {
			zend_throw_error(zend_ce_fiber_error, "Cannot suspend outside of a fiber");
			RETURN_THROWS();
		}

		if (UNEXPECTED(zend_fiber_switch_blocked())) {
			zend_throw_error(zend_ce_fiber_error, "Cannot switch fibers in current execution context");
			RETURN_THROWS();
		}

		// If fiber was destroyed (coroutine cancelled due to fiber object destruction)
		if (UNEXPECTED(coroutine->extended_data == NULL || ZEND_COROUTINE_IS_CANCELLED(coroutine))) {
			zend_throw_error(zend_ce_fiber_error, "Cannot suspend in a force-closed fiber");
			RETURN_THROWS();
		}

		zend_fiber_yield(coroutine->extended_data, value, return_value);
		return;
	}

	zend_fiber *fiber = EG(active_fiber);

	if (UNEXPECTED(!fiber)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot suspend outside of a fiber");
		RETURN_THROWS();
	}

	if (UNEXPECTED(fiber->flags & ZEND_FIBER_FLAG_DESTROYED)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot suspend in a force-closed fiber");
		RETURN_THROWS();
	}

	if (UNEXPECTED(zend_fiber_switch_blocked())) {
		zend_throw_error(zend_ce_fiber_error, "Cannot switch fibers in current execution context");
		RETURN_THROWS();
	}

	ZEND_ASSERT(fiber->context.status == ZEND_FIBER_STATUS_RUNNING || fiber->context.status == ZEND_FIBER_STATUS_SUSPENDED);

	fiber->stack_bottom->prev_execute_data = NULL;

	zend_fiber_transfer transfer = zend_fiber_suspend_internal(fiber, value);

	zend_fiber_delegate_transfer_result(&transfer, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

ZEND_METHOD(Fiber, resume)
{
	zend_fiber *fiber;
	zval *value = NULL;

	ZEND_PARSE_PARAMETERS_START(0, 1)
		Z_PARAM_OPTIONAL
		Z_PARAM_ZVAL(value);
	ZEND_PARSE_PARAMETERS_END();

	if (UNEXPECTED(zend_fiber_switch_blocked())) {
		zend_throw_error(zend_ce_fiber_error, "Cannot switch fibers in current execution context");
		RETURN_THROWS();
	}

	fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine)) {
		zend_fiber_resume_coroutine(fiber, value, /* exception */ NULL, return_value);
		return;
	}

	if (UNEXPECTED(fiber->context.status != ZEND_FIBER_STATUS_SUSPENDED || fiber->caller != NULL)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot resume a fiber that is not suspended");
		RETURN_THROWS();
	}

	fiber->stack_bottom->prev_execute_data = EG(current_execute_data);

	zend_fiber_transfer transfer = zend_fiber_resume_internal(fiber, value, false);

	zend_fiber_delegate_transfer_result(&transfer, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

ZEND_METHOD(Fiber, throw)
{
	zend_fiber *fiber;
	zval *exception;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_OBJECT_OF_CLASS(exception, zend_ce_throwable)
	ZEND_PARSE_PARAMETERS_END();

	if (UNEXPECTED(zend_fiber_switch_blocked())) {
		zend_throw_error(zend_ce_fiber_error, "Cannot switch fibers in current execution context");
		RETURN_THROWS();
	}

	fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine)) {
		zend_fiber_resume_coroutine(fiber, /* value */ NULL, exception, return_value);
		return;
	}

	if (UNEXPECTED(fiber->context.status != ZEND_FIBER_STATUS_SUSPENDED || fiber->caller != NULL)) {
		zend_throw_error(zend_ce_fiber_error, "Cannot resume a fiber that is not suspended");
		RETURN_THROWS();
	}

	fiber->stack_bottom->prev_execute_data = EG(current_execute_data);

	zend_fiber_transfer transfer = zend_fiber_resume_internal(fiber, exception, true);

	zend_fiber_delegate_transfer_result(&transfer, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

ZEND_METHOD(Fiber, isStarted)
{
	zend_fiber *fiber;

	ZEND_PARSE_PARAMETERS_NONE();

	fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine)) {
		RETURN_BOOL(ZEND_COROUTINE_IS_STARTED(fiber->coroutine));
	}

	RETURN_BOOL(fiber->context.status != ZEND_FIBER_STATUS_INIT);
}

ZEND_METHOD(Fiber, isSuspended)
{
	zend_fiber *fiber;

	ZEND_PARSE_PARAMETERS_NONE();

	fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine)) {
		RETURN_BOOL(
			ZEND_ASYNC_CURRENT_COROUTINE != fiber->coroutine
			&& ZEND_COROUTINE_IS_YIELD(fiber->coroutine)
			&& ZEND_COROUTINE_IS_STARTED(fiber->coroutine)
			&& !ZEND_COROUTINE_IS_FINISHED(fiber->coroutine)
		);
	}

	RETURN_BOOL(fiber->context.status == ZEND_FIBER_STATUS_SUSPENDED && fiber->caller == NULL);
}

ZEND_METHOD(Fiber, isRunning)
{
	zend_fiber *fiber;

	ZEND_PARSE_PARAMETERS_NONE();

	fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine)) {
		RETURN_BOOL(
			ZEND_COROUTINE_IS_STARTED(fiber->coroutine)
			&& !ZEND_COROUTINE_IS_FINISHED(fiber->coroutine)
			&& (ZEND_ASYNC_CURRENT_COROUTINE == fiber->coroutine
				|| !ZEND_COROUTINE_IS_YIELD(fiber->coroutine))
		);
	}

	RETURN_BOOL(fiber->context.status == ZEND_FIBER_STATUS_RUNNING || fiber->caller != NULL);
}

ZEND_METHOD(Fiber, isTerminated)
{
	zend_fiber *fiber;

	ZEND_PARSE_PARAMETERS_NONE();

	fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine)) {
		RETURN_BOOL(ZEND_COROUTINE_IS_FINISHED(fiber->coroutine));
	}

	RETURN_BOOL(fiber->context.status == ZEND_FIBER_STATUS_DEAD);
}

ZEND_METHOD(Fiber, getReturn)
{
	zend_fiber *fiber;
	const char *message;

	ZEND_PARSE_PARAMETERS_NONE();

	fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (EXPECTED(fiber->coroutine)) {
		if (!ZEND_COROUTINE_IS_STARTED(fiber->coroutine)) {
			message = "The fiber has not been started";
		} else if (ZEND_COROUTINE_IS_FINISHED(fiber->coroutine)) {
			if (fiber->flags & ZEND_FIBER_FLAG_THREW) {
				message = "The fiber threw an exception";
			} else if (fiber->flags & ZEND_FIBER_FLAG_BAILOUT) {
				message = "The fiber exited with a fatal error";
			} else {
				/* Result is stored in coroutine->result */
				if (!Z_ISUNDEF_P(&fiber->coroutine->result)) {
					RETURN_COPY_DEREF(&fiber->coroutine->result);
				}
				RETURN_NULL();
			}
		} else {
			message = "The fiber has not returned";
		}

		zend_throw_error(zend_ce_fiber_error, "Cannot get fiber return value: %s", message);
		RETURN_THROWS();
	}

	if (fiber->context.status == ZEND_FIBER_STATUS_DEAD) {
		if (fiber->flags & ZEND_FIBER_FLAG_THREW) {
			message = "The fiber threw an exception";
		} else if (fiber->flags & ZEND_FIBER_FLAG_BAILOUT) {
			message = "The fiber exited with a fatal error";
		} else {
			RETURN_COPY_DEREF(&fiber->result);
		}
	} else if (fiber->context.status == ZEND_FIBER_STATUS_INIT) {
		message = "The fiber has not been started";
	} else {
		message = "The fiber has not returned";
	}

	zend_throw_error(zend_ce_fiber_error, "Cannot get fiber return value: %s", message);
	RETURN_THROWS();
}

ZEND_METHOD(Fiber, getCurrent)
{
	ZEND_PARSE_PARAMETERS_NONE();

	const zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;
	zend_fiber *fiber = EG(active_fiber);

	if (EXPECTED(!fiber && coroutine && ZEND_COROUTINE_IS_FIBER(coroutine))) {
		fiber = coroutine->extended_data;
	}

	if (!fiber) {
		RETURN_NULL();
	}

	RETURN_OBJ_COPY(&fiber->std);
}

ZEND_METHOD(Fiber, getCoroutine)
{
	ZEND_PARSE_PARAMETERS_NONE();

	zend_fiber *fiber = (zend_fiber *) Z_OBJ_P(ZEND_THIS);

	if (fiber->coroutine == NULL) {
		RETURN_NULL();
	}

	zend_object *coroutine_obj = ZEND_ASYNC_EVENT_TO_OBJECT(&fiber->coroutine->event);
	RETURN_OBJ_COPY(coroutine_obj);
}

ZEND_METHOD(FiberError, __construct)
{
	zend_throw_error(
		NULL,
		"The \"%pS\" class is reserved for internal use and cannot be manually instantiated",
		Z_OBJCE_P(ZEND_THIS)->name
	);
}


void zend_register_fiber_ce(void)
{
	zend_ce_fiber = register_class_Fiber();
	zend_ce_fiber->create_object = zend_fiber_object_create;
	zend_ce_fiber->default_object_handlers = &zend_fiber_handlers;

	zend_fiber_handlers = std_object_handlers;
	zend_fiber_handlers.dtor_obj = zend_fiber_object_destroy;
	zend_fiber_handlers.free_obj = zend_fiber_object_free;
	zend_fiber_handlers.get_gc = zend_fiber_object_gc;
	zend_fiber_handlers.clone_obj = NULL;

	zend_ce_fiber_error = register_class_FiberError(zend_ce_error);
	zend_ce_fiber_error->create_object = zend_ce_error->create_object;
}

void zend_fiber_init(void)
{
	zend_fiber_context *context = ecalloc(1, sizeof(zend_fiber_context));

#if defined(__SANITIZE_ADDRESS__) || defined(ZEND_FIBER_UCONTEXT)
	// Main fiber stack is only needed if ASan or ucontext is enabled.
	context->stack = emalloc(sizeof(zend_fiber_stack));

#ifdef ZEND_FIBER_UCONTEXT
	context->handle = &context->stack->ucontext;
#endif
#endif

	context->status = ZEND_FIBER_STATUS_RUNNING;

	EG(main_fiber_context) = context;
	EG(current_fiber_context) = context;
	EG(active_fiber) = NULL;

	zend_fiber_switch_blocking = 0;
}

void zend_fiber_shutdown(void)
{
#if defined(__SANITIZE_ADDRESS__) || defined(ZEND_FIBER_UCONTEXT)
	efree(EG(main_fiber_context)->stack);
#endif

	efree(EG(main_fiber_context));

	zend_fiber_switch_block();
}
