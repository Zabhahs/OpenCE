/*
WEB_GL_HOST.C

The services the Android host gives the OpenGL ES renderer
(port/linux/src/xgpu.h; port/android/host/host_gl.c), for WebGL 2.
*/

#include <GLES3/gl3.h>
#include <string.h>

/* (Emscripten's, for WebGL 2's getBufferSubData) */
void glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, void *data);

int host_gl_has_extension(const char *name)
{
	/* WebGL's names for the extensions the renderer asks for (Emscripten
	gives WebGL's names with GL_ in front) */
	static const struct
	{
		const char *gl;
		const char *webgl;
	} aliases[] =
	{
		{ "GL_EXT_texture_compression_s3tc", "GL_WEBGL_compressed_texture_s3tc" },
		{ "GL_EXT_texture_compression_dxt1", "GL_WEBGL_compressed_texture_s3tc" },
		{ "GL_ANGLE_texture_compression_dxt3", "GL_WEBGL_compressed_texture_s3tc" },
		{ "GL_ANGLE_texture_compression_dxt5", "GL_WEBGL_compressed_texture_s3tc" },
	};
	const char *wanted = name;
	GLint count = 0, index;
	size_t alias;

	if (!name)
		return 0;
	for (alias = 0; alias < sizeof(aliases) / sizeof(aliases[0]); alias++)
	{
		if (!strcmp(aliases[alias].gl, name))
			wanted = aliases[alias].webgl;
	}
	glGetIntegerv(GL_NUM_EXTENSIONS, &count);
	for (index = 0; index < count; index++)
	{
		const char *extension = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)index);

		if (extension && !strcmp(extension, wanted))
			return 1;
	}
	return 0;
}

/* (the visibility tests' atomic counters, which WebGL 2 does not have; for
completeness) */
void host_gl_read_buffer(unsigned int buffer, unsigned int offset, unsigned int size, void *data)
{
	glBindBuffer(GL_COPY_READ_BUFFER, buffer);
	glGetBufferSubData(GL_COPY_READ_BUFFER, (GLintptr)offset, (GLsizeiptr)size, data);
	glBindBuffer(GL_COPY_READ_BUFFER, 0);
}

/* (the same, for the renderer's present, which collects what it asked for:
here the read is made at once and collected by the same present) */
static unsigned int read_result[4096];
static unsigned int read_result_size;
static unsigned int read_result_serial;
static int read_result_ready;

void host_gl_read_buffer_later(unsigned int buffer, unsigned int offset, unsigned int size, unsigned int serial)
{
	if (size > sizeof(read_result))
		size = sizeof(read_result);
	host_gl_read_buffer(buffer, offset, size, read_result);
	read_result_size = size;
	read_result_serial = serial;
	read_result_ready = 1;
}

int host_gl_read_buffer_result(void *data, unsigned int size, unsigned int *serial)
{
	if (!read_result_ready)
		return 0;
	if (size > read_result_size)
		size = read_result_size;
	memcpy(data, read_result, size);
	*serial = read_result_serial;
	read_result_ready = 0;
	return 1;
}

/* A WebGL buffer write is a copy the browser orders with the draws around
it: a draw already made reads what it was given. (WebGL on Metal waits for
the GPU first when a queued draw reads the buffer, so the renderer writes
each draw's uploads into a buffer of their own: web_chunk_get, d3d8_gl.c.) */
void host_gl_buffer_write(unsigned int target, unsigned int offset, unsigned int size, const void *data)
{
	glBufferSubData((GLenum)target, (GLintptr)offset, (GLsizeiptr)size, data);
}

void host_gl_fence_frame(unsigned int slot)
{
	(void)slot;
}

void host_gl_wait_frame(unsigned int slot)
{
	(void)slot;
}
