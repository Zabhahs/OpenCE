"""Android's GL thread: a texture's texels queued with a copy, and its name from names made ahead.

With display.gl_thread the guest's GL calls are queued for the host's GL
thread (port/android/host/host_gl_thread.c). A call that uploads texels was
waited for; the host now copies the texels, into the queue or into a block
of its own, when it knows their size. This runs those entry points and the
functions the thread runs for them against a queue and a driver of the
test's own, on one thread: the driver must be given the texels as they were
at the call (the caller's memory is changed straight after it), in the order
of the calls; the host's blocks must be freed and counted down; the blocks
held must stay under their limit by a call that is waited for; texels of a
size the host does not know must be waited for; and textures' and buffers'
names must be made a number at a time, each given out once.
"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import pytest
from harness import function, mutated

ROOT = Path(__file__).resolve().parents[1]

FIXTURE = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned int GLenum, GLuint;
typedef int GLint, GLsizei;
#define GL_APIENTRY
#define GL_UNSIGNED_BYTE 0x1401
#define GL_HALF_FLOAT 0x140B
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_BGRA_EXT 0x80E1
union host_gl_slot { intptr_t i; float f; const void *p; };
#define CHECK(condition, text) do { if (!(condition)) { printf("%s\n", text); exit(1); } } while (0)

static long blocks, waits;
static void *test_malloc(size_t size)
{
	void *block = malloc(size);

	memset(block, 0xaa, size);
	blocks++;
	return block;
}
static void test_free(void *block)
{
	if (block)
		blocks--;
	free(block);
}

/* the queue: the calls in order, which drain() runs as the thread would */
#define ARENA_SLOTS (1 << 20)
static union host_gl_slot arena[ARENA_SLOTS];
static struct { unsigned int operation; union host_gl_slot *slots; } calls[256];
static unsigned int call_count, arena_used, committed;
static union host_gl_slot *host_gl_queue_reserve(unsigned int operation, unsigned int slots)
{
	CHECK(call_count < 256 && arena_used + slots <= ARENA_SLOTS, "the test's queue is full");
	CHECK(committed == call_count, "a call was reserved before the last was committed");
	calls[call_count].operation = operation;
	calls[call_count].slots = arena + arena_used;
	arena_used += slots;
	return calls[call_count++].slots;
}
static union host_gl_slot *host_gl_queue_reserve_bytes(unsigned int operation, unsigned int slots, const void *bytes,
	size_t size)
{
	union host_gl_slot *call = host_gl_queue_reserve(operation,
		slots + (unsigned int)((size + sizeof(arena[0]) - 1) / sizeof(arena[0])));

	if (size)
		memcpy(call + slots, bytes, size);
	return call;
}
static void host_gl_queue_commit(void)
{
	committed++;
}
static void drain(void);
/* (a call waited for: everything queued runs first) */
static void host_gl_thread_call(void (*function)(void *), void *context)
{
	waits++;
	drain();
	function(context);
}

/* the driver: what it was given, in order */
static struct { int kind; GLint level; unsigned long sum; int had_data; } seen[256];
static unsigned int seen_count;
static unsigned long sum_of(const void *data, size_t size)
{
	const unsigned char *bytes = data;
	unsigned long sum = 5381;
	size_t index;

	for (index = 0; index < size; index++)
		sum = (sum * 33 + bytes[index]) & 0xffffffffUL;
	return sum;
}
static void note(int kind, GLint level, const void *data, size_t size)
{
	CHECK(seen_count < 256, "the test's driver is full");
	seen[seen_count].kind = kind;
	seen[seen_count].level = level;
	seen[seen_count].had_data = data != NULL;
	seen[seen_count].sum = data ? sum_of(data, size) : 0;
	seen_count++;
}
static size_t texel_bytes(GLenum format, GLenum type)
{
	return format == GL_RGB ? 3 : type == GL_HALF_FLOAT ? 8 : 4;
}
static void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border,
	GLenum format, GLenum type, const void *pixels)
{
	note(1, level, pixels, (size_t)width * height * texel_bytes(format, type));
}
static void glTexImage3D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLsizei depth,
	GLint border, GLenum format, GLenum type, const void *pixels)
{
	note(2, level, pixels, (size_t)width * height * depth * texel_bytes(format, type));
}
static void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height,
	GLenum format, GLenum type, const void *pixels)
{
	note(3, level, pixels, (size_t)width * height * texel_bytes(format, type));
}
static void glCompressedTexImage2D(GLenum target, GLint level, GLenum internal, GLsizei width, GLsizei height,
	GLint border, GLsizei size, const void *data)
{
	note(4, level, data, (size_t)size);
}
static void glCompressedTexImage3D(GLenum target, GLint level, GLenum internal, GLsizei width, GLsizei height,
	GLsizei depth, GLint border, GLsizei size, const void *data)
{
	note(5, level, data, (size_t)size);
}
static GLuint next_name = 1, next_buffer = 1;
static void glGenTextures(GLsizei count, GLuint *names)
{
	while (count-- > 0)
		*names++ = next_name++;
}
static void glGenBuffers(GLsizei count, GLuint *names)
{
	while (count-- > 0)
		*names++ = next_buffer++;
}

#define malloc test_malloc
#define free test_free
/* UNDER TEST */
#undef malloc
#undef free

static void drain(void)
{
	unsigned int index;

	for (index = 0; index < call_count; index++)
	{
		const union host_gl_slot *a = calls[index].slots;

		switch (calls[index].operation)
		{
		case _operation_tex_image2d: run_tex_image2d(a); break;
		case _operation_texels_image2d: run_texels_image2d(a); break;
		case _operation_texels_image3d: run_texels_image3d(a); break;
		case _operation_texels_sub_image2d: run_texels_sub_image2d(a); break;
		case _operation_compressed_image2d: run_compressed_image2d(a); break;
		case _operation_compressed_image3d: run_compressed_image3d(a); break;
		default: CHECK(0, "an operation the test does not run");
		}
	}
	call_count = arena_used = committed = 0;
}

#define MEGABYTE (512 * 512 * 4)
static unsigned char source[MEGABYTE];
static unsigned long fill(unsigned int seed, size_t size)
{
	size_t index;

	for (index = 0; index < size; index++)
		source[index] = (unsigned char)(index * 31 + seed * 17 + (index >> 8));
	return sum_of(source, size);
}

int main(int argc, char **argv)
{
	unsigned long expected, sums[12];
	unsigned int index, other;
	GLuint names[130];

	if (argc != 2)
		return 2;
	if (!strcmp(argv[1], "small"))
	{
		expected = fill(1, 64);
		host_gl_threaded_glCompressedTexImage2D(0x0DE1, 2, 0x93B0, 8, 8, 0, 64, source);
		memset(source, 0, sizeof(source));
		CHECK(!waits && !blocks && call_count == 1, "a small level was waited for, or took a block");
		drain();
		CHECK(seen_count == 1 && seen[0].kind == 4 && seen[0].level == 2 && seen[0].sum == expected,
			"the driver was not given a small level's texels as they were at the call");
		CHECK(!texels_held, "bytes are counted as held for texels in the queue");
	}
	else if (!strcmp(argv[1], "large"))
	{
		expected = fill(2, MEGABYTE);
		host_gl_threaded_glTexImage2D(0x0DE1, 0, 0x8058, 512, 512, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, source);
		memset(source, 0, sizeof(source));
		CHECK(!waits, "a level of a megabyte was waited for");
		CHECK(blocks == 1 && texels_held == MEGABYTE, "a level of a megabyte is not in a block of the host's");
		drain();
		CHECK(seen_count == 1 && seen[0].kind == 1 && seen[0].sum == expected,
			"the driver was not given a large level's texels as they were at the call");
		CHECK(!blocks && !texels_held, "the host's block is still held after its call");
	}
	else if (!strcmp(argv[1], "limit"))
	{
		for (index = 0; index < 12; index++)
		{
			sums[index] = fill(index, MEGABYTE);
			host_gl_threaded_glTexImage2D(0x0DE1, (GLint)index, 0x8058, 512, 512, 0, GL_RGBA, GL_UNSIGNED_BYTE, source);
			CHECK(texels_held <= TEXELS_HELD_BYTES, "more is held than the limit");
		}
		memset(source, 0, sizeof(source));
		CHECK(waits == 1, "twelve megabytes: not exactly one call was waited for");
		drain();
		CHECK(seen_count == 12, "not every level reached the driver");
		for (index = 0; index < 12; index++)
			CHECK(seen[index].level == (GLint)index && seen[index].sum == sums[index],
				"the levels reached the driver out of order, or changed");
		CHECK(!blocks && !texels_held, "blocks are still held at the end");
	}
	else if (!strcmp(argv[1], "unknown"))
	{
		expected = fill(3, 16 * 16 * 3);
		host_gl_threaded_glTexImage2D(0x0DE1, 0, 0x8051, 16, 16, 0, GL_RGB, GL_UNSIGNED_BYTE, source);
		CHECK(waits == 1 && seen_count == 1 && !call_count && seen[0].sum == expected,
			"texels of a size the host does not know were not waited for");
	}
	else if (!strcmp(argv[1], "storage"))
	{
		host_gl_threaded_glTexImage2D(0x0DE1, 0, 0x8058, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		CHECK(!waits && call_count == 1 && !blocks, "storage without texels was not simply queued");
		drain();
		CHECK(seen_count == 1 && seen[0].kind == 1 && !seen[0].had_data, "storage without texels was given texels");
	}
	else if (!strcmp(argv[1], "rows"))
	{
		expected = fill(4, 256 * 3 * 4);
		host_gl_threaded_glTexSubImage2D(0x0DE1, 0, 0, 7, 256, 3, GL_RGBA, GL_UNSIGNED_BYTE, source);
		memset(source, 0, sizeof(source));
		CHECK(!waits, "rows of texels were waited for");
		drain();
		CHECK(seen_count == 1 && seen[0].kind == 3 && seen[0].sum == expected,
			"the driver was not given the rows as they were at the call");
	}
	else if (!strcmp(argv[1], "names"))
	{
		for (index = 0; index < 130; index++)
			host_gl_threaded_glGenTextures(1, &names[index]);
		CHECK(waits == 3, "130 names: not three calls waited for");
		for (index = 0; index < 130; index++)
		{
			CHECK(names[index], "a name is 0");
			for (other = 0; other < index; other++)
				CHECK(names[other] != names[index], "a name was given out twice");
		}
		/* (buffers' names are others, made by their own calls) */
		host_gl_threaded_glGenBuffers(70, names);
		CHECK(waits == 5, "70 buffers' names: not two more calls waited for");
		for (index = 0; index < 70; index++)
		{
			CHECK(names[index] && names[index] <= 128, "a buffer's name is not one the driver made for buffers");
			for (other = 0; other < index; other++)
				CHECK(names[other] != names[index], "a buffer's name was given out twice");
		}
	}
	else
	{
		return 2;
	}
	return 0;
}
'''

CASES = ["small", "large", "limit", "unknown", "storage", "rows", "names"]
NEGATIVE_CONTROLS = {
    # the host's block queued without the texels
    "copy-not-taken": (("memcpy(block, texels, size);", ""), "large"),
    # the block kept after its call
    "block-kept": (("free((void *)a[slots - 1].p);", ""), "large"),
    # no limit to the blocks held
    "no-limit": (("__atomic_load_n(&texels_held, __ATOMIC_ACQUIRE) > TEXELS_HELD_BYTES - size", "0"), "limit"),
    # a size guessed for texels whose rows may be padded
    "size-guessed": (("\telse\n\t\treturn 0;\n\tsize *= (uint64_t)width", "\telse\n\t\tsize = 3;\n\tsize *= (uint64_t)width"), "unknown"),
    # a name for every call
    "names-one-at-a-time": (("pool->left = POOLED_NAMES;", "pool->left = 1;"), "names"),
}


def line(source, start):
    """The one line of the source that starts so."""
    found = [text for text in source.split("\n") if text.startswith(start)]
    if len(found) != 1:
        raise LookupError(f"{start!r}: {len(found)} lines")
    return found[0]


def block(source, start):
    """A declaration from its first line to the line that closes it."""
    at = source.index(start)
    return source[at:source.index("\n};", at) + 3]


def under_test(fault=None):
    source = (ROOT / "port/android/host/host_gl_thread.c").read_text(encoding="latin-1").replace("\r\n", "\n")
    parts = [block(source, "enum\n{\n\t_operation_skip")]
    parts += [line(source, start) for start in ("#define TEXELS_QUEUE_BYTES", "#define TEXELS_HELD_BYTES",
        "static volatile uint32_t texels_held", "#define POOLED_NAMES")]
    parts += [block(source, "struct " + name + "\n{") for name in ("image_call", "sub_image_call", "compressed_call", "name_pool")]
    parts += [function(source, name) for name in ("texels_size", "reserve_texels", "texels_of", "texels_done",
        "call_tex_image2d", "call_tex_image3d", "run_tex_image2d", "host_gl_threaded_glTexImage2D",
        "run_tex_image3d", "host_gl_threaded_glTexImage3D", "run_texels_image2d", "run_texels_image3d",
        "call_tex_sub_image2d", "run_texels_sub_image2d", "host_gl_threaded_glTexSubImage2D",
        "call_compressed_image2d", "call_compressed_image3d", "run_compressed_image2d", "run_compressed_image3d",
        "host_gl_threaded_glCompressedTexImage2D", "host_gl_threaded_glCompressedTexImage3D",
        "call_make_names", "pooled_names", "host_gl_threaded_glGenTextures", "host_gl_threaded_glGenBuffers")]
    code = "\n".join(parts)
    if fault:
        code = mutated(code, *fault)
    return code


_built = {}


def built(tmp_path_factory, fault=None):
    if fault not in _built:
        compiler = shutil.which("clang")
        if not compiler:
            pytest.skip("clang required")
        work = tmp_path_factory.mktemp("gl_texels")
        source = work / "gl_texels.c"
        source.write_text(FIXTURE.replace("/* UNDER TEST */", under_test(fault)))
        executable = work / ("gl_texels.exe" if os.name == "nt" else "gl_texels")
        target = ["--target=i686-pc-windows-msvc", "-fuse-ld=lld", "-D_CRT_SECURE_NO_WARNINGS"] if os.name == "nt" else ["-m32"]
        result = subprocess.run([compiler, *target, "-std=gnu11", "-O1", "-Wall", "-Wno-unused-function",
            "-Wno-unused-parameter", str(source), "-o", str(executable)], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        _built[fault] = executable
    return _built[fault]


def run(executable, case):
    result = subprocess.run([str(executable), case], capture_output=True, text=True, timeout=60)
    return result.returncode, (result.stdout + result.stderr).strip()


@pytest.mark.parametrize("case", CASES)
def test_case(tmp_path_factory, case):
    status, output = run(built(tmp_path_factory), case)
    assert status == 0, output


@pytest.mark.parametrize("control", NEGATIVE_CONTROLS)
def test_negative_control(tmp_path_factory, control):
    fault, case = NEGATIVE_CONTROLS[control]
    status, output = run(built(tmp_path_factory, fault), case)
    assert status == 1, f"the queue with a fault ({control}) passed '{case}': the test cannot see it ({output})"
