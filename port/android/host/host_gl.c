/*
HOST_GL.C

OpenGL ES for the guest. Its generated entry points (guest_gl.c) import
hostgl_<function>, resolved here to the driver's function; the arguments
already have host types by then. Only strings need copying back.
*/

#include "host.h"
#include "host_gl_thread.h"

#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <dlfcn.h>
#include <string.h>

void *host_gl_resolve(const char *name)
{
	static void *library;
	void *function = NULL;

	if (!library)
		library = dlopen("libGLESv3.so", RTLD_NOW | RTLD_GLOBAL);
	if (library)
		function = dlsym(library, name);
	if (!function)
		function = (void *)eglGetProcAddress(name);
	return function;
}

/* With the GL thread (display.gl_thread, host_gl_thread.c) the functions
below run on it: the ones that return something while the guest's thread
waits, the others queued in their place among the frame's calls. */
struct helper_call
{
	uint32_t a, b, c;
	void *pointer;
	int index;
	int result;
};

static void get_string_now(uint32_t name, int index, char *buffer, uint32_t size);
static int has_extension_now(const char *name);
static void read_buffer_now(uint32_t buffer, uint32_t offset, uint32_t size, void *data);
static void read_buffer_later_now(uint32_t buffer, uint32_t offset, uint32_t size, uint32_t serial);
static void buffer_write_now(uint32_t target, uint32_t offset, uint32_t size, const void *data);
static void fence_frame_now(uint32_t slot);
static void wait_frame_now(uint32_t slot);

enum
{
	_helper_buffer_write = HOST_GL_OPERATION_GENERATED - 4,
	_helper_fence_frame,
	_helper_wait_frame,
	_helper_read_buffer_later
};

static void call_get_string(void *context)
{
	struct helper_call *call = context;

	get_string_now(call->a, call->index, call->pointer, call->b);
}

static void call_has_extension(void *context)
{
	struct helper_call *call = context;

	call->result = has_extension_now(call->pointer);
}

static void call_read_buffer(void *context)
{
	struct helper_call *call = context;

	read_buffer_now(call->a, call->b, call->c, call->pointer);
}

static void call_buffer_write(void *context)
{
	struct helper_call *call = context;

	buffer_write_now(call->a, call->b, call->c, call->pointer);
}

static void run_buffer_write(const union host_gl_slot *a)
{
	buffer_write_now((uint32_t)a[0].i, (uint32_t)a[1].i, (uint32_t)a[2].i, a + 3);
}

static void run_fence_frame(const union host_gl_slot *a)
{
	fence_frame_now((uint32_t)a[0].i);
}

static void run_wait_frame(const union host_gl_slot *a)
{
	wait_frame_now((uint32_t)a[0].i);
}

static void run_read_buffer_later(const union host_gl_slot *a)
{
	read_buffer_later_now((uint32_t)a[0].i, (uint32_t)a[1].i, (uint32_t)a[2].i, (uint32_t)a[3].i);
}

/* ---------- shaders and programs, each made in one call

(guest_host.h: with the GL thread the renderer's own calls for one program
were more than two hundred waits of the game's thread) */

struct shader_call
{
	uint32_t type;
	const char *source;
	char *log;
	uint32_t log_size;
	uint32_t shader;
};

static void compile_shader_now(void *context)
{
	struct shader_call *call = context;
	GLuint shader = glCreateShader(call->type);
	GLint status = 0;

	call->shader = 0;
	if (call->log_size)
		call->log[0] = 0;
	glShaderSource(shader, 1, &call->source, NULL);
	glCompileShader(shader);
	glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
	if (!status)
	{
		if (call->log_size)
			glGetShaderInfoLog(shader, (GLsizei)call->log_size, NULL, call->log);
		glDeleteShader(shader);
		return;
	}
	call->shader = shader;
}

uint32_t host_gl_compile_shader(uint32_t type, const char *source, char *log, uint32_t log_size)
{
	struct shader_call call = { type, source, log, log_size, 0 };

	if (host_gl_threaded())
		host_gl_thread_call(compile_shader_now, &call);
	else
		compile_shader_now(&call);
	return call.shader;
}

struct program_call
{
	uint32_t vertex_shader, fragment_shader;
	const char *names;
	uint32_t count;
	int *locations;
	char *log;
	uint32_t log_size;
	uint32_t program;
};

static void link_program_now(void *context)
{
	struct program_call *call = context;
	GLuint program = glCreateProgram();
	GLint status = 0;
	const char *name = call->names;
	uint32_t index;
	int elements_end = 0;

	call->program = 0;
	if (call->log_size)
		call->log[0] = 0;
	glAttachShader(program, call->vertex_shader);
	glAttachShader(program, call->fragment_shader);
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &status);
	if (!status)
	{
		if (call->log_size)
			glGetProgramInfoLog(program, (GLsizei)call->log_size, NULL, call->log);
		glDeleteProgram(program);
		return;
	}
	for (index = 0; index < call->count; index++)
	{
		/* (an array's elements, "c[1]" and on: the renderer stops at the
		first one the program does not have, so the driver is not asked for
		the ones after it) */
		int element = strchr(name, '[') != NULL;

		if (element && elements_end)
		{
			call->locations[index] = -1;
		}
		else
		{
			call->locations[index] = glGetUniformLocation(program, name);
			if (element && call->locations[index] < 0)
				elements_end = 1;
		}
		name += strlen(name) + 1;
	}
	call->program = program;
}

uint32_t host_gl_link_program(uint32_t vertex_shader, uint32_t fragment_shader, const char *names, uint32_t count,
	int *locations, char *log, uint32_t log_size)
{
	struct program_call call = { vertex_shader, fragment_shader, names, count, locations, log, log_size, 0 };

	if (host_gl_threaded())
		host_gl_thread_call(link_program_now, &call);
	else
		link_program_now(&call);
	return call.program;
}

/* (host_gl_thread.c's start) */
void host_gl_helpers_register(void)
{
	host_gl_thread_register(_helper_buffer_write, run_buffer_write);
	host_gl_thread_register(_helper_fence_frame, run_fence_frame);
	host_gl_thread_register(_helper_wait_frame, run_wait_frame);
	host_gl_thread_register(_helper_read_buffer_later, run_read_buffer_later);
}

void host_gl_get_string(uint32_t name, int index, char *buffer, uint32_t size)
{
	if (host_gl_threaded())
	{
		struct helper_call call = { name, size, 0, buffer, index, 0 };

		host_gl_thread_call(call_get_string, &call);
		return;
	}
	get_string_now(name, index, buffer, size);
}

static void get_string_now(uint32_t name, int index, char *buffer, uint32_t size)
{
	const GLubyte *text = index >= 0 ? glGetStringi(name, (GLuint)index) : glGetString(name);

	if (!size)
		return;
	buffer[0] = 0;
	if (text)
	{
		strncpy(buffer, (const char *)text, size - 1);
		buffer[size - 1] = 0;
	}
}

int host_gl_has_extension(const char *name)
{
	if (host_gl_threaded())
	{
		struct helper_call call = { 0, 0, 0, (void *)name, 0, 0 };

		host_gl_thread_call(call_has_extension, &call);
		return call.result;
	}
	return has_extension_now(name);
}

static int has_extension_now(const char *name)
{
	GLint count = 0, index;

	glGetIntegerv(GL_NUM_EXTENSIONS, &count);
	for (index = 0; index < count; index++)
	{
		const char *extension = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)index);

		if (extension && !strcmp(extension, name))
			return 1;
	}
	return 0;
}

/* copies size bytes of a buffer object (the snapshots of the visibility
tests' counters, d3d8_gl.c); ES has no glGetBufferSubData, and the mapping
it offers instead is a host pointer. Binds GL_COPY_READ_BUFFER, which the
renderer uses only for its copies, and leaves it unbound. */
void host_gl_read_buffer(uint32_t buffer, uint32_t offset, uint32_t size, void *data)
{
	if (host_gl_threaded())
	{
		struct helper_call call = { buffer, offset, size, data, 0, 0 };

		host_gl_thread_call(call_read_buffer, &call);
		return;
	}
	read_buffer_now(buffer, offset, size, data);
}

static void read_buffer_now(uint32_t buffer, uint32_t offset, uint32_t size, void *data)
{
	const void *mapping;

	glBindBuffer(GL_COPY_READ_BUFFER, buffer);
	mapping = glMapBufferRange(GL_COPY_READ_BUFFER, offset, size, GL_MAP_READ_BIT);
	if (mapping)
	{
		memcpy(data, mapping, size);
		glUnmapBuffer(GL_COPY_READ_BUFFER);
	}
	else
	{
		memset(data, 0, size);
	}
	glBindBuffer(GL_COPY_READ_BUFFER, 0);
}

/* The same copy without the wait: the read is made where it stands among the
frame's calls (on the GL thread, with display.gl_thread, after the wait for
the GPU that the renderer queues before it), into one of a few results kept
here, and the guest collects it at a later present with
host_gl_read_buffer_result. A present of the game's thread then waits for
nothing the GL thread has yet to do: with the read waited for, as it was,
the game's thread slept at every present with a visibility test until the
GL thread had made all of that frame's calls and presented it, and the two
threads ran one after the other where they were meant to overlap.

One thread writes results (the one with the context) and one reads them.
A result nobody has collected after READ_RESULTS more are dropped. */
#define READ_RESULTS 4
#define READ_RESULT_BYTES 16384

static struct
{
	uint32_t serial;
	uint32_t size;
	unsigned char bytes[READ_RESULT_BYTES];
} read_results[READ_RESULTS];
static volatile uint32_t read_results_written;
static volatile uint32_t read_results_taken;

void host_gl_read_buffer_later(uint32_t buffer, uint32_t offset, uint32_t size, uint32_t serial)
{
	if (host_gl_threaded())
	{
		union host_gl_slot *slots = host_gl_queue_reserve(_helper_read_buffer_later, 4);

		slots[0].i = (intptr_t)buffer;
		slots[1].i = (intptr_t)offset;
		slots[2].i = (intptr_t)size;
		slots[3].i = (intptr_t)serial;
		host_gl_queue_commit();
		return;
	}
	read_buffer_later_now(buffer, offset, size, serial);
}

static void read_buffer_later_now(uint32_t buffer, uint32_t offset, uint32_t size, uint32_t serial)
{
	uint32_t written = read_results_written;
	uint32_t slot = written % READ_RESULTS;

	if (written - __atomic_load_n(&read_results_taken, __ATOMIC_ACQUIRE) >= READ_RESULTS)
		return;
	if (size > READ_RESULT_BYTES)
		size = READ_RESULT_BYTES;
	read_buffer_now(buffer, offset, size, read_results[slot].bytes);
	read_results[slot].serial = serial;
	read_results[slot].size = size;
	__atomic_store_n(&read_results_written, written + 1, __ATOMIC_RELEASE);
}

/* the oldest result not yet collected: 1 with its bytes in data (size of
them at most) and the serial its read was asked with, 0 if there is none */
int host_gl_read_buffer_result(void *data, uint32_t size, uint32_t *serial)
{
	uint32_t taken = read_results_taken;
	uint32_t slot = taken % READ_RESULTS;

	if (taken == __atomic_load_n(&read_results_written, __ATOMIC_ACQUIRE))
		return 0;
	if (size > read_results[slot].size)
		size = read_results[slot].size;
	memcpy(data, read_results[slot].bytes, size);
	*serial = read_results[slot].serial;
	__atomic_store_n(&read_results_taken, taken + 1, __ATOMIC_RELEASE);
	return 1;
}

/* The renderer streams each frame's vertices and indices into the next of
a ring of buffers (d3d8_gl.c). A fence marks the end of each frame's work,
and a buffer is written again only once the GPU has passed the fence of the
frame that last used it: drivers queue several frames, and a draw still
waiting to run would otherwise read a later frame's vertices. */
#define FRAME_FENCE_SLOTS 8

static GLsync frame_fences[FRAME_FENCE_SLOTS];

static void finish_frame_without_fence(void)
{
	static int reported;

	if (!reported)
	{
		host_logf(HOST_LOG_WARN, "GPU: frame fence unavailable or incomplete; finishing queued work before buffer reuse");
		reported = 1;
	}
	glFinish();
}

void host_gl_fence_frame(uint32_t slot)
{
	if (host_gl_threaded())
	{
		union host_gl_slot *slots = host_gl_queue_reserve(_helper_fence_frame, 1);

		slots[0].i = (intptr_t)slot;
		host_gl_queue_commit();
		return;
	}
	fence_frame_now(slot);
}

static void fence_frame_now(uint32_t slot)
{
	if (slot >= FRAME_FENCE_SLOTS)
		return;
	if (frame_fences[slot])
		glDeleteSync(frame_fences[slot]);
	frame_fences[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (!frame_fences[slot])
		finish_frame_without_fence();
}

void host_gl_wait_frame(uint32_t slot)
{
	if (host_gl_threaded())
	{
		/* (the thread waits, before the writes queued after this) */
		union host_gl_slot *slots = host_gl_queue_reserve(_helper_wait_frame, 1);

		slots[0].i = (intptr_t)slot;
		host_gl_queue_commit();
		return;
	}
	wait_frame_now(slot);
}

static void wait_frame_now(uint32_t slot)
{
	GLenum status;

	if (slot >= FRAME_FENCE_SLOTS || !frame_fences[slot])
		return;
	/* A timeout or failed wait does not release the GPU's ownership of the
	ring slot. Its next unsynchronized upload must wait for completion too. */
	status = glClientWaitSync(frame_fences[slot], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
	if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
		finish_frame_without_fence();
	glDeleteSync(frame_fences[slot]);
	frame_fences[slot] = NULL;
}

/* writes data into the buffer bound to target. The renderer streams a
range per draw, so a frame makes hundreds of these, and the cost per call
rather than per byte is what a frame is made of.

GL_MAP_INVALIDATE_RANGE_BIT was what made that cost ruinous. It tells the
driver the range's previous contents are undefined and must be discarded,
which is the very work GL_MAP_UNSYNCHRONIZED_BIT exists to avoid: that one
promises the caller that no queued draw is reading the range. Asked to do
both, Adreno pays for the discard - about 0.85 ms a call on a Galaxy Z
Flip 4, whatever the range written - and with a few hundred calls a frame
that came to 96% of a 550 ms frame at 1.8 fps, with the GPU idle throughout.

Without the invalidation the same call is well under a microsecond and the
same game runs at the display's refresh rate. The promise unsynchronized
makes still holds: the renderer only writes ranges that no queued draw reads,
because host_gl_wait_frame releases the ring slot first. */
void host_gl_buffer_write(uint32_t target, uint32_t offset, uint32_t size, const void *data)
{
	if (host_gl_threaded())
	{
		union host_gl_slot *slots;

		if (size > HOST_GL_QUEUE_BYTES)
		{
			struct helper_call call = { target, offset, size, (void *)data, 0, 0 };

			host_gl_thread_call(call_buffer_write, &call);
			return;
		}
		/* (a copy: the guest goes on to change its vertices) */
		slots = host_gl_queue_reserve_bytes(_helper_buffer_write, 3, data, size);
		slots[0].i = (intptr_t)target;
		slots[1].i = (intptr_t)offset;
		slots[2].i = (intptr_t)size;
		host_gl_queue_commit();
		return;
	}
	buffer_write_now(target, offset, size, data);
}

static void buffer_write_now(uint32_t target, uint32_t offset, uint32_t size, const void *data)
{
	void *mapping = glMapBufferRange(target, offset, size,
		GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);

	if (!mapping)
	{
		glBufferSubData(target, offset, size, data);
		return;
	}
	memcpy(mapping, data, size);
	glUnmapBuffer(target);
}
