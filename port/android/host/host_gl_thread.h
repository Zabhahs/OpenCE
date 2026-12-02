/*
HOST_GL_THREAD.H

The queue of OpenGL ES calls between the guest's thread and the host's GL
thread (host_gl_thread.c), for its generated entry points
(tools/android_gl_thread.py) and the host's own GL helpers (host_gl.c,
host_sdl.c).
*/

#ifndef __HALO_ANDROID_HOST_GL_THREAD_H
#define __HALO_ANDROID_HOST_GL_THREAD_H

#include <stddef.h>
#include <stdint.h>

/* an argument in the queue: an integer of any type GL has (the pointer-sized
ones too), a float, or a buffer offset passed as a pointer */
union host_gl_slot
{
	intptr_t i;
	float f;
	const void *p;
};

/* the operations below this are host_gl_thread.c's own */
#define HOST_GL_OPERATION_GENERATED 32
#define HOST_GL_OPERATION_COUNT 256

/* 1 if the GL thread is in use (display.gl_thread): set before the guest
image is loaded, and not changed after */
int host_gl_threaded(void);
void host_gl_thread_enable(int enabled);

/* Room for one call of an operation with this many arguments, which the
caller fills and then commits; the thread runs calls in the order they were
committed. Only one thread queues calls at a time: the one that would have
the context without the GL thread. */
union host_gl_slot *host_gl_queue_reserve(unsigned int operation, unsigned int slots);
void host_gl_queue_commit(void);
/* the same with bytes copied in after the arguments */
union host_gl_slot *host_gl_queue_reserve_bytes(unsigned int operation, unsigned int slots, const void *bytes,
	size_t size);
/* the most bytes a queued call carries; more are passed by a call waited for */
#define HOST_GL_QUEUE_BYTES (1024 * 1024)

/* has the GL thread run function(context) after everything queued, and
waits for it */
void host_gl_thread_call(void (*function)(void *), void *context);

/* what the thread runs for a queued operation */
void host_gl_thread_register(unsigned int operation, void (*run)(const union host_gl_slot *arguments));

/* generated (tools/android_gl_thread.py): the guest's entry point for a GL
function and the driver's own, or NULL; and its operations' registration */
void *host_gl_thread_entry(const char *name, void *real);
void host_gl_thread_register_generated(void);

/* queues the swap of the window (an SDL_Window), and waits while a whole
frame is still queued behind the one the thread is drawing */
void host_gl_thread_swap(void *window);
/* 1 on the GL thread itself */
int host_gl_thread_current(void);

#endif
