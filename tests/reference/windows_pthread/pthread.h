/* The pthreads the C reference pool uses (tests/reference/atomic_pool.c,
   kept unchanged: PROVENANCE.md), over Windows threads, for the
   x86_64-pc-windows-msvc target, which has no pthread.h (MinGW links
   winpthread instead). The build puts this folder on the reference
   conformance program's include path on that target only, so the
   reference's #include <pthread.h> finds it.

   Only what the reference calls: mutexes (an SRW lock, held exclusively),
   condition variables, and threads made, joined and compared. Every call
   returns 0 on success, as pthreads does; the attribute arguments must be
   null, as the reference passes them. */

#ifndef STXLIB_TESTS_REFERENCE_WINDOWS_PTHREAD_H
#define STXLIB_TESTS_REFERENCE_WINDOWS_PTHREAD_H

#include <stdlib.h>
#include <windows.h>

typedef struct {
    SRWLOCK lock;
} pthread_mutex_t;

typedef struct {
    CONDITION_VARIABLE condition;
} pthread_cond_t;

/* A thread: its handle (null for pthread_self's answer) and its id, which
   is what pthread_equal compares. */
typedef struct {
    HANDLE handle;
    DWORD id;
} pthread_t;

typedef int pthread_mutexattr_t;
typedef int pthread_condattr_t;
typedef int pthread_attr_t;

static inline int pthread_mutex_init(pthread_mutex_t *const mutex, const pthread_mutexattr_t *const attributes)
{
    if (attributes != NULL) return 22; /* EINVAL: no attributes here */
    InitializeSRWLock(&mutex->lock);
    return 0;
}

/* An SRW lock needs no destruction. */
static inline int pthread_mutex_destroy(pthread_mutex_t *const mutex)
{
    (void)mutex;
    return 0;
}

static inline int pthread_mutex_lock(pthread_mutex_t *const mutex)
{
    AcquireSRWLockExclusive(&mutex->lock);
    return 0;
}

static inline int pthread_mutex_unlock(pthread_mutex_t *const mutex)
{
    ReleaseSRWLockExclusive(&mutex->lock);
    return 0;
}

static inline int pthread_cond_init(pthread_cond_t *const condition, const pthread_condattr_t *const attributes)
{
    if (attributes != NULL) return 22;
    InitializeConditionVariable(&condition->condition);
    return 0;
}

static inline int pthread_cond_destroy(pthread_cond_t *const condition)
{
    (void)condition;
    return 0;
}

/* Waits with no deadline, as pthread_cond_wait; a spurious return is the
   caller's loop's to handle, as with pthreads. */
static inline int pthread_cond_wait(pthread_cond_t *const condition, pthread_mutex_t *const mutex)
{
    return SleepConditionVariableSRW(&condition->condition, &mutex->lock, INFINITE, 0) ? 0 : 22;
}

static inline int pthread_cond_signal(pthread_cond_t *const condition)
{
    WakeConditionVariable(&condition->condition);
    return 0;
}

static inline int pthread_cond_broadcast(pthread_cond_t *const condition)
{
    WakeAllConditionVariable(&condition->condition);
    return 0;
}

/* The routine and its argument, carried to the new thread. */
typedef struct {
    void *(*routine)(void *);
    void *argument;
} stxlib_reference_thread_start;

static DWORD WINAPI stxlib_reference_thread_entry(void *const context)
{
    stxlib_reference_thread_start start = *(stxlib_reference_thread_start *)context;
    free(context);
    (void)start.routine(start.argument);
    return 0;
}

static inline int pthread_create(pthread_t *const thread, const pthread_attr_t *const attributes,
                                 void *(*const routine)(void *), void *const argument)
{
    if (attributes != NULL) return 22;
    stxlib_reference_thread_start *const start = malloc(sizeof *start);
    if (start == NULL) return 11; /* EAGAIN */
    start->routine = routine;
    start->argument = argument;
    DWORD id = 0;
    const HANDLE handle = CreateThread(NULL, 0, &stxlib_reference_thread_entry, start, 0, &id);
    if (handle == NULL) {
        free(start);
        return 11;
    }
    thread->handle = handle;
    thread->id = id;
    return 0;
}

/* The routine's result is not kept: the reference passes no place for it. */
static inline int pthread_join(const pthread_t thread, void **const result)
{
    if (result != NULL) *result = NULL;
    if (WaitForSingleObject(thread.handle, INFINITE) != WAIT_OBJECT_0) return 22;
    (void)CloseHandle(thread.handle);
    return 0;
}

static inline pthread_t pthread_self(void)
{
    pthread_t self;
    self.handle = NULL;
    self.id = GetCurrentThreadId();
    return self;
}

static inline int pthread_equal(const pthread_t left, const pthread_t right)
{
    return left.id == right.id;
}

#endif
