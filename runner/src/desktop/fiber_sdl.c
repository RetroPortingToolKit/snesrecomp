/* SDL2 console hosts lack ucontext. Only one task runs at a time.
 * Each parked worker owns its stack until DeleteFiber joins it. */
#include "fiber_compat.h"
#include <SDL.h>
#include <setjmp.h>
#include <stdlib.h>
#include <stdbool.h>

typedef struct ConsoleFiber {
    SDL_Thread *worker;
    SDL_sem *wake;
    FiberProc entry;
    void *param;
    size_t stack_size;
    jmp_buf finish;
    bool retiring;
} ConsoleFiber;

static ConsoleFiber *current;

static void post(ConsoleFiber *f) {
    if (SDL_SemPost(f->wake) != 0) abort();
}

static void wait_for_turn(ConsoleFiber *f) {
    if (SDL_SemWait(f->wake) != 0) abort();
    if (f->retiring) longjmp(f->finish, 1);
}

static int SDLCALL run_task(void *arg) {
    ConsoleFiber *f = arg;
    /* The retirement jump stays entirely on this worker thread. */
    if (setjmp(f->finish)) return 0;
    wait_for_turn(f);
    f->entry(f->param);
    abort(); /* Game tasks yield to their scheduler instead of returning. */
}

static ConsoleFiber *new_fiber(void *param) {
    ConsoleFiber *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->wake = SDL_CreateSemaphore(0);
    if (!f->wake) {
        free(f);
        return NULL;
    }
    f->param = param;
    return f;
}

void *ConvertThreadToFiber(void *param) {
    if (!current) current = new_fiber(param);
    return current;
}

void *CreateFiber(size_t stack_size, FiberProc entry, void *param) {
    if (!entry) return NULL;
    ConsoleFiber *f = new_fiber(param);
    if (!f) return NULL;
    f->entry = entry;
    f->stack_size = stack_size;
    return f;
}

void SwitchToFiber(void *fiber) {
    ConsoleFiber *target = fiber, *self = current;
    if (!target || target == self) return;
    if (!self) abort();
    if (target->entry && !target->worker) {
        target->worker = SDL_CreateThreadWithStackSize(
            run_task, "snes-task", target->stack_size, target);
        if (!target->worker) abort();
    }
    current = target;
    post(target);
    wait_for_turn(self);
}

void DeleteFiber(void *fiber) {
    ConsoleFiber *f = fiber;
    if (!f) return;
    if (f == current || !f->entry) abort();
    if (f->worker) {
        f->retiring = true;
        post(f);
        SDL_WaitThread(f->worker, NULL);
    }
    SDL_DestroySemaphore(f->wake);
    free(f);
}

unsigned long GetLastError(void) { return 0; }

/* A thread stack cannot be restored as a portable execution snapshot. */
int FiberSnapshotSupported(void) { return 0; }
size_t FiberSnapshotBound(void *f) { (void)f; return 0; }
size_t FiberSnapshotSave(void *f, void *out, size_t n) {
    (void)f; (void)out; (void)n; return 0;
}
int FiberSnapshotLoad(void *f, const void *in, size_t n) {
    (void)f; (void)in; (void)n; return 0;
}
