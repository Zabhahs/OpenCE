/*
HOST_GL_THREAD.C

The GPU driver on a thread of its own (display.gl_thread).

A frame of the game is a few thousand OpenGL ES calls, and on the devices
this is for the driver's side of them is a third or more of the game
thread's time (36% of it on a Hisense Fire TV's Mali-G52, measured with
simpleperf), on a processor whose other cores idle. With the GL thread the
guest's calls only write their arguments into a queue, and this thread,
which has the context, makes them: the driver's work moves to another core
and runs while the game's thread goes on with the frame.

- A call that returns nothing and passes no memory is queued and returns at
  once (tools/android_gl_thread.py generates these from the renderer's list).
- A call that passes data the host knows the size of (uniforms, the frame's
  vertices and indices, lists of names) is queued with a copy of the data,
  so the guest may change its memory straight after, as it does.
- Any other call (one that returns something, reads something back, or
  uploads a texture from the guest's memory) is made by the thread while
  the caller waits for it: it sees the guest's memory as it is at the call,
  as without the thread. The caller waits for everything queued before the
  call as well, so a frame in play must have none: the renderer's one read
  of every frame, the visibility tests' counts, is queued and collected at
  a later present (host_gl.c's host_gl_read_buffer_later). What is left
  makes or fills GL objects (textures, programs, render targets), and the
  log's PERF line counts each (waits gl_call, host_perf.c).
- A present is queued too. The game's thread then waits only while a whole
  earlier frame is still queued, so it is never more than a frame ahead.

The thread is also the one that pumps SDL's events, between calls and after
each present: SDL's Android side keeps and restores the context of the
thread that pumps when the app is paused and resumed, which has to be the
thread that has it. The guest takes its events from SDL's queue without
pumping (host_sdl.c).

Only one thread queues calls: the guest's that would have the context
without this. The queue is a ring of slots; a call is a slot with its
operation and length, then its arguments.
*/

#include "host.h"
#include "host_gl_thread.h"
#include "host_perf.h"

#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <SDL3/SDL.h>
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define QUEUE_SLOTS (1u << 21)
#define QUEUE_MASK (QUEUE_SLOTS - 1)
#define OPERATION_BITS 12
#define OPERATION_MASK ((1u << OPERATION_BITS) - 1)
/* how long the thread looks for the next call before it sleeps, and how
long it sleeps at most before it pumps events again */
#define SPIN_ROUNDS 2000
#define IDLE_MILLISECONDS 4

enum
{
	_operation_skip,
	_operation_call,
	_operation_swap,
	_operation_buffer_data,
	_operation_buffer_sub_data,
	_operation_uniform4fv,
	_operation_uniform1iv,
	_operation_attribute4fv,
	_operation_sampler_parameterfv,
	_operation_tex_parameterfv,
	_operation_tex_parameteriv,
	_operation_draw_buffers,
	_operation_invalidate_framebuffer,
	_operation_delete,
	_operation_tex_image2d,
	_operation_tex_image3d,
	NUMBER_OF_OWN_OPERATIONS
};

/* (host_gl.c's helpers have the four operations below the generated ones) */
_Static_assert(NUMBER_OF_OWN_OPERATIONS <= HOST_GL_OPERATION_GENERATED - 4, "the generated operations start too low");
void host_gl_helpers_register(void);

static int threaded;
static int started;
static pthread_t thread;
static union host_gl_slot *queue;
/* the producer's own count of slots written; queue_written is what the
thread may read up to, and queue_read what it has run */
static uint32_t queue_write;
static uint32_t queue_pending;
static volatile uint32_t queue_written;
static volatile uint32_t queue_read;
static volatile int thread_sleeping;
static volatile int swaps_queued;
static volatile int swaps_done;
static void (*runners[HOST_GL_OPERATION_COUNT])(const union host_gl_slot *arguments);

int host_gl_threaded(void)
{
	return threaded;
}

void host_gl_thread_enable(int enabled)
{
	threaded = enabled;
}

int host_gl_thread_current(void)
{
	return started && pthread_equal(pthread_self(), thread);
}

/* ---------- waiting */

static void futex_wait(volatile int *address, int value, int milliseconds)
{
	struct timespec timeout;

	timeout.tv_sec = milliseconds / 1000;
	timeout.tv_nsec = (milliseconds % 1000) * 1000000L;
	syscall(SYS_futex, address, FUTEX_WAIT_PRIVATE, value, milliseconds >= 0 ? &timeout : NULL, NULL, 0);
}

static void futex_wake(volatile int *address)
{
	syscall(SYS_futex, address, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

static inline void relax(void)
{
#if defined(__arm__) || defined(__aarch64__)
	__asm__ volatile("yield");
#endif
}

/* ---------- the thread */

static void pump_events(void)
{
	static uint64_t last;
	uint64_t now = SDL_GetTicksNS();

	if (now - last < 2000000ull)
		return;
	last = now;
	/* (while the app is paused this does not return: SDL waits here for
	the resume, having let go of the surface, and the game's thread waits
	at its next present) */
	SDL_PumpEvents();
}

static void *gl_thread(void *unused)
{
	uint32_t read = 0;

	(void)unused;
	host_perf_thread(HOST_PERF_ROLE_GL);
	for (;;)
	{
		uint32_t written = __atomic_load_n(&queue_written, __ATOMIC_ACQUIRE);

		if (read == written)
		{
			int round;

			for (round = 0; round < SPIN_ROUNDS && read == written; round++)
			{
				relax();
				written = __atomic_load_n(&queue_written, __ATOMIC_ACQUIRE);
			}
			if (read == written)
			{
				pump_events();
				__atomic_store_n(&thread_sleeping, 1, __ATOMIC_SEQ_CST);
				if (read == __atomic_load_n(&queue_written, __ATOMIC_SEQ_CST))
					futex_wait(&thread_sleeping, 1, IDLE_MILLISECONDS);
				__atomic_store_n(&thread_sleeping, 0, __ATOMIC_SEQ_CST);
				continue;
			}
		}
		while (read != written)
		{
			const union host_gl_slot *call = &queue[read & QUEUE_MASK];
			uint32_t header = (uint32_t)call->i;

			runners[header & OPERATION_MASK](call + 1);
			read += (header >> OPERATION_BITS) + 1;
			__atomic_store_n(&queue_read, read, __ATOMIC_RELEASE);
		}
	}
	return NULL;
}

static void run_skip(const union host_gl_slot *arguments)
{
	(void)arguments;
}

static void register_own(void);

static void start(void)
{
	pthread_attr_t attributes;
	unsigned int operation;

	queue = mmap(NULL, (size_t)QUEUE_SLOTS * sizeof(queue[0]), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (queue == MAP_FAILED)
		host_fatal("cannot allocate the GL thread's queue");
	for (operation = 0; operation < HOST_GL_OPERATION_COUNT; operation++)
		runners[operation] = run_skip;
	register_own();
	host_gl_helpers_register();
	host_gl_thread_register_generated();
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, 2 * 1024 * 1024);
	if (pthread_create(&thread, &attributes, gl_thread, NULL) != 0)
		host_fatal("cannot start the GL thread");
	pthread_attr_destroy(&attributes);
	started = 1;
	host_logf(HOST_LOG_INFO, "GL thread: started");
}

void host_gl_thread_register(unsigned int operation, void (*run)(const union host_gl_slot *arguments))
{
	if (operation < HOST_GL_OPERATION_COUNT)
		runners[operation] = run;
}

/* ---------- queueing */

static void wake_thread(void)
{
	if (__atomic_load_n(&thread_sleeping, __ATOMIC_SEQ_CST))
		futex_wake(&thread_sleeping);
}

static void wait_for_room(uint32_t slots)
{
	uint64_t since = 0;

	while (QUEUE_SLOTS - (queue_write - __atomic_load_n(&queue_read, __ATOMIC_ACQUIRE)) < slots)
	{
		if (!since)
			since = host_perf_now();
		wake_thread();
		sched_yield();
	}
	if (since)
		host_perf_waited(HOST_PERF_WAIT_GL_QUEUE, host_perf_now() - since);
}

union host_gl_slot *host_gl_queue_reserve(unsigned int operation, unsigned int slots)
{
	uint32_t need = slots + 1, position;

	if (!started)
		start();
	position = queue_write & QUEUE_MASK;
	if (position + need > QUEUE_SLOTS)
	{
		/* (calls do not wrap: the rest of the ring is skipped) */
		uint32_t skip = QUEUE_SLOTS - position;

		wait_for_room(skip + need);
		queue[position].i = (intptr_t)(_operation_skip | ((skip - 1) << OPERATION_BITS));
		queue_write += skip;
		position = 0;
	}
	else
	{
		wait_for_room(need);
	}
	queue[position].i = (intptr_t)(operation | (slots << OPERATION_BITS));
	queue_pending = need;
	return &queue[position + 1];
}

union host_gl_slot *host_gl_queue_reserve_bytes(unsigned int operation, unsigned int slots, const void *bytes, size_t size)
{
	union host_gl_slot *call = host_gl_queue_reserve(operation,
		slots + (unsigned int)((size + sizeof(queue[0]) - 1) / sizeof(queue[0])));

	if (size)
		memcpy(call + slots, bytes, size);
	return call;
}

void host_gl_queue_commit(void)
{
	queue_write += queue_pending;
	queue_pending = 0;
	__atomic_store_n(&queue_written, queue_write, __ATOMIC_SEQ_CST);
	wake_thread();
}

/* ---------- calls waited for */

struct waited_call
{
	void (*function)(void *context);
	void *context;
	volatile int done;
};

static void run_call(const union host_gl_slot *arguments)
{
	struct waited_call *call = (struct waited_call *)arguments[0].p;

	call->function(call->context);
	__atomic_store_n(&call->done, 1, __ATOMIC_SEQ_CST);
	futex_wake(&call->done);
}

void host_gl_thread_call(void (*function)(void *), void *context)
{
	struct waited_call call;
	union host_gl_slot *slots;
	uint64_t since;
	int round;

	if (host_gl_thread_current())
	{
		function(context);
		return;
	}
	call.function = function;
	call.context = context;
	call.done = 0;
	/* (the whole of the wait is counted, the spinning too) */
	since = host_perf_stats() ? host_perf_now() : 0;
	slots = host_gl_queue_reserve(_operation_call, 1);
	slots[0].p = &call;
	host_gl_queue_commit();
	for (round = 0; round < SPIN_ROUNDS && !__atomic_load_n(&call.done, __ATOMIC_ACQUIRE); round++)
		relax();
	while (!__atomic_load_n(&call.done, __ATOMIC_SEQ_CST))
		futex_wait(&call.done, 0, -1);
	if (since)
		host_perf_waited(HOST_PERF_WAIT_GL_CALL, host_perf_now() - since);
}

/* ---------- presents */

static void run_swap(const union host_gl_slot *arguments)
{
	SDL_GL_SwapWindow((SDL_Window *)arguments[0].p);
	/* (the game's thread, if it waits for this frame, goes on before the
	events are pumped: while the app is paused the pump does not return, and
	the game's thread then stops at its next present but one) */
	__atomic_fetch_add(&swaps_done, 1, __ATOMIC_SEQ_CST);
	futex_wake(&swaps_done);
	host_perf_presented();
	pump_events();
}

void host_gl_thread_swap(void *window)
{
	union host_gl_slot *slots = host_gl_queue_reserve(_operation_swap, 1);
	int queued, done;
	uint64_t since = 0;

	slots[0].p = window;
	host_gl_queue_commit();
	queued = __atomic_add_fetch(&swaps_queued, 1, __ATOMIC_SEQ_CST);
	while (queued - (done = __atomic_load_n(&swaps_done, __ATOMIC_SEQ_CST)) > 1)
	{
		if (!since && host_perf_stats())
			since = host_perf_now();
		futex_wait(&swaps_done, done, 100);
	}
	if (since)
		host_perf_waited(HOST_PERF_WAIT_GL_FRAME, host_perf_now() - since);
}

/* ---------- calls queued with their data

Each has the driver's signature (the generated table gives it to the guest
in the function's place). Data past HOST_GL_QUEUE_BYTES is passed by a call
waited for instead. */

struct buffer_call
{
	GLenum target;
	GLintptr offset;
	GLsizeiptr size;
	const void *data;
	GLenum usage;
};

static void call_buffer_data(void *context)
{
	struct buffer_call *call = context;

	glBufferData(call->target, call->size, call->data, call->usage);
}

static void call_buffer_sub_data(void *context)
{
	struct buffer_call *call = context;

	glBufferSubData(call->target, call->offset, call->size, call->data);
}

static void run_buffer_data(const union host_gl_slot *a)
{
	glBufferData((GLenum)a[0].i, (GLsizeiptr)a[1].i, a[3].i ? (const void *)(a + 4) : NULL, (GLenum)a[2].i);
}

void GL_APIENTRY host_gl_threaded_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
	union host_gl_slot *slots;

	if (data && size > HOST_GL_QUEUE_BYTES)
	{
		struct buffer_call call = { target, 0, size, data, usage };

		host_gl_thread_call(call_buffer_data, &call);
		return;
	}
	slots = host_gl_queue_reserve_bytes(_operation_buffer_data, 4, data, data && size > 0 ? (size_t)size : 0);
	slots[0].i = (intptr_t)target;
	slots[1].i = (intptr_t)size;
	slots[2].i = (intptr_t)usage;
	slots[3].i = data != NULL;
	host_gl_queue_commit();
}

static void run_buffer_sub_data(const union host_gl_slot *a)
{
	glBufferSubData((GLenum)a[0].i, (GLintptr)a[1].i, (GLsizeiptr)a[2].i, (const void *)(a + 3));
}

void GL_APIENTRY host_gl_threaded_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
	union host_gl_slot *slots;

	if (!data || size <= 0)
		return;
	if (size > HOST_GL_QUEUE_BYTES)
	{
		struct buffer_call call = { target, offset, size, data, 0 };

		host_gl_thread_call(call_buffer_sub_data, &call);
		return;
	}
	slots = host_gl_queue_reserve_bytes(_operation_buffer_sub_data, 3, data, (size_t)size);
	slots[0].i = (intptr_t)target;
	slots[1].i = (intptr_t)offset;
	slots[2].i = (intptr_t)size;
	host_gl_queue_commit();
}

static void run_uniform4fv(const union host_gl_slot *a)
{
	glUniform4fv((GLint)a[0].i, (GLsizei)a[1].i, (const GLfloat *)(a + 2));
}

void GL_APIENTRY host_gl_threaded_glUniform4fv(GLint location, GLsizei count, const GLfloat *value)
{
	union host_gl_slot *slots;

	if (count <= 0 || !value)
		return;
	slots = host_gl_queue_reserve_bytes(_operation_uniform4fv, 2, value, (size_t)count * 4 * sizeof(GLfloat));
	slots[0].i = (intptr_t)location;
	slots[1].i = (intptr_t)count;
	host_gl_queue_commit();
}

static void run_uniform1iv(const union host_gl_slot *a)
{
	glUniform1iv((GLint)a[0].i, (GLsizei)a[1].i, (const GLint *)(a + 2));
}

void GL_APIENTRY host_gl_threaded_glUniform1iv(GLint location, GLsizei count, const GLint *value)
{
	union host_gl_slot *slots;

	if (count <= 0 || !value)
		return;
	slots = host_gl_queue_reserve_bytes(_operation_uniform1iv, 2, value, (size_t)count * sizeof(GLint));
	slots[0].i = (intptr_t)location;
	slots[1].i = (intptr_t)count;
	host_gl_queue_commit();
}

static void run_attribute4fv(const union host_gl_slot *a)
{
	glVertexAttrib4fv((GLuint)a[0].i, (const GLfloat *)(a + 1));
}

void GL_APIENTRY host_gl_threaded_glVertexAttrib4fv(GLuint index, const GLfloat *value)
{
	union host_gl_slot *slots = host_gl_queue_reserve_bytes(_operation_attribute4fv, 1, value, 4 * sizeof(GLfloat));

	slots[0].i = (intptr_t)index;
	host_gl_queue_commit();
}

/* a parameter's values: four for a border colour, else one */
static size_t parameter_values(GLenum name)
{
	return name == GL_TEXTURE_BORDER_COLOR ? 4 : 1;
}

static void run_sampler_parameterfv(const union host_gl_slot *a)
{
	glSamplerParameterfv((GLuint)a[0].i, (GLenum)a[1].i, (const GLfloat *)(a + 2));
}

void GL_APIENTRY host_gl_threaded_glSamplerParameterfv(GLuint sampler, GLenum name, const GLfloat *values)
{
	union host_gl_slot *slots = host_gl_queue_reserve_bytes(_operation_sampler_parameterfv, 2, values,
		parameter_values(name) * sizeof(GLfloat));

	slots[0].i = (intptr_t)sampler;
	slots[1].i = (intptr_t)name;
	host_gl_queue_commit();
}

static void run_tex_parameterfv(const union host_gl_slot *a)
{
	glTexParameterfv((GLenum)a[0].i, (GLenum)a[1].i, (const GLfloat *)(a + 2));
}

void GL_APIENTRY host_gl_threaded_glTexParameterfv(GLenum target, GLenum name, const GLfloat *values)
{
	union host_gl_slot *slots = host_gl_queue_reserve_bytes(_operation_tex_parameterfv, 2, values,
		parameter_values(name) * sizeof(GLfloat));

	slots[0].i = (intptr_t)target;
	slots[1].i = (intptr_t)name;
	host_gl_queue_commit();
}

static void run_tex_parameteriv(const union host_gl_slot *a)
{
	glTexParameteriv((GLenum)a[0].i, (GLenum)a[1].i, (const GLint *)(a + 2));
}

void GL_APIENTRY host_gl_threaded_glTexParameteriv(GLenum target, GLenum name, const GLint *values)
{
	union host_gl_slot *slots = host_gl_queue_reserve_bytes(_operation_tex_parameteriv, 2, values,
		parameter_values(name) * sizeof(GLint));

	slots[0].i = (intptr_t)target;
	slots[1].i = (intptr_t)name;
	host_gl_queue_commit();
}

static void run_draw_buffers(const union host_gl_slot *a)
{
	glDrawBuffers((GLsizei)a[0].i, (const GLenum *)(a + 1));
}

void GL_APIENTRY host_gl_threaded_glDrawBuffers(GLsizei count, const GLenum *buffers)
{
	union host_gl_slot *slots;

	if (count < 0 || count > 64)
		return;
	slots = host_gl_queue_reserve_bytes(_operation_draw_buffers, 1, buffers, (size_t)count * sizeof(GLenum));
	slots[0].i = (intptr_t)count;
	host_gl_queue_commit();
}

static void run_invalidate_framebuffer(const union host_gl_slot *a)
{
	glInvalidateFramebuffer((GLenum)a[0].i, (GLsizei)a[1].i, (const GLenum *)(a + 2));
}

void GL_APIENTRY host_gl_threaded_glInvalidateFramebuffer(GLenum target, GLsizei count, const GLenum *attachments)
{
	union host_gl_slot *slots;

	if (count <= 0 || count > 64)
		return;
	slots = host_gl_queue_reserve_bytes(_operation_invalidate_framebuffer, 2, attachments, (size_t)count * sizeof(GLenum));
	slots[0].i = (intptr_t)target;
	slots[1].i = (intptr_t)count;
	host_gl_queue_commit();
}

enum
{
	_delete_textures,
	_delete_buffers,
	_delete_framebuffers,
	_delete_renderbuffers
};

static void run_delete(const union host_gl_slot *a)
{
	GLsizei count = (GLsizei)a[1].i;
	const GLuint *names = (const GLuint *)(a + 2);

	switch (a[0].i)
	{
	case _delete_textures: glDeleteTextures(count, names); break;
	case _delete_buffers: glDeleteBuffers(count, names); break;
	case _delete_framebuffers: glDeleteFramebuffers(count, names); break;
	case _delete_renderbuffers: glDeleteRenderbuffers(count, names); break;
	}
}

static void queue_delete(int kind, GLsizei count, const GLuint *names)
{
	union host_gl_slot *slots;

	if (count <= 0 || !names || (size_t)count * sizeof(GLuint) > HOST_GL_QUEUE_BYTES)
		return;
	slots = host_gl_queue_reserve_bytes(_operation_delete, 2, names, (size_t)count * sizeof(GLuint));
	slots[0].i = kind;
	slots[1].i = (intptr_t)count;
	host_gl_queue_commit();
}

void GL_APIENTRY host_gl_threaded_glDeleteTextures(GLsizei count, const GLuint *names)
{
	queue_delete(_delete_textures, count, names);
}

void GL_APIENTRY host_gl_threaded_glDeleteBuffers(GLsizei count, const GLuint *names)
{
	queue_delete(_delete_buffers, count, names);
}

void GL_APIENTRY host_gl_threaded_glDeleteFramebuffers(GLsizei count, const GLuint *names)
{
	queue_delete(_delete_framebuffers, count, names);
}

void GL_APIENTRY host_gl_threaded_glDeleteRenderbuffers(GLsizei count, const GLuint *names)
{
	queue_delete(_delete_renderbuffers, count, names);
}

/* a texture's storage without texels is queued; with texels, read from the
guest's memory, the call is waited for */
struct image_call
{
	GLenum target;
	GLint level, internal_format;
	GLsizei width, height, depth;
	GLint border;
	GLenum format, type;
	const void *pixels;
};

static void call_tex_image2d(void *context)
{
	struct image_call *call = context;

	glTexImage2D(call->target, call->level, call->internal_format, call->width, call->height, call->border,
		call->format, call->type, call->pixels);
}

static void call_tex_image3d(void *context)
{
	struct image_call *call = context;

	glTexImage3D(call->target, call->level, call->internal_format, call->width, call->height, call->depth,
		call->border, call->format, call->type, call->pixels);
}

static void run_tex_image2d(const union host_gl_slot *a)
{
	glTexImage2D((GLenum)a[0].i, (GLint)a[1].i, (GLint)a[2].i, (GLsizei)a[3].i, (GLsizei)a[4].i, (GLint)a[5].i,
		(GLenum)a[6].i, (GLenum)a[7].i, NULL);
}

void GL_APIENTRY host_gl_threaded_glTexImage2D(GLenum target, GLint level, GLint internal_format, GLsizei width,
	GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels)
{
	union host_gl_slot *slots;

	if (pixels)
	{
		struct image_call call = { target, level, internal_format, width, height, 0, border, format, type, pixels };

		host_gl_thread_call(call_tex_image2d, &call);
		return;
	}
	slots = host_gl_queue_reserve(_operation_tex_image2d, 8);
	slots[0].i = (intptr_t)target;
	slots[1].i = level;
	slots[2].i = internal_format;
	slots[3].i = width;
	slots[4].i = height;
	slots[5].i = border;
	slots[6].i = (intptr_t)format;
	slots[7].i = (intptr_t)type;
	host_gl_queue_commit();
}

static void run_tex_image3d(const union host_gl_slot *a)
{
	glTexImage3D((GLenum)a[0].i, (GLint)a[1].i, (GLint)a[2].i, (GLsizei)a[3].i, (GLsizei)a[4].i, (GLsizei)a[5].i,
		(GLint)a[6].i, (GLenum)a[7].i, (GLenum)a[8].i, NULL);
}

void GL_APIENTRY host_gl_threaded_glTexImage3D(GLenum target, GLint level, GLint internal_format, GLsizei width,
	GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const void *pixels)
{
	union host_gl_slot *slots;

	if (pixels)
	{
		struct image_call call = { target, level, internal_format, width, height, depth, border, format, type, pixels };

		host_gl_thread_call(call_tex_image3d, &call);
		return;
	}
	slots = host_gl_queue_reserve(_operation_tex_image3d, 9);
	slots[0].i = (intptr_t)target;
	slots[1].i = level;
	slots[2].i = internal_format;
	slots[3].i = width;
	slots[4].i = height;
	slots[5].i = depth;
	slots[6].i = border;
	slots[7].i = (intptr_t)format;
	slots[8].i = (intptr_t)type;
	host_gl_queue_commit();
}

static void register_own(void)
{
	runners[_operation_skip] = run_skip;
	runners[_operation_call] = run_call;
	runners[_operation_swap] = run_swap;
	runners[_operation_buffer_data] = run_buffer_data;
	runners[_operation_buffer_sub_data] = run_buffer_sub_data;
	runners[_operation_uniform4fv] = run_uniform4fv;
	runners[_operation_uniform1iv] = run_uniform1iv;
	runners[_operation_attribute4fv] = run_attribute4fv;
	runners[_operation_sampler_parameterfv] = run_sampler_parameterfv;
	runners[_operation_tex_parameterfv] = run_tex_parameterfv;
	runners[_operation_tex_parameteriv] = run_tex_parameteriv;
	runners[_operation_draw_buffers] = run_draw_buffers;
	runners[_operation_invalidate_framebuffer] = run_invalidate_framebuffer;
	runners[_operation_delete] = run_delete;
	runners[_operation_tex_image2d] = run_tex_image2d;
	runners[_operation_tex_image3d] = run_tex_image3d;
}
