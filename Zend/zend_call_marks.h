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
   | Authors: Edmond                                                      |
   +----------------------------------------------------------------------+
*/

#ifndef ZEND_CALL_MARKS_H
#define ZEND_CALL_MARKS_H

#include "zend_globals.h"
#include "zend_globals_macros.h"

/*
 * A call that runs PHP code marks shared data to recognise itself when that code comes back to it:
 * "__get() is running for this property". The mark means nothing to another coroutine, which meets it
 * only because the code waits. EG(call_marks) lists the marks of the running coroutine, innermost first,
 * so that the scheduler can take them off while it waits.
 *
 * A mark lives on the C stack of the call that sets it. The marked data must outlive the call.
 */
typedef struct _zend_call_mark zend_call_mark;

typedef enum {
	/* The coroutine waits: hide what the call has begun. */
	ZEND_CALL_MARK_PARK,
	/* It goes on. */
	ZEND_CALL_MARK_UNPARK,
	/* A bailout: the call does not return. */
	ZEND_CALL_MARK_ABANDON
} zend_call_mark_event;

struct _zend_call_mark {
	zend_call_mark *prev;
	/* The flags that hold the mark, or NULL if `handler` does the work. */
	uint32_t *flags;
	union {
		uint32_t mask;
		void (*handler)(zend_call_mark *mark, zend_call_mark_event event);
	};
};

static zend_always_inline void zend_call_mark_set(zend_call_mark *mark, uint32_t *flags, uint32_t mask)
{
	*flags |= mask;
	mark->flags = flags;
	mark->mask = mask;
	mark->prev = EG(call_marks);
	EG(call_marks) = mark;
}

static zend_always_inline void zend_call_mark_unset(const zend_call_mark *mark)
{
	*mark->flags &= ~mark->mask;
	EG(call_marks) = mark->prev;
}

/* The mark GC_PROTECT_RECURSION() makes, for an array or object that is not immutable */
static zend_always_inline void zend_call_mark_protect(zend_call_mark *mark, zend_refcounted *ref)
{
	ZEND_ASSERT(!(GC_FLAGS(ref) & GC_IMMUTABLE));
	zend_call_mark_set(mark, &GC_TYPE_INFO(ref), GC_PROTECTED << GC_FLAGS_SHIFT);
}

/* The mark ZEND_GUARD_OR_GC_PROTECT_RECURSION() makes */
#define ZEND_CALL_MARK_GUARD_OR_GC(mark, guard, type, obj) \
	zend_call_mark_set(mark, (guard) ? (guard) : &GC_TYPE_INFO(obj), \
		(guard) ? ZEND_GUARD_RECURSION_TYPE(type) : (GC_PROTECTED << GC_FLAGS_SHIFT))

/* The mark becomes a part of a bigger structure of the call. zend_call_mark_remove() takes it off the list. */
static zend_always_inline void zend_call_mark_add(
		zend_call_mark *mark, void (*handler)(zend_call_mark *mark, zend_call_mark_event event))
{
	mark->flags = NULL;
	mark->handler = handler;
	mark->prev = EG(call_marks);
	EG(call_marks) = mark;
}

static zend_always_inline void zend_call_mark_remove(const zend_call_mark *mark)
{
	EG(call_marks) = mark->prev;
}

BEGIN_EXTERN_C()
/* Takes the marks of the running coroutine off, before another one runs. */
ZEND_API void zend_call_marks_park(void);
/* Puts them back, before the coroutine goes on. `marks` is what EG(call_marks) was. */
ZEND_API void zend_call_marks_unpark(zend_call_mark *marks);
/* Takes them off for good. */
ZEND_API void zend_call_marks_abandon(void);
/* Whether the handler of set_exception_handler() has called the running code. */
ZEND_API bool zend_is_in_user_exception_handler(void);
END_EXTERN_C()

#endif /* ZEND_CALL_MARKS_H */
