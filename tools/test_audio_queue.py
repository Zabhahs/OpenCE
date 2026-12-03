"""The game's sound calls through the mixer's queue (dsound_sdl.c: the queue), which no call waits in, against the
same calls under the mixer's lock (debug.mixer_lock), as they were made before the queue.

The whole backend is taken from the sources (dsound_sdl.c with its dsound_xbox_*.inl and .h), not copied, and
compiled with a harness after it in one program, against stand-ins for the platform's, the settings' and SDL's
headers. SDL opens a device that never calls back: the harness runs the mixer (mix) itself, on the thread and at
the moments each case needs.
  - the same calls, the same samples: a script of calls drawn from pseudo-random numbers (streams made and
    released, packets of PCM and ADPCM, every setter, flushes, the listener, the environment, the settings, the
    buffers, DirectSoundDoWork and a commit each frame, then mixes of many lengths) runs under the lock and through
    the queue, in stereo and in 5.1. What the calls returned, each packet given back and every mix's samples must
    be the same bytes. (The size written for a packet flushed is not compared: the game passes nowhere to write
    it, and through the queue a packet the cut itself played out is given back with 0.) After a commit and a mix
    the mixer's voices must be the game's streams, with the packets the game counts and the parameters it set.
  - the queue with a deliberate fault must be told from the lock (the negative controls): a comparison that
    cannot fail proves nothing.
  - no call waits: with the mixer's lock held by a thread that never lets go and no mixer running, 10000 calls
    each return within HELD_BOUND microseconds, none of them counted as a wait
    (dsound_mixer_wait_statistics), the ring full for most of them. Then the mixer starts (an app back from
    the background): every packet held back plays and is given back once, and the mixer's voices and buffers
    are the game's, in the order the game made them, though it heard of them in another. The same calls under
    debug.mixer_lock must be seen to wait (the negative control).
  - two threads: the script on one thread and the mixer on another, under -fsanitize=thread and again under
    -fsanitize=address. Every packet is given back exactly once, in its stream's order, never after its stream's
    release and never from the mixer's thread; no voice ever holds more than its 64 packets; the mixer neither
    allocates nor frees; the mixer stops taking three times until the ring is full (nothing is lost); whenever
    the ring is empty the two sides agree; DirectSoundDoWork runs now and then on another thread while the
    game's waits for it; the game closes its sound while the mixer runs, and nothing is left allocated.
Every case runs whatever the ones before it found, and ends in a line that starts PASS or FAIL; a case's own
faults are lines that start FAULT, above its FAIL.

Not covered: SDL's own audio thread and its callback's sizes (audio_callback), the clock thread of a machine
with no device, a change of device; the 32-bit ARM guest's memory order (a PC keeps the order of stores, so a
missing release or acquire shows here only to ThreadSanitizer); and what a call made in the middle of a mix
sounds like, which is heard one mix later than under the lock (the queue).

Needs clang (or --cc) with its sanitizers' runtimes, and the C library; no game assets.

    python3 tools/test_audio_queue.py [--cc clang]
"""

import argparse
import platform
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = ROOT / "port" / "linux" / "src"

# the frames of the script each comparison replays, and each negative control
REPLAY_FRAMES = 900
CONTROL_FRAMES = 300
# the calls made with the mixer's lock held, and the microseconds each may take: far more than a call's work (a
# packet decoded, at most), far less than a wait for a lock that is never let go
HELD_CALLS = 10000
HELD_BOUND = 250000


def backend_source():
    """dsound_sdl.c with its private includes."""
    text = (SOURCES / "dsound_sdl.c").read_text(encoding="latin-1")
    for name in ("dsound_xbox_types.h", "dsound_xbox_hrtf.inl", "dsound_xbox_reverb.inl", "dsound_xbox_lfe.inl"):
        include = '#include "' + name + '"'
        if text.count(include) != 1:
            raise LookupError("dsound_sdl.c no longer includes " + name + " once")
        text = text.replace(include, (SOURCES / name).read_text(encoding="latin-1"))
    return text


def mutated(text, before, after):
    """The code with one deliberate fault; LookupError once the code no longer has the line."""
    if text.count(before) != 1:
        raise LookupError("negative control no longer applies (found %d times): %r" % (text.count(before), before))
    return text.replace(before, after, 1)


# a fault in the queue that the comparison with the lock must see
NEGATIVE_CONTROLS = {
    # the mixer drops a flushed voice's packets without the fade the lock's flush leaves (voice_cut)
    "flush-does-not-cut": (
        "\t\tvoice_cut(stream);\n\t\twhile (stream->packet_count)\n\t\t\tvoice_packet_drop(stream);",
        "\t\twhile (stream->packet_count)\n\t\t\tvoice_packet_drop(stream);"),
    # the mixer takes the listener's command and keeps its own listener
    "listener-not-taken": ("\t\tlistener = command->data.listener;\n", ""),
    # a voice says a packet is done only once it is dropped, not when it has played out: none is given back
    "played-packets-not-done": (
        "done = stream->packets_taken - (unsigned int)(stream->packet_count - finished);",
        "done = stream->packets_taken - (unsigned int)stream->packet_count;"),
    # a buffer the game plays stays stopped
    "buffer-does-not-play": (
        "\t\tif (change->flags & BUFFER_CHANGE_PLAY)\n\t\t\tbuffer->playing = buffer->frames != 0;\n", ""),
}

# a fault that only a mixer which stopped taking shows, so the replay cannot: the mixer's voices in the order it
# heard of them (each new one first), not the order the game made them, which is the lock's
ORDER_CONTROL = (
    "for (link = &streams; *link && (*link)->made > stream->made; link = &(*link)->next)",
    "for (link = &streams; 0; link = &(*link)->next)")

# what the backend takes from the platform's and the SDK's headers (platform.h)
PLATFORM_H = r'''
#ifndef TEST_PLATFORM_H
#define TEST_PLATFORM_H

#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef int BOOL;
#define TRUE 1
#define FALSE 0
typedef unsigned long DWORD;
typedef unsigned long ULONG;
typedef long LONG;
typedef long HRESULT;
typedef float FLOAT;
#define VOID void
typedef void *LPVOID;
typedef const void *LPCVOID;
typedef DWORD *LPDWORD;
typedef void *HANDLE;
typedef void *LPGUID;
typedef void *LPUNKNOWN;
#define WINAPI
#define STDMETHODCALLTYPE
#define __stdcall

#define S_OK ((HRESULT)0L)
#define DS_OK S_OK
#define E_INVALIDARG ((HRESULT)0x80070057L)
#define E_OUTOFMEMORY ((HRESULT)0x8007000EL)
#define DSERR_INVALIDCALL ((HRESULT)0x88780032L)
#define DSERR_UNSUPPORTED ((HRESULT)0x80004001L)

#define WAVE_FORMAT_PCM 1
#define WAVE_FORMAT_XBOX_ADPCM 0x0069
typedef struct
{
	unsigned short wFormatTag, nChannels;
	DWORD nSamplesPerSec, nAvgBytesPerSec;
	unsigned short nBlockAlign, wBitsPerSample, cbSize;
} WAVEFORMATEX, *LPWAVEFORMATEX;

typedef struct
{
	LPVOID pvBuffer;
	DWORD dwMaxSize;
	LPDWORD pdwCompletedSize, pdwStatus;
	HANDLE hCompletionEvent;
	void *prtTimestamp;
	LPVOID pContext;
} XMEDIAPACKET, *LPXMEDIAPACKET;
typedef const XMEDIAPACKET *LPCXMEDIAPACKET;
#define XMEDIAPACKET_STATUS_SUCCESS ((DWORD)0x00000000UL)
#define XMEDIAPACKET_STATUS_PENDING ((DWORD)0x8000000AUL)
#define XMEDIAPACKET_STATUS_FLUSHED ((DWORD)0x80004004UL)

typedef struct
{
	DWORD dwFlags, dwInputSize, dwOutputSize, dwMaxLookahead;
} XMEDIAINFO, *LPXMEDIAINFO;
#define XMO_STREAMF_FIXED_SAMPLE_SIZE 0x00000001
#define XMO_STREAMF_INPUT_ASYNC 0x00000004
#define XMO_STATUSF_ACCEPT_INPUT_DATA 0x00000001

typedef void (*LPFNXMEDIAOBJECTCALLBACK)(LPVOID stream_context, LPVOID packet_context, DWORD status);

typedef struct IDirectSoundStream IDirectSoundStream;
typedef IDirectSoundStream *LPDIRECTSOUNDSTREAM;
typedef struct
{
	ULONG (*AddRef)(IDirectSoundStream *stream);
	ULONG (*Release)(IDirectSoundStream *stream);
	HRESULT (*GetInfo)(IDirectSoundStream *stream, LPXMEDIAINFO information);
	HRESULT (*GetStatus)(IDirectSoundStream *stream, LPDWORD status);
	HRESULT (*Process)(IDirectSoundStream *stream, LPCXMEDIAPACKET input, LPCXMEDIAPACKET output);
	HRESULT (*Discontinuity)(IDirectSoundStream *stream);
	HRESULT (*Flush)(IDirectSoundStream *stream);
} IDirectSoundStreamVtbl;
struct IDirectSoundStream
{
	IDirectSoundStreamVtbl *lpVtbl;
};

typedef struct IDirectSound *LPDIRECTSOUND;
typedef struct IDirectSoundBuffer *LPDIRECTSOUNDBUFFER;

typedef struct
{
	DWORD dwFlags, dwMaxAttachedPackets;
	LPWAVEFORMATEX lpwfxFormat;
	LPFNXMEDIAOBJECTCALLBACK lpfnCallback;
	LPVOID lpvContext;
	void *lpMixBins;
} DSSTREAMDESC;
typedef const DSSTREAMDESC *LPCDSSTREAMDESC;
#define DSSTREAMCAPS_CTRL3D 0x00000010
#define DSSTREAMPAUSE_PAUSE 0x00000001

typedef struct
{
	DWORD dwSize, dwFlags, dwBufferBytes;
	LPWAVEFORMATEX lpwfxFormat;
	void *lpMixBins;
	DWORD dwInputMixBin;
} DSBUFFERDESC;
typedef const DSBUFFERDESC *LPCDSBUFFERDESC;

typedef struct
{
	DWORD dwFree2DBuffers, dwFree3DBuffers, dwFreeBufferSGEs, dwMemoryAllocated;
} DSCAPS, *LPDSCAPS;

typedef const void *LPCDSEFFECTIMAGELOC;
typedef void *LPDSEFFECTIMAGEDESC;

typedef struct
{
	LONG lRoom, lRoomHF;
	FLOAT flRoomRolloffFactor, flDecayTime, flDecayHFRatio;
	LONG lReflections;
	FLOAT flReflectionsDelay;
	LONG lReverb;
	FLOAT flReverbDelay, flDiffusion, flDensity, flHFReference;
} DSI3DL2LISTENER;
typedef const DSI3DL2LISTENER *LPCDSI3DL2LISTENER;

typedef struct
{
	LONG lHFLevel;
	FLOAT flLFRatio;
} DSI3DL2OBSTRUCTION, DSI3DL2OCCLUSION;
typedef struct
{
	LONG lDirect, lDirectHF, lRoom, lRoomHF;
	FLOAT flRoomRolloffFactor;
	DSI3DL2OBSTRUCTION Obstruction;
	DSI3DL2OCCLUSION Occlusion;
} DSI3DL2BUFFER;
typedef const DSI3DL2BUFFER *LPCDSI3DL2BUFFER;

#define DSBVOLUME_MIN (-10000)
#define DSBFREQUENCY_MIN 188
#define DSBFREQUENCY_MAX 191984
#define DSBPLAY_LOOPING 0x00000001
#define DS3DMODE_NORMAL 0
#define DS3DMODE_HEADRELATIVE 1
#define DS3DMODE_DISABLE 2
#define DS3D_DEFAULTMINDISTANCE 1.0f
#define DS3D_DEFAULTMAXDISTANCE 1.0e9f
#define DSMIXBIN_FRONT_LEFT 0x00000001
#define DSMIXBIN_FRONT_RIGHT 0x00000002
#define DSMIXBIN_SPEAKER_MASK 0x0000003f
#define DSSPEAKER_STEREO 0x00000000
#define DSSPEAKER_ENABLE_AC3 0x00010000

#define PLATFORM_AUDIO_DEVICE_NAME_SIZE 128

BOOL SetEvent(HANDLE event);
void platform_log(const char *format, ...);

/* the backend's memory, counted (the harness's own is not) */
void *test_malloc(size_t size);
void *test_calloc(size_t count, size_t size);
void test_free(void *block);
#define malloc(size) test_malloc(size)
#define calloc(count, size) test_calloc(count, size)
#define free(block) test_free(block)

#endif
'''

SDL_PLATFORM_H = r'''
#ifndef TEST_SDL_PLATFORM_H
#define TEST_SDL_PLATFORM_H

#include "platform.h"
#include <SDL3/SDL.h>

BOOL platform_sdl_initialize(void);
SDL_AudioDeviceID platform_audio_device(BOOL capture, const char *name);

#endif
'''

PORT_CONFIG_H = r'''
#ifndef TEST_PORT_CONFIG_H
#define TEST_PORT_CONFIG_H

#include "platform.h"

BOOL config_boolean(const char *name);
double config_real(const char *name);
long config_integer(const char *name);
const char *config_string(const char *name);
unsigned long config_changes(void);

#endif
'''

VOICE_AUDIO_H = r'''
#ifndef TEST_VOICE_AUDIO_H
#define TEST_VOICE_AUDIO_H

void voice_audio_mix(float *output, unsigned long frames);

#endif
'''

# the little of SDL the backend calls: a device that opens and never calls back
SDL_H = r'''
#ifndef TEST_SDL_H
#define TEST_SDL_H

#define SDLCALL
#define SDL_AUDIO_F32 0x8120
#define SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK ((SDL_AudioDeviceID)0xFFFFFFFFu)
#define SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES "SDL_AUDIO_DEVICE_SAMPLE_FRAMES"

typedef struct SDL_AudioStream SDL_AudioStream;
typedef unsigned int SDL_AudioDeviceID;
typedef struct
{
	int format;
	int channels;
	int freq;
} SDL_AudioSpec;
typedef void (*SDL_AudioStreamCallback)(void *userdata, SDL_AudioStream *stream, int additional_amount,
	int total_amount);

int SDL_GetAudioDeviceFormat(SDL_AudioDeviceID device, SDL_AudioSpec *spec, int *sample_frames);
SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID device, const SDL_AudioSpec *spec,
	SDL_AudioStreamCallback callback, void *userdata);
int SDL_PutAudioStreamData(SDL_AudioStream *stream, const void *data, int bytes);
int SDL_ResumeAudioStreamDevice(SDL_AudioStream *stream);
void SDL_DestroyAudioStream(SDL_AudioStream *stream);
const char *SDL_GetError(void);
int SDL_SetHint(const char *name, const char *value);

#endif
'''

HEADERS = {
    "platform.h": PLATFORM_H,
    "sdl_platform.h": SDL_PLATFORM_H,
    "port_config.h": PORT_CONFIG_H,
    "voice_audio.h": VOICE_AUDIO_H,
    "SDL3/SDL.h": SDL_H,
}

# the game and the cases, compiled after the backend (whose functions and state are static)
HARNESS = r'''

/* ---------- the test's world */

#undef malloc
#undef calloc
#undef free

/* the settings (port_config.c), as a case sets them */
static struct
{
	BOOL lock;
	const char *channels, *resampler;
	double volume;
	BOOL reverb, hrtf, stereo_doppler;
	unsigned long changes;
} test_config = { FALSE, "stereo", "xbox", 1.0, TRUE, TRUE, FALSE, 0 };

/* what went wrong, counted on any thread */
static unsigned int test_failures;
/* the blocks the backend holds (what it allocated and has not freed), and its allocations and frees on a
thread while that thread mixes */
static int test_live_blocks;
static unsigned int test_mixer_allocations;
static __thread int test_mixing;
/* the game's next allocation fails */
static BOOL test_allocation_fails;
/* a replay's record of what happened, and of the samples */
static FILE *test_log_file, *test_pcm_file;

static void test_fail(const char *format, ...)
{
	va_list arguments;
	char text[512];

	va_start(arguments, format);
	vsnprintf(text, sizeof(text), format, arguments);
	va_end(arguments);
	if (__atomic_fetch_add(&test_failures, 1, __ATOMIC_RELAXED) < 20)
	{
		printf("FAULT: %s\n", text);
		fflush(stdout);
	}
}

static void test_log(const char *format, ...)
{
	va_list arguments;

	if (!test_log_file)
		return;
	va_start(arguments, format);
	vfprintf(test_log_file, format, arguments);
	va_end(arguments);
}

void *test_malloc(size_t size)
{
	void *block;

	if (test_mixing)
	{
		__atomic_fetch_add(&test_mixer_allocations, 1, __ATOMIC_RELAXED);
	}
	else if (test_allocation_fails)
	{
		test_allocation_fails = FALSE;
		return NULL;
	}
	block = malloc(size);
	if (block)
		__atomic_fetch_add(&test_live_blocks, 1, __ATOMIC_RELAXED);
	return block;
}

void *test_calloc(size_t count, size_t size)
{
	void *block;

	if (test_mixing)
	{
		__atomic_fetch_add(&test_mixer_allocations, 1, __ATOMIC_RELAXED);
	}
	else if (test_allocation_fails)
	{
		test_allocation_fails = FALSE;
		return NULL;
	}
	block = calloc(count, size);
	if (block)
		__atomic_fetch_add(&test_live_blocks, 1, __ATOMIC_RELAXED);
	return block;
}

void test_free(void *block)
{
	if (test_mixing)
		__atomic_fetch_add(&test_mixer_allocations, 1, __ATOMIC_RELAXED);
	if (block)
		__atomic_fetch_sub(&test_live_blocks, 1, __ATOMIC_RELAXED);
	free(block);
}

BOOL config_boolean(const char *name)
{
	if (!strcmp(name, "debug.mixer_lock"))
		return test_config.lock;
	if (!strcmp(name, "audio.reverb"))
		return test_config.reverb;
	if (!strcmp(name, "audio.hrtf"))
		return test_config.hrtf;
	if (!strcmp(name, "audio.stereo_doppler"))
		return test_config.stereo_doppler;
	/* (audio.enabled, debug.mixer_handoff) */
	return TRUE;
}

double config_real(const char *name)
{
	if (!strcmp(name, "audio.volume"))
		return test_config.volume;
	/* (audio.effects_volume) */
	return 0.75;
}

long config_integer(const char *name)
{
	(void)name;
	return 1024;
}

const char *config_string(const char *name)
{
	if (!strcmp(name, "audio.channels"))
		return test_config.channels;
	if (!strcmp(name, "audio.resampler"))
		return test_config.resampler;
	/* (audio.output_device) */
	return "default";
}

unsigned long config_changes(void)
{
	return test_config.changes;
}

void platform_log(const char *format, ...)
{
	va_list arguments;

	fputs("log: ", stderr);
	va_start(arguments, format);
	vfprintf(stderr, format, arguments);
	va_end(arguments);
	fputc('\n', stderr);
}

BOOL platform_sdl_initialize(void)
{
	return TRUE;
}

SDL_AudioDeviceID platform_audio_device(BOOL capture, const char *name)
{
	(void)capture;
	(void)name;
	return 1;
}

void voice_audio_mix(float *output, unsigned long frames)
{
	(void)output;
	(void)frames;
}

int SDL_GetAudioDeviceFormat(SDL_AudioDeviceID device, SDL_AudioSpec *spec, int *sample_frames)
{
	(void)device;
	(void)spec;
	(void)sample_frames;
	return 0;
}

/* (a device, so that the backend starts no clock thread: the harness mixes) */
SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID device, const SDL_AudioSpec *spec,
	SDL_AudioStreamCallback callback, void *userdata)
{
	static int opened;

	(void)device;
	(void)spec;
	(void)callback;
	(void)userdata;
	return (SDL_AudioStream *)&opened;
}

int SDL_PutAudioStreamData(SDL_AudioStream *stream, const void *data, int bytes)
{
	(void)stream;
	(void)data;
	(void)bytes;
	return 1;
}

int SDL_ResumeAudioStreamDevice(SDL_AudioStream *stream)
{
	(void)stream;
	return 1;
}

void SDL_DestroyAudioStream(SDL_AudioStream *stream)
{
	(void)stream;
}

const char *SDL_GetError(void)
{
	return "";
}

int SDL_SetHint(const char *name, const char *value)
{
	(void)name;
	(void)value;
	return 1;
}

/* ---------- the game */

#define TEST_SLOTS 32
#define TEST_BUFFERS 3
#define TEST_STREAMS 16384
#define TEST_PACKETS 262144
#define TEST_NOISE_BYTES 65536

/* a stream the game made. (One for every stream of a run: a packet given back late would find its stream's,
released, not another's) */
struct test_stream
{
	IDirectSoundStream *stream;
	unsigned long serial;
	unsigned long channels;
	BOOL adpcm, has_callback, paused, released;
	/* its packets: those submitted, and those given back (in the order they were submitted) */
	unsigned long submitted, completed;
	/* how many more its callback submits, one as each plays out: a sound going on */
	unsigned long refill;
};

struct test_packet
{
	struct test_stream *owner;
	unsigned long number;
	DWORD size;
	/* the words the backend writes */
	DWORD status, completed_size;
	unsigned long completions;
};

struct test_buffer
{
	LPDIRECTSOUNDBUFFER buffer;
	unsigned long block_bytes, blocks;
	BOOL adpcm;
};

static struct test_stream *test_streams, *test_slots[TEST_SLOTS];
static unsigned long test_stream_count;
static struct test_packet *test_packets;
static unsigned long test_packet_count;
static struct test_buffer test_buffers[TEST_BUFFERS];
static unsigned char test_noise[TEST_NOISE_BYTES];
static LPDIRECTSOUND test_sound;
static unsigned long test_played, test_flushed;
static float test_listener_position[3], test_listener_angle;
static unsigned long test_mix_count;

/* the game's calls: how many, and the longest */
static unsigned long test_calls, test_longest_call;
static const char *test_longest_call_name = "none";

static void test_call_made(const struct timespec *start, const struct timespec *end, const char *name)
{
	unsigned long microseconds = (unsigned long)((end->tv_sec - start->tv_sec) * 1000000L +
		(end->tv_nsec - start->tv_nsec) / 1000);

	test_calls++;
	if (microseconds > test_longest_call)
	{
		test_longest_call = microseconds;
		test_longest_call_name = name;
	}
}

/* a call of the game's into the backend, timed */
#define CALL(call) \
	do \
	{ \
		struct timespec call_start, call_end; \
		clock_gettime(CLOCK_MONOTONIC, &call_start); \
		call; \
		clock_gettime(CLOCK_MONOTONIC, &call_end); \
		test_call_made(&call_start, &call_end, #call); \
	} while (0)

static unsigned int test_random_state = 1;

static unsigned int test_random_bits(void)
{
	test_random_state ^= test_random_state << 13;
	test_random_state ^= test_random_state >> 17;
	test_random_state ^= test_random_state << 5;
	return test_random_state;
}

static unsigned long test_random_below(unsigned long count)
{
	return (unsigned long)(test_random_bits() % count);
}

/* -1 to 1 */
static float test_random_unit(void)
{
	return (float)(test_random_bits() >> 8) * (2.0f / 16777216.0f) - 1.0f;
}

/* a packet comes back to the game: once, in its stream's order, while its stream lives, never from a mix */
static void test_completed(struct test_packet *packet, DWORD status)
{
	struct test_stream *owner = packet->owner;

	if (test_mixing)
		test_fail("a packet was given back on the mixer's thread, in a mix");
	if (++packet->completions != 1)
	{
		test_fail("packet %lu of stream %lu was given back %lu times", packet->number, owner->serial,
			packet->completions);
	}
	if (owner->released)
	{
		test_fail("packet %lu of stream %lu was given back after the stream's release", packet->number,
			owner->serial);
	}
	if (packet->number != owner->completed)
	{
		test_fail("packet %lu of stream %lu was given back when its packet %lu was due", packet->number,
			owner->serial, owner->completed);
	}
	owner->completed++;
	if (packet->status != status)
		test_fail("a packet's status word is %lx and its callback's %lx", packet->status, status);
	if (status == XMEDIAPACKET_STATUS_SUCCESS)
	{
		if (packet->completed_size != packet->size)
			test_fail("a packet of %lu bytes played out with %lu", packet->size, packet->completed_size);
		test_played++;
	}
	else if (status == XMEDIAPACKET_STATUS_FLUSHED)
	{
		test_flushed++;
	}
	else
	{
		test_fail("a packet was given back with status %lx", status);
	}
	test_log("given back: stream %lu packet %lu %s\n", owner->serial, packet->number,
		status == XMEDIAPACKET_STATUS_SUCCESS ? "played" : "flushed");
}

/* (a packet's event, of a stream with no callback: the event is the packet) */
BOOL SetEvent(HANDLE event)
{
	struct test_packet *packet = (struct test_packet *)event;

	test_completed(packet, packet->status);
	return TRUE;
}

/* a packet of noise to a stream that accepts one (or whatever it says, to be refused) */
static void test_submit(struct test_stream *owner, BOOL whatever_it_says)
{
	struct test_packet *packet;
	XMEDIAPACKET input;
	DWORD status = 0, size;
	HRESULT result = S_OK;
	BOOL accepting, room = owner->submitted - owner->completed < MAXIMUM_STREAM_PACKETS;
	unsigned long offset;

	CALL(owner->stream->lpVtbl->GetStatus(owner->stream, &status));
	accepting = (status & XMO_STATUSF_ACCEPT_INPUT_DATA) != 0;
	if (accepting != room)
	{
		test_fail("stream %lu %s a packet while it holds %lu", owner->serial, accepting ? "accepts" : "refuses",
			owner->submitted - owner->completed);
	}
	if ((!accepting && !whatever_it_says) || test_packet_count == TEST_PACKETS)
		return;
	if (owner->adpcm)
		size = (DWORD)((1 + test_random_below(60)) * XBOX_ADPCM_BLOCK_BYTES * owner->channels);
	else
		size = (DWORD)((1 + test_random_below(3000)) * 2 * owner->channels);
	/* (now and then a packet of nothing) */
	if (!test_random_below(40))
		size = 0;
	offset = test_random_below(TEST_NOISE_BYTES - 12000);
	packet = &test_packets[test_packet_count];
	packet->owner = owner;
	packet->number = owner->submitted;
	packet->size = size;
	packet->status = 0x12345678UL;
	packet->completed_size = 0x12345678UL;
	packet->completions = 0;
	memset(&input, 0, sizeof(input));
	input.pvBuffer = test_noise + offset;
	input.dwMaxSize = size;
	input.pdwCompletedSize = &packet->completed_size;
	input.pdwStatus = &packet->status;
	input.pContext = packet;
	if (!owner->has_callback)
		input.hCompletionEvent = packet;
	/* (now and then with no memory to decode it into: it plays as a packet of nothing) */
	if (!test_random_below(60))
		test_allocation_fails = TRUE;
	CALL(result = owner->stream->lpVtbl->Process(owner->stream, &input, NULL));
	test_allocation_fails = FALSE;
	if (result == S_OK)
	{
		if (!room)
			test_fail("stream %lu took a packet beyond the %d it holds", owner->serial, MAXIMUM_STREAM_PACKETS);
		if (packet->status != XMEDIAPACKET_STATUS_PENDING || packet->completed_size != 0)
			test_fail("a packet a stream took is not pending");
		test_packet_count++;
		owner->submitted++;
	}
	else if (room || result != E_OUTOFMEMORY)
	{
		test_fail("stream %lu refused a packet (%lx) while it holds %lu", owner->serial, (unsigned long)result,
			owner->submitted - owner->completed);
	}
	test_log("packet: stream %lu, %lu bytes: %s\n", owner->serial, (unsigned long)size,
		result == S_OK ? "taken" : "refused");
}

static void test_callback(LPVOID stream_context, LPVOID packet_context, DWORD status)
{
	struct test_packet *packet = (struct test_packet *)packet_context;

	if (packet->owner != (struct test_stream *)stream_context)
		test_fail("a packet was given back with another stream's context");
	test_completed(packet, status);
	/* (as the game's callback does: the sound's next packet, unless the sound was stopped) */
	if (status == XMEDIAPACKET_STATUS_SUCCESS && packet->owner->refill)
	{
		packet->owner->refill--;
		test_submit(packet->owner, FALSE);
	}
}

static void test_stream_create(unsigned long slot)
{
	static const DWORD rates[4] = { 22050, 44100, 22050, 11025 };
	struct test_stream *owner;
	WAVEFORMATEX format;
	DSSTREAMDESC description;
	LPDIRECTSOUNDSTREAM stream = NULL;
	HRESULT result = DS_OK;
	BOOL no_memory;

	if (test_slots[slot] || test_stream_count == TEST_STREAMS)
		return;
	owner = &test_streams[test_stream_count];
	memset(owner, 0, sizeof(*owner));
	owner->serial = test_stream_count;
	owner->channels = test_random_below(3) ? 1 : 2;
	owner->adpcm = test_random_below(4) != 0;
	owner->has_callback = test_random_below(5) != 0;
	memset(&format, 0, sizeof(format));
	format.wFormatTag = owner->adpcm ? WAVE_FORMAT_XBOX_ADPCM : WAVE_FORMAT_PCM;
	format.nChannels = (unsigned short)owner->channels;
	format.nSamplesPerSec = rates[test_random_below(4)];
	format.wBitsPerSample = owner->adpcm ? 4 : 16;
	memset(&description, 0, sizeof(description));
	description.dwFlags = test_random_below(4) ? DSSTREAMCAPS_CTRL3D : 0;
	description.lpwfxFormat = &format;
	description.lpfnCallback = owner->has_callback ? test_callback : NULL;
	description.lpvContext = owner;
	/* (now and then with no memory for it) */
	no_memory = !test_random_below(50);
	test_allocation_fails = no_memory;
	CALL(result = IDirectSound_CreateSoundStream(test_sound, &description, &stream, NULL));
	test_allocation_fails = FALSE;
	test_log("stream %lu: %s\n", owner->serial, result == DS_OK ? "made" : "not made");
	if (result != (no_memory ? E_OUTOFMEMORY : DS_OK))
		test_fail("making a stream gave %lx", (unsigned long)result);
	if (result != DS_OK)
		return;
	owner->stream = stream;
	test_slots[slot] = owner;
	test_stream_count++;
}

/* one of the calls that set something of a stream */
static void test_stream_set(struct test_stream *owner)
{
	static const LONG levels[6] = { 0, 0, -300, -1200, -4000, DSBVOLUME_MIN };
	LPDIRECTSOUNDSTREAM stream = owner->stream;
	DSI3DL2BUFFER source;
	XMEDIAINFO information;
	LONG volumes[32];
	DWORD mask = (DWORD)(test_random_bits() & 0xfff), frequency = 0;
	ULONG references = 0;
	BOOL positioned;
	unsigned long index, choice = test_random_below(15);
	float x = test_random_unit(), y = test_random_unit(), z = test_random_unit(), approach;

	switch (choice)
	{
	case 0:
		index = test_random_below(4);
		if (index == 1)
			frequency = 22050;
		if (index == 2)
			frequency = 44100;
		if (index == 3)
			frequency = (DWORD)(4000 + test_random_below(60000));
		CALL(IDirectSoundStream_SetFrequency(stream, frequency));
		break;
	case 1:
		index = test_random_below(6);
		CALL(IDirectSoundStream_SetVolume(stream, levels[index]));
		break;
	case 2:
		CALL(IDirectSoundStream_SetMixBins(stream, mask));
		break;
	case 3:
		for (index = 0; index < 32; index++)
			volumes[index] = -(LONG)test_random_below(3000);
		CALL(IDirectSoundStream_SetMixBinVolumes(stream, mask, volumes));
		break;
	case 4:
		index = test_random_below(3);
		CALL(IDirectSoundStream_SetMode(stream, (DWORD)index, 0));
		break;
	case 5:
		CALL(IDirectSoundStream_SetPosition(stream, 8.0f * x, 2.0f * y, 8.0f * z, 0));
		break;
	case 6:
		CALL(IDirectSoundStream_SetMinDistance(stream, 0.5f + 2.0f * (x + 1.0f), 0));
		break;
	case 7:
		CALL(IDirectSoundStream_SetMaxDistance(stream, 10.0f + 45.0f * (x + 1.0f), 0));
		break;
	case 8:
		memset(&source, 0, sizeof(source));
		source.lDirect = -(LONG)test_random_below(1500);
		source.lDirectHF = -(LONG)test_random_below(1500);
		source.lRoom = -(LONG)test_random_below(2000);
		source.lRoomHF = -(LONG)test_random_below(1200);
		source.flRoomRolloffFactor = x + 1.0f;
		source.Obstruction.lHFLevel = -(LONG)test_random_below(2000);
		source.Obstruction.flLFRatio = 0.5f * (y + 1.0f);
		source.Occlusion.lHFLevel = -(LONG)test_random_below(2000);
		source.Occlusion.flLFRatio = 0.5f * (z + 1.0f);
		CALL(IDirectSoundStream_SetI3DL2Source(stream, &source, 0));
		break;
	case 9:
		/* (a pause, not often, and then its end) */
		if (owner->paused || !test_random_below(4))
		{
			owner->paused = !owner->paused;
			CALL(IDirectSoundStream_Pause(stream, owner->paused ? DSSTREAMPAUSE_PAUSE : 0));
		}
		break;
	case 10:
		CALL(IDirectSoundStream_SetVelocity(stream, 30.0f * x, 5.0f * y, 30.0f * z, 0));
		break;
	case 11:
		/* (out of range too, and an approach that is no number) */
		positioned = test_random_below(4) != 0;
		approach = 20.0f * z;
		if (!test_random_below(16))
			approach = (float)NAN;
		CALL(dsound_sdl_stream_set_stereo_position(stream, positioned, 1.5f * x, 12.0f * y, 2.0f * z, 0.75f + y,
			approach));
		break;
	case 12:
		CALL(IDirectSoundStream_SetConeAngles(stream, 90, 180, 0));
		CALL(IDirectSoundStream_SetConeOrientation(stream, x, y, z, 0));
		CALL(IDirectSoundStream_SetConeOutsideVolume(stream, -600, 0));
		break;
	case 13:
		memset(&information, 0, sizeof(information));
		CALL(stream->lpVtbl->GetInfo(stream, &information));
		CALL(stream->lpVtbl->Discontinuity(stream));
		test_log("stream %lu: takes %lu bytes at a time\n", owner->serial, (unsigned long)information.dwInputSize);
		break;
	default:
		CALL(references = stream->lpVtbl->AddRef(stream));
		if (references != 2)
			test_fail("a stream with one reference and another has %lu", (unsigned long)references);
		CALL(references = stream->lpVtbl->Release(stream));
		if (references != 1)
			test_fail("a stream with two references less one has %lu", (unsigned long)references);
		break;
	}
}

/* the game stops a stream's sound: every packet comes back before the call returns */
static void test_stream_flush(struct test_stream *owner)
{
	owner->refill = 0;
	if (test_random_below(2))
		CALL(owner->stream->lpVtbl->Flush(owner->stream));
	else
		CALL(DirectSoundStopStream(owner->stream));
	if (owner->submitted != owner->completed)
		test_fail("a flush left stream %lu with %lu packets", owner->serial, owner->submitted - owner->completed);
	test_log("stream %lu: flushed\n", owner->serial);
}

static void test_stream_status(struct test_stream *owner)
{
	unsigned long active = 0;

	CALL(active = DirectSoundGetStreamVoiceStatus(owner->stream));
	if ((active != 0) != (owner->submitted != owner->completed))
	{
		test_fail("stream %lu is %s with %lu packets", owner->serial, active ? "active" : "idle",
			owner->submitted - owner->completed);
	}
	test_log("stream %lu: %s\n", owner->serial, active ? "active" : "idle");
}

static void test_stream_release(unsigned long slot)
{
	struct test_stream *owner = test_slots[slot];
	ULONG references = 1;

	if (!owner)
		return;
	owner->refill = 0;
	CALL(references = owner->stream->lpVtbl->Release(owner->stream));
	if (references)
		test_fail("a stream released has %lu references", (unsigned long)references);
	if (owner->submitted != owner->completed)
		test_fail("a release left stream %lu with %lu packets", owner->serial, owner->submitted - owner->completed);
	owner->released = TRUE;
	owner->stream = NULL;
	test_slots[slot] = NULL;
	test_log("stream %lu: released\n", owner->serial);
}

/* the listener where the game has it (every frame, moved or not) */
static void test_listener_place(void)
{
	CALL(IDirectSound_SetPosition(test_sound, test_listener_position[0], test_listener_position[1],
		test_listener_position[2], 0));
	CALL(IDirectSound_SetOrientation(test_sound, sinf(test_listener_angle), 0.0f, cosf(test_listener_angle), 0.0f,
		1.0f, 0.0f, 0));
}

/* one of the other calls on the DirectSound object */
static void test_listener_set(void)
{
	static const DSI3DL2LISTENER rooms[3] =
	{
		{ -1000, -600, 0.0f, 1.49f, 0.83f, -2602, 0.007f, 200, 0.011f, 100.0f, 100.0f, 5000.0f },
		{ -400, -600, 0.0f, 2.5f, 0.83f, -2602, 0.007f, 200, 0.011f, 100.0f, 100.0f, 5000.0f },
		{ DSBVOLUME_MIN, 0, 0.0f, 1.49f, 0.83f, -2602, 0.007f, 200, 0.011f, 100.0f, 100.0f, 5000.0f },
	};
	DSCAPS caps;
	DWORD speakers = 0;
	unsigned long choice = test_random_below(7), index = test_random_below(3);
	float x = test_random_unit(), y = test_random_unit(), z = test_random_unit();

	switch (choice)
	{
	case 0:
		CALL(IDirectSound_SetVelocity(test_sound, 20.0f * x, 2.0f * y, 20.0f * z, 0));
		break;
	case 1:
		CALL(IDirectSound_SetDistanceFactor(test_sound, index ? 3.048f : -1.0f, 0));
		break;
	case 2:
		CALL(IDirectSound_SetRolloffFactor(test_sound, index ? 1.0f + 0.5f * x : -1.0f, 0));
		break;
	case 3:
	case 4:
		CALL(IDirectSound_SetI3DL2Listener(test_sound, &rooms[index], 0));
		break;
	case 5:
		memset(&caps, 0, sizeof(caps));
		CALL(IDirectSound_GetCaps(test_sound, &caps));
		CALL(IDirectSound_GetSpeakerConfig(test_sound, &speakers));
		test_log("speakers: %lx\n", (unsigned long)speakers);
		break;
	default:
		CALL(IDirectSound_SetMixBinHeadroom(test_sound, 0x3f, 0));
		CALL(IDirectSound_DownloadEffectsImage(test_sound, NULL, 0, NULL, NULL));
		CALL(DirectSoundUseFullHRTF());
		break;
	}
}

/* one of the calls on a buffer, or a buffer where there was none */
static void test_buffer_action(void)
{
	unsigned long which = test_random_below(TEST_BUFFERS);
	struct test_buffer *entry = &test_buffers[which];
	WAVEFORMATEX format;
	DSBUFFERDESC description;
	HRESULT result = DS_OK;
	ULONG references = 0;
	unsigned long choice = test_random_below(11), kind, blocks, start, length, offset;
	DWORD bytes;

	if (!entry->buffer)
	{
		entry->adpcm = test_random_below(2) != 0;
		memset(&format, 0, sizeof(format));
		format.wFormatTag = entry->adpcm ? WAVE_FORMAT_XBOX_ADPCM : WAVE_FORMAT_PCM;
		format.nChannels = (unsigned short)(1 + test_random_below(2));
		format.nSamplesPerSec = test_random_below(2) ? 22050 : 44100;
		format.wBitsPerSample = 16;
		memset(&description, 0, sizeof(description));
		description.lpwfxFormat = &format;
		if (test_random_below(2))
			CALL(result = DirectSoundCreateBuffer(&description, &entry->buffer));
		else
			CALL(result = IDirectSound_CreateSoundBuffer(test_sound, &description, &entry->buffer, NULL));
		entry->block_bytes = format.nChannels * (entry->adpcm ? XBOX_ADPCM_BLOCK_BYTES : 2);
		entry->blocks = 0;
		test_log("buffer %lu: made (%lx)\n", which, (unsigned long)result);
		if (result != DS_OK)
		{
			test_fail("making a buffer gave %lx", (unsigned long)result);
			entry->buffer = NULL;
		}
		return;
	}
	switch (choice)
	{
	case 0:
	case 1:
		blocks = 1 + test_random_below(entry->adpcm ? 40 : 4000);
		bytes = (DWORD)(blocks * entry->block_bytes);
		offset = test_random_below(TEST_NOISE_BYTES - 16000);
		/* (now and then not a whole number of blocks, which is refused, or none) */
		kind = test_random_below(12);
		if (kind == 0)
			bytes++;
		if (kind == 1)
		{
			blocks = 0;
			bytes = 0;
		}
		CALL(result = IDirectSoundBuffer_SetBufferData(entry->buffer, bytes ? test_noise + offset : NULL, bytes));
		if (result != (kind == 0 ? DSERR_INVALIDCALL : DS_OK))
			test_fail("a buffer's data of %lu bytes gave %lx", (unsigned long)bytes, (unsigned long)result);
		if (result == DS_OK)
			entry->blocks = blocks;
		break;
	case 2:
	case 3:
		kind = test_random_below(2);
		CALL(result = IDirectSoundBuffer_Play(entry->buffer, 0, 0, kind ? DSBPLAY_LOOPING : 0));
		break;
	case 4:
		CALL(result = IDirectSoundBuffer_Stop(entry->buffer));
		break;
	case 5:
		/* (within the data, at its end, past it, and not at a block) */
		bytes = (DWORD)(test_random_below(entry->blocks + 2) * entry->block_bytes);
		if (!test_random_below(8))
			bytes++;
		CALL(result = IDirectSoundBuffer_SetCurrentPosition(entry->buffer, bytes));
		break;
	case 6:
		start = test_random_below(entry->blocks + 2);
		length = test_random_below(entry->blocks + 2);
		CALL(result = IDirectSoundBuffer_SetLoopRegion(entry->buffer, (DWORD)(start * entry->block_bytes),
			(DWORD)(length * entry->block_bytes)));
		break;
	case 7:
		CALL(result = IDirectSoundBuffer_SetPitch(entry->buffer, (LONG)test_random_below(8192) - 4096));
		break;
	case 8:
		CALL(result = IDirectSoundBuffer_SetVolume(entry->buffer, -(LONG)test_random_below(2000)));
		break;
	case 9:
		CALL(references = IDirectSoundBuffer_Release(entry->buffer));
		if (references)
			test_fail("a buffer released has %lu references", (unsigned long)references);
		entry->buffer = NULL;
		break;
	default:
		CALL(result = IDirectSoundBuffer_Play(entry->buffer, 0, 0, DSBPLAY_LOOPING));
		break;
	}
	if (result != DS_OK && result != DSERR_INVALIDCALL)
		test_fail("a buffer's call gave %lx", (unsigned long)result);
	test_log("buffer %lu: call %lu (%lx)\n", which, choice, (unsigned long)result);
}

/* the user changes a setting (Settings > Audio): DirectSoundDoWork reads them again */
static void test_settings_change(void)
{
	static const char *const resamplers[3] = { "xbox", "sinc", "linear" };
	static const double volumes[3] = { 1.0, 0.5, 0.8 };

	switch (test_random_below(5))
	{
	case 0:
		test_config.volume = volumes[test_random_below(3)];
		break;
	case 1:
		test_config.reverb = !test_config.reverb;
		break;
	case 2:
		test_config.hrtf = !test_config.hrtf;
		break;
	case 3:
		test_config.stereo_doppler = !test_config.stereo_doppler;
		break;
	default:
		test_config.resampler = resamplers[test_random_below(3)];
		break;
	}
	test_config.changes++;
}

/* one thing the game does, on a stream more often than not */
static void test_action(void)
{
	unsigned long slot = test_random_below(TEST_SLOTS);
	struct test_stream *owner = test_slots[slot];
	unsigned long choice = test_random_below(100), count;

	if (choice < 6)
	{
		test_buffer_action();
	}
	else if (choice < 12)
	{
		test_listener_set();
	}
	else if (choice < 14)
	{
		/* (the game commits before it starts a sound, too) */
		CALL(IDirectSound_CommitDeferredSettings(test_sound));
	}
	else if (!owner)
	{
		if (choice < 70)
			test_stream_create(slot);
	}
	else if (choice < 40)
	{
		/* a sound starts or goes on: packets, and how many more as they play out */
		owner->refill = test_random_below(4);
		for (count = 1 + test_random_below(3); count; count--)
			test_submit(owner, !test_random_below(16));
	}
	else if (choice < 75)
	{
		test_stream_set(owner);
	}
	else if (choice < 85)
	{
		test_stream_flush(owner);
	}
	else if (choice < 93)
	{
		test_stream_status(owner);
	}
	else if (choice < 96)
	{
		/* (all the packets a stream holds, and two more, which it refuses) */
		for (count = 0; count < MAXIMUM_STREAM_PACKETS + 2; count++)
			test_submit(owner, TRUE);
	}
	else
	{
		test_stream_release(slot);
	}
}

/* a frame of the game's: DirectSoundDoWork, the listener, what the game does, and the commit that ends it */
static void test_frame(unsigned long actions)
{
	if (!test_random_below(40))
		test_settings_change();
	CALL(DirectSoundDoWork());
	if (test_random_below(2))
	{
		test_listener_position[0] += 0.5f * test_random_unit();
		test_listener_position[2] += 0.5f * test_random_unit();
		test_listener_angle += 0.2f * test_random_unit();
	}
	test_listener_place();
	for (; actions; actions--)
		test_action();
	CALL(IDirectSound_CommitDeferredSettings(test_sound));
}

/* a mix on this thread, its samples to the replay's record */
static void test_mix(unsigned long frames)
{
	static float output[MIX_CHUNK_FRAMES * MAXIMUM_OUTPUT_CHANNELS];
	unsigned long sample;

	test_mixing = 1;
	mix(output, frames);
	test_mixing = 0;
	test_mix_count++;
	/* (a sample that is no number makes every sample after it one, under the lock and through the queue alike) */
	for (sample = 0; sample < frames * output_channels; sample++)
	{
		if (!isfinite(output[sample]))
		{
			test_fail("mix %lu has a sample that is no number: the samples after it compare nothing", test_mix_count);
			break;
		}
	}
	if (test_pcm_file)
		fwrite(output, sizeof(float), frames * output_channels, test_pcm_file);
	test_log("mix %lu: %lu frames\n", test_mix_count, frames);
}

/* (with the queue, and nothing of the game's on its way to the mixer) the mixer's voices are the game's
streams, each with the packets the game counts and the parameters it set, its buffers the game's as the calls
left them, and its listener and settings the game's */
static void test_compare_sides(void)
{
	struct queued_stream *queued, *counted;
	struct queued_buffer *queued_buffer, *counted_buffer;
	struct sdl_stream *voice, *sought;
	struct sdl_buffer *buffer, *sought_buffer;
	struct voice_parameters probe;
	unsigned long place = 0, of_game, of_mixer;
	BOOL matched = TRUE, found;

	pthread_mutex_lock(&mixer_lock);
	voice = streams;
	for (queued = queued_streams; queued && matched; queued = queued->next, place++)
	{
		if (queued->add_pending || queued->remove_pending || queued->flush_pending || queued->unsent ||
			queued->completes_pending || queued->wanted_changed)
		{
			test_fail("the game's stream %lu has something for the mixer still, with nothing held back (to be "
				"added %d, removed %d, flushed %d, %lu packets unsent, %lu completed, parameters %d)", place,
				(int)queued->add_pending, (int)queued->remove_pending, (int)queued->flush_pending, queued->unsent,
				queued->completes_pending, (int)queued->wanted_changed);
			matched = FALSE;
		}
		else if (voice != &queued->voice)
		{
			/* (which it is: the same voices in another order, or other voices) */
			of_game = of_mixer = 0;
			found = FALSE;
			for (counted = queued_streams; counted; counted = counted->next)
				of_game++;
			for (sought = streams; sought; sought = sought->next)
			{
				of_mixer++;
				if (sought == &queued->voice)
					found = TRUE;
			}
			test_fail("the mixer's voices are not the game's streams: the game has %lu and the mixer %lu, and the "
				"game's stream %lu (newest first) %s", of_game, of_mixer, place,
				found ? "is at another place in the mixer's list: the order differs" : "is not in the mixer's list");
			matched = FALSE;
		}
		else
		{
			if (voice->packet_count != queued->packet_count)
			{
				test_fail("the voice of the game's stream %lu holds %lu packets and the game counts %lu", place,
					voice->packet_count, queued->packet_count);
			}
			memset(&probe, 0, sizeof(probe));
			VOICE_PARAMETERS_COPY(&probe, voice);
			if (memcmp(&probe, &queued->wanted, sizeof(probe)))
				test_fail("the parameters of the voice of the game's stream %lu are not the ones the game set", place);
			voice = voice->next;
		}
	}
	if (matched && voice)
		test_fail("the mixer has a voice more than the game's %lu streams", place);
	matched = TRUE;
	place = 0;
	buffer = buffers;
	for (queued_buffer = queued_buffers; queued_buffer && matched; queued_buffer = queued_buffer->next, place++)
	{
		if (queued_buffer->add_pending || queued_buffer->remove_pending || queued_buffer->wanted.flags)
		{
			test_fail("the game's buffer %lu has something for the mixer still, with nothing held back (to be "
				"added %d, removed %d, changes %lu)", place, (int)queued_buffer->add_pending,
				(int)queued_buffer->remove_pending, queued_buffer->wanted.flags);
			matched = FALSE;
		}
		else if (buffer != &queued_buffer->voice)
		{
			of_game = of_mixer = 0;
			found = FALSE;
			for (counted_buffer = queued_buffers; counted_buffer; counted_buffer = counted_buffer->next)
				of_game++;
			for (sought_buffer = buffers; sought_buffer; sought_buffer = sought_buffer->next)
			{
				of_mixer++;
				if (sought_buffer == &queued_buffer->voice)
					found = TRUE;
			}
			test_fail("the mixer's buffers are not the game's: the game has %lu and the mixer %lu, and the game's "
				"buffer %lu (newest first) %s", of_game, of_mixer, place,
				found ? "is at another place in the mixer's list: the order differs" : "is not in the mixer's list");
			matched = FALSE;
		}
		else
		{
			if (buffer->frames != queued_buffer->frames || buffer->loop_start != queued_buffer->loop_start ||
				buffer->loop_end != queued_buffer->loop_end || buffer->looping != queued_buffer->looping)
			{
				test_fail("the game's buffer %lu is not as its calls left it: %lu frames, a loop from %lu to %lu, "
					"looping %d with the mixer; %lu, %lu to %lu, %d with the game", place, buffer->frames,
					buffer->loop_start, buffer->loop_end, (int)buffer->looping, queued_buffer->frames,
					queued_buffer->loop_start, queued_buffer->loop_end, (int)queued_buffer->looping);
			}
			buffer = buffer->next;
		}
	}
	if (matched && buffer)
		test_fail("the mixer has a buffer more than the game's %lu", place);
	if (memcmp(&listener, &mixer_wanted.listener, sizeof(listener)))
		test_fail("the mixer's listener is not the game's");
	if (environment_serial != mixer_wanted.environment_serial)
		test_fail("the mixer's environment is not the game's");
	if (master_volume != mixer_wanted.settings.master_volume ||
		reverb_enabled != mixer_wanted.settings.reverb_enabled ||
		stereo_doppler_enabled != mixer_wanted.settings.stereo_doppler_enabled ||
		hrtf_enabled != mixer_wanted.settings.hrtf_enabled ||
		(int)resampler_mode != mixer_wanted.settings.resampler_mode)
		test_fail("the mixer's settings are not the game's");
	pthread_mutex_unlock(&mixer_lock);
}

/* the packets the game's streams still hold */
static unsigned long test_outstanding(void)
{
	unsigned long slot, count = 0;

	for (slot = 0; slot < TEST_SLOTS; slot++)
	{
		if (test_slots[slot])
			count += test_slots[slot]->submitted - test_slots[slot]->completed;
	}
	return count;
}

/* the sounds go on no longer than the packets their streams hold */
static void test_refills_end(void)
{
	unsigned long slot;

	for (slot = 0; slot < TEST_SLOTS; slot++)
	{
		if (test_slots[slot])
			test_slots[slot]->refill = 0;
	}
}

static void test_start(BOOL lock, const char *channels, unsigned int seed)
{
	unsigned long index;

	test_config.lock = lock;
	test_config.channels = channels;
	test_random_state = seed ? seed : 1;
	test_streams = calloc(TEST_STREAMS, sizeof(*test_streams));
	test_packets = calloc(TEST_PACKETS, sizeof(*test_packets));
	if (!test_streams || !test_packets)
	{
		fprintf(stderr, "out of memory\n");
		exit(2);
	}
	for (index = 0; index < TEST_NOISE_BYTES; index++)
		test_noise[index] = (unsigned char)(test_random_bits() >> 11);
	CALL(DirectSoundCreate(NULL, &test_sound, NULL));
	if (mixer_queued != !lock)
		test_fail("the backend did not start %s", lock ? "with the lock" : "with the queue");
}

/* the game closes its sound: every stream and buffer released, then the DirectSound object */
static void test_finish(void)
{
	unsigned long index;
	ULONG references = 1;

	for (index = 0; index < TEST_SLOTS; index++)
		test_stream_release(index);
	for (index = 0; index < TEST_BUFFERS; index++)
	{
		if (test_buffers[index].buffer)
		{
			CALL(references = IDirectSoundBuffer_Release(test_buffers[index].buffer));
			test_buffers[index].buffer = NULL;
		}
	}
	CALL(references = IDirectSound_Release(test_sound));
	if (references)
		test_fail("the DirectSound object released has %lu references", (unsigned long)references);
}

/* (with no thread but this one left) nothing was lost, and nothing is left */
static void test_final_checks(void)
{
	unsigned long index, lost = 0;

	for (index = 0; index < test_packet_count; index++)
	{
		if (test_packets[index].completions != 1)
			lost++;
	}
	if (lost)
		test_fail("%lu of %lu packets were not given back exactly once", lost, test_packet_count);
	if (streams || buffers)
		test_fail("the mixer still has a voice or a buffer");
	if (mixer_queued)
	{
		if (queued_streams || queued_buffers)
			test_fail("the game's side still has a stream or a buffer");
		if (mixer_queue.owed)
			test_fail("%lu blocks never came back from the mixer", mixer_queue.owed);
		if (mixer_queue.written != mixer_queue.taken)
			test_fail("%u commands were never taken", mixer_queue.written - mixer_queue.taken);
		if (mixer_queue.faults)
			test_fail("the mixer met %u things that cannot happen", mixer_queue.faults);
	}
	if (test_live_blocks)
		test_fail("%d blocks of the backend's were never freed", test_live_blocks);
	if (test_mixer_allocations)
		test_fail("%u allocations or frees were made in a mix", test_mixer_allocations);
}

/* ---------- the same calls, the same samples */

static int test_replay(BOOL lock, const char *channels, unsigned int seed, unsigned long frames,
	const char *pcm_name, const char *log_name)
{
	static const unsigned long lengths[8] = { 1, 37, 240, 333, 480, 512, 1023, 1024 };
	unsigned long frame, mixes, index;
	unsigned long wait_count = 0, wait_microseconds = 0, wait_longest = 0;

	test_pcm_file = fopen(pcm_name, "wb");
	test_log_file = fopen(log_name, "w");
	if (!test_pcm_file || !test_log_file)
	{
		fprintf(stderr, "cannot write %s or %s\n", pcm_name, log_name);
		return 2;
	}
	test_start(lock, channels, seed);
	for (frame = 0; frame < frames; frame++)
	{
		test_frame(test_random_below(20));
		/* no mix, one or a few before the next frame; one at least every third frame, so that the ring never
		fills (what is held back goes later, and the calls would no longer be the same commands) */
		mixes = test_random_below(4);
		if (!mixes && frame % 3 == 2)
			mixes = 1;
		for (index = 0; index < mixes; index++)
		{
			test_mix(lengths[test_random_below(8)]);
			if (!index && !lock)
				test_compare_sides();
		}
	}
	/* the sounds play out, the game closes its sound, and the mixer runs on */
	test_refills_end();
	for (frame = 0; frame < 40; frame++)
	{
		CALL(DirectSoundDoWork());
		CALL(IDirectSound_CommitDeferredSettings(test_sound));
		test_mix(1024);
	}
	test_finish();
	for (index = 0; index < 4; index++)
		test_mix(512);
	test_final_checks();
	dsound_mixer_wait_statistics(&wait_count, &wait_microseconds, &wait_longest);
	if (wait_count)
		test_fail("%lu calls waited for the mixer's lock on the one thread", wait_count);
	if (!lock && mixer_queue.deferred)
	{
		test_fail("the script filled the ring (%lu times something was held back): its calls were not compared",
			mixer_queue.deferred);
	}
	fclose(test_pcm_file);
	fclose(test_log_file);
	printf("%lu frames, %lu calls, %lu mixes, %lu streams, %lu packets (%lu played out, %lu flushed)\n", frames,
		test_calls, test_mix_count, test_stream_count, test_packet_count, test_played, test_flushed);
	return test_failures ? 3 : 0;
}

/* ---------- two threads */

static unsigned int test_mixer_stop, test_mixer_stall, test_mixer_idle, test_mixer_mixes;

/* the mixer, as SDL's audio thread runs it: mix after mix, with pauses of several lengths between, and none
while the game's thread has it stalled */
static void *test_mixer_thread(void *parameter)
{
	static const unsigned long lengths[4] = { 256, 480, 512, 1024 };
	static float output[MIX_CHUNK_FRAMES * MAXIMUM_OUTPUT_CHANNELS];
	struct sdl_stream *stream;
	unsigned int state = 0x9e3779b9u, rest;

	(void)parameter;
	while (!__atomic_load_n(&test_mixer_stop, __ATOMIC_ACQUIRE))
	{
		if (__atomic_load_n(&test_mixer_stall, __ATOMIC_ACQUIRE))
		{
			__atomic_store_n(&test_mixer_idle, 1, __ATOMIC_RELEASE);
			usleep(200);
			continue;
		}
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		test_mixing = 1;
		mix(output, lengths[(state >> 8) % 4]);
		test_mixing = 0;
		/* (no voice was sent more packets than it has room for) */
		pthread_mutex_lock(&mixer_lock);
		for (stream = streams; stream; stream = stream->next)
		{
			if (stream->packet_count > MAXIMUM_STREAM_PACKETS)
				test_fail("a voice holds %lu packets", stream->packet_count);
		}
		pthread_mutex_unlock(&mixer_lock);
		__atomic_fetch_add(&test_mixer_mixes, 1, __ATOMIC_RELEASE);
		rest = (state >> 16) % 8;
		if (rest == 0)
			usleep(1000);
		else if (rest == 1)
			usleep(100);
		else if (rest < 5)
			sched_yield();
	}
	return NULL;
}

/* (DirectSoundDoWork on another thread while the game's waits for it, as sdl_platform.c's swap sound thread
runs it) */
static void *test_work_thread(void *parameter)
{
	(void)parameter;
	CALL(DirectSoundDoWork());
	return NULL;
}

/* (the test's own waiting, between the game's calls: for the mixer to have mixed again) */
static void test_wait_for_a_mix(void)
{
	unsigned int mixes = __atomic_load_n(&test_mixer_mixes, __ATOMIC_ACQUIRE);
	unsigned long waited;

	for (waited = 0; waited < 20000 && __atomic_load_n(&test_mixer_mixes, __ATOMIC_ACQUIRE) == mixes; waited += 100)
		usleep(100);
}

/* (the test's own waiting) commits until nothing more is held back and the mixer has taken everything; FALSE if
the mixer never does */
static BOOL test_quiesce(void)
{
	unsigned long tries, waited, deferred;

	for (tries = 0; tries < 500; tries++)
	{
		deferred = mixer_queue.deferred;
		CALL(IDirectSound_CommitDeferredSettings(test_sound));
		for (waited = 0; __atomic_load_n(&mixer_queue.taken, __ATOMIC_ACQUIRE) != mixer_queue.written; waited += 200)
		{
			if (waited >= 20000000)
				return FALSE;
			usleep(200);
		}
		if (mixer_queue.deferred == deferred)
			return TRUE;
	}
	return FALSE;
}

static int test_stress(unsigned int seed, unsigned long frames)
{
	pthread_t mixer, worker;
	unsigned long frame, index, waited, deferred, stalls = 0, comparisons = 0;
	unsigned long wait_count = 0, wait_microseconds = 0, wait_longest = 0;

	test_start(FALSE, "stereo", seed);
	pthread_create(&mixer, NULL, test_mixer_thread, NULL);
	for (frame = 0; frame < frames; frame++)
	{
		if (frame % 200 == 100)
		{
			/* the mixer takes nothing (a device that stalls) until the ring is full, and for ten frames more */
			deferred = mixer_queue.deferred;
			__atomic_store_n(&test_mixer_idle, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&test_mixer_stall, 1, __ATOMIC_RELEASE);
			for (waited = 0; waited < 20000000 && !__atomic_load_n(&test_mixer_idle, __ATOMIC_ACQUIRE); waited += 200)
				usleep(200);
			for (index = 0; index < 2000 && mixer_queue.deferred == deferred; index++)
				test_frame(20);
			if (mixer_queue.deferred == deferred)
				test_fail("the ring never filled while the mixer took nothing");
			for (index = 0; index < 10; index++)
				test_frame(20);
			__atomic_store_n(&test_mixer_stall, 0, __ATOMIC_RELEASE);
			stalls++;
		}
		if (!test_random_below(16))
		{
			pthread_create(&worker, NULL, test_work_thread, NULL);
			pthread_join(worker, NULL);
		}
		test_frame(test_random_below(20));
		/* (most frames a mix apart, so that packets play out; some with none between) */
		if (test_random_below(8))
			test_wait_for_a_mix();
		if (frame % 50 == 49)
		{
			if (!test_quiesce())
			{
				test_fail("the mixer did not take what the game sent it");
			}
			else
			{
				test_compare_sides();
				comparisons++;
			}
		}
	}
	dsound_mixer_wait_statistics(&wait_count, &wait_microseconds, &wait_longest);
	if (wait_count)
	{
		test_fail("%lu of the game's calls waited for the mixer's lock (%lu microseconds, the longest %lu)",
			wait_count, wait_microseconds, wait_longest);
	}
	/* the sounds play out for a while, and the game closes its sound with the mixer running */
	test_refills_end();
	for (index = 0; index < 20; index++)
	{
		CALL(DirectSoundDoWork());
		CALL(IDirectSound_CommitDeferredSettings(test_sound));
		test_wait_for_a_mix();
	}
	test_finish();
	if (test_live_blocks)
		test_fail("%d blocks were left when the game had closed its sound, the mixer running", test_live_blocks);
	__atomic_store_n(&test_mixer_stop, 1, __ATOMIC_RELEASE);
	pthread_join(mixer, NULL);
	test_final_checks();
	if (!test_played || !test_flushed)
	{
		test_fail("%lu packets played out and %lu were flushed: one of the two was never tested", test_played,
			test_flushed);
	}
	printf("%lu frames, %lu calls, %u mixes, %lu streams, %lu packets (%lu played out, %lu flushed), the mixer "
		"stalled %lu times (%lu times something was held back), the two sides compared %lu times\n", frames,
		test_calls, test_mixer_mixes, test_stream_count, test_packet_count, test_played, test_flushed, stalls,
		mixer_queue.deferred, comparisons);
	return test_failures ? 3 : 0;
}

/* ---------- no call waits */

static unsigned int test_lock_held, test_lock_release;

/* a mix that does not end: the mixer's lock, held */
static void *test_holder_thread(void *parameter)
{
	(void)parameter;
	pthread_mutex_lock(&mixer_lock);
	__atomic_store_n(&test_lock_held, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&test_lock_release, __ATOMIC_ACQUIRE))
		usleep(500);
	pthread_mutex_unlock(&mixer_lock);
	return NULL;
}

/* (a call that waits for the lock never returns: the alarm ends the test) */
static void test_alarm(int number)
{
	static const char text[] = "a call of the game's waited for the mixer's lock until the alarm\n";

	(void)number;
	if (write(1, text, sizeof(text) - 1) < 0)
		_exit(1);
	_exit(1);
}

static int test_held(BOOL lock, unsigned long calls, unsigned long bound, unsigned int seconds)
{
	pthread_t holder;
	unsigned long index, slot, held_calls, longest, deferred, outstanding;
	unsigned long wait_count = 0, wait_microseconds = 0, wait_longest = 0;
	const char *longest_name;

	signal(SIGALRM, test_alarm);
	pthread_create(&holder, NULL, test_holder_thread, NULL);
	while (!__atomic_load_n(&test_lock_held, __ATOMIC_ACQUIRE))
		usleep(100);
	alarm(seconds);
	test_start(lock, "stereo", 0x51ed270bu);
	/* (the sound's start, with its tables, is not a call the game makes while it plays) */
	test_calls = 0;
	test_longest_call = 0;
	while (test_calls < calls)
		test_frame(20);
	alarm(0);
	held_calls = test_calls;
	longest = test_longest_call;
	longest_name = test_longest_call_name;
	if (longest > bound)
		test_fail("a call took %lu microseconds with the mixer's lock held: %s", longest, longest_name);
	dsound_mixer_wait_statistics(&wait_count, &wait_microseconds, &wait_longest);
	if (wait_count)
		test_fail("%lu calls were counted as waiting for the mixer's lock", wait_count);
	deferred = mixer_queue.deferred;
	if (!deferred)
		test_fail("the ring never filled: no call was made with the ring full");
	/* the mix ends, and the mixer runs (on this thread, between the game's frames): it takes everything, held
	back or not, and plays it */
	__atomic_store_n(&test_lock_release, 1, __ATOMIC_RELEASE);
	pthread_join(holder, NULL);
	test_refills_end();
	for (slot = 0; slot < TEST_SLOTS; slot++)
	{
		struct test_stream *owner = test_slots[slot];

		if (!owner)
			continue;
		if (owner->paused)
		{
			owner->paused = FALSE;
			CALL(IDirectSoundStream_Pause(owner->stream, 0));
		}
		/* (fast: the packets held are minutes of sound) */
		CALL(IDirectSoundStream_SetFrequency(owner->stream, 96000));
	}
	for (index = 0; index < 3000 && test_outstanding(); index++)
	{
		CALL(IDirectSound_CommitDeferredSettings(test_sound));
		test_mix(1024);
		CALL(DirectSoundDoWork());
	}
	outstanding = test_outstanding();
	if (outstanding)
		test_fail("%lu packets never played out once the mixer ran", outstanding);
	/* (a commit that holds nothing back, and a mix: nothing is on its way) */
	index = mixer_queue.deferred;
	CALL(IDirectSound_CommitDeferredSettings(test_sound));
	test_mix(64);
	if (!lock && mixer_queue.deferred == index)
		test_compare_sides();
	test_finish();
	test_final_checks();
	if (!test_played)
		test_fail("no packet played out once the mixer ran");
	printf("%lu calls with the mixer's lock held and no mixer running, the longest %lu microseconds (%s); "
		"something was held back %lu times; then the mixer ran and %lu packets played out, %lu flushed\n",
		held_calls, longest, longest_name, deferred, test_played, test_flushed);
	return test_failures ? 3 : 0;
}

int main(int argc, char **argv)
{
	if (argc == 8 && !strcmp(argv[1], "replay"))
	{
		return test_replay(!strcmp(argv[2], "lock"), argv[3], (unsigned int)strtoul(argv[4], NULL, 0),
			strtoul(argv[5], NULL, 0), argv[6], argv[7]);
	}
	if (argc == 4 && !strcmp(argv[1], "stress"))
		return test_stress((unsigned int)strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
	if (argc == 6 && !strcmp(argv[1], "held"))
	{
		return test_held(!strcmp(argv[2], "lock"), strtoul(argv[3], NULL, 0), strtoul(argv[4], NULL, 0),
			(unsigned int)strtoul(argv[5], NULL, 0));
	}
	fprintf(stderr, "usage: replay lock|queue stereo|5.1 seed frames pcm log | stress seed frames | "
		"held lock|queue calls microseconds seconds\n");
	return 2;
}
'''

# as the platform layer is compiled, for this machine: no fused multiply-add, no fast maths
FLAGS = ["-std=gnu11", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv", "-pthread"]


def compiled(command):
    result = subprocess.run(command, capture_output=True, text=True, errors="replace")
    if result.returncode:
        sys.stderr.write(result.stderr)
        raise RuntimeError("does not compile: " + " ".join(command))


def built(cc, work, name, backend, flags):
    """The backend and the harness as one program."""
    unit = work / (name + ".c")
    unit.write_text(backend + HARNESS, encoding="latin-1")
    executable = work / (name + ".exe")
    compiled([cc, *FLAGS, *flags, "-I", str(work), str(unit), "-o", str(executable), "-lm"])
    return executable


def ran(command, timeout=600):
    """A program's exit status (None if it did not end in time), what it printed and what it logged."""
    try:
        result = subprocess.run(command, capture_output=True, text=True, errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, "did not end in %d seconds" % timeout, ""
    # (a ThreadSanitizer older than the kernel's address randomisation cannot place its shadow memory: once
    # more with the randomisation off)
    if "unexpected memory mapping" in result.stderr and command[0] != "setarch":
        return ran(["setarch", platform.machine(), "-R", *command], timeout)
    return result.returncode, result.stdout.strip(), result.stderr.strip()


def summary(printed):
    """A case's own line of what it did: the last it printed."""
    return printed.splitlines()[-1] if printed else "no output"


def explained(status, sanitizer=None):
    """What a case's exit status says of how it ended (the harness's main and test_alarm)."""
    if status is None:
        return "it did not end in time"
    if status < 0:
        return "signal %d ended it" % -status
    if status == 1 and sanitizer == "address":
        return "exit status 1: AddressSanitizer's report above, or a call waited for the mixer's lock until the alarm"
    return {
        0: "exit status 0: no fault",
        1: "exit status 1: a call waited for the mixer's lock until the alarm ended the case",
        2: "exit status 2: the case could not start",
        3: "exit status 3: the faults above, each on a line that starts FAULT",
    }.get(status, "exit status %d, none of the harness's own: a sanitizer's report or a crash, above" % status)


def replayed(executable, work, mode, channels, seed, frames):
    """The script replayed under the lock or through the queue: exit status, output, samples, what happened."""
    pcm, log = work / (mode + ".pcm"), work / (mode + ".log")
    for path in (pcm, log):
        if path.exists():
            path.unlink()
    status, printed, logged = ran([str(executable), "replay", mode, channels, str(seed), str(frames), str(pcm),
                                   str(log)])
    return (status, (printed + "\n" + logged).strip(), pcm.read_bytes() if pcm.exists() else b"",
            log.read_text(errors="replace") if log.exists() else "", summary(printed))


def told_apart(lock, queue):
    """Where the queue's replay differs from the lock's (what happened first, then the samples), or None."""
    lock_lines, queue_lines = lock[3].splitlines(), queue[3].splitlines()
    for number, (under_lock, through_queue) in enumerate(zip(lock_lines, queue_lines)):
        if under_lock != through_queue:
            return "line %d of what happened is %r under the lock and %r through the queue" % (
                number + 1, under_lock, through_queue)
    if len(lock_lines) != len(queue_lines):
        return "%d things happened under the lock and %d through the queue" % (len(lock_lines), len(queue_lines))
    lock_samples, queue_samples = lock[2], queue[2]
    if lock_samples == queue_samples:
        return None
    if len(lock_samples) != len(queue_samples):
        return "%d bytes of samples under the lock and %d through the queue" % (len(lock_samples), len(queue_samples))
    position = 0
    while lock_samples[position:position + 65536] == queue_samples[position:position + 65536]:
        position += 65536
    while lock_samples[position] == queue_samples[position]:
        position += 1
    sample = position // 4
    under_lock, = struct.unpack_from("<f", lock_samples, sample * 4)
    through_queue, = struct.unpack_from("<f", queue_samples, sample * 4)
    return "sample %d of %d is %.9g under the lock and %.9g through the queue" % (
        sample, len(lock_samples) // 4, under_lock, through_queue)


def run(cc):
    backend = backend_source()
    if "static void mixer_queue_take(void)" not in backend or 'config_boolean("debug.mixer_lock")' not in backend:
        raise LookupError("the backend no longer has a queue that debug.mixer_lock turns off")
    # (every case runs, whatever the ones before it found: one run says all that is wrong)
    failed = 0
    with tempfile.TemporaryDirectory(prefix="halo-audio-queue-") as directory:
        work = Path(directory)
        for name, text in HEADERS.items():
            (work / name).parent.mkdir(parents=True, exist_ok=True)
            (work / name).write_text(text)
        plain = built(cc, work, "plain", backend, ["-O2"])

        # the same calls, the same samples
        for channels, seed in (("stereo", 1), ("5.1", 2)):
            lock = replayed(plain, work, "lock", channels, seed, REPLAY_FRAMES)
            queue = replayed(plain, work, "queue", channels, seed, REPLAY_FRAMES)
            difference = told_apart(lock, queue)
            if lock[0] != 0 or queue[0] != 0 or difference:
                print(lock[1])
                print(queue[1])
                print("FAIL: the calls through the queue are not the calls under the lock (%s; under the lock, %s; "
                      "through the queue, %s; %s)" % (
                          channels, explained(lock[0]), explained(queue[0]), difference or "the same bytes"))
                failed += 1
            elif not lock[2] or lock[2].count(0) == len(lock[2]):
                print("FAIL: the replay made no sound (%s): nothing was compared" % channels)
                failed += 1
            else:
                print("PASS: the same calls through the queue and under the lock, %s: the same %d bytes of samples "
                      "and %d lines of what happened (%s)" % (
                          channels, len(lock[2]), len(lock[3].splitlines()), queue[4]))

        # the queue with a fault must be told from the lock
        for name, (before, after) in NEGATIVE_CONTROLS.items():
            control = built(cc, work, "control", mutated(backend, before, after), ["-O2"])
            lock = replayed(control, work, "lock", "stereo", 1, CONTROL_FRAMES)
            queue = replayed(control, work, "queue", "stereo", 1, CONTROL_FRAMES)
            difference = told_apart(lock, queue)
            if lock[0] != 0 or not difference:
                print(lock[1])
                print(queue[1])
                print("FAIL: the queue with a fault (%s) was not told from the lock (under the lock, %s; through the "
                      "queue, %s): the test cannot see it" % (name, explained(lock[0]), explained(queue[0])))
                failed += 1
            else:
                print("PASS: negative control %s: seen (%s)" % (name, difference))

        # no call waits
        status, printed, logged = ran([str(plain), "held", "queue", str(HELD_CALLS), str(HELD_BOUND), "120"])
        if status != 0:
            print(printed)
            print(logged)
            print("FAIL: the game's calls with the mixer's lock held and no mixer running, then with the mixer "
                  "running again: %s" % explained(status))
            failed += 1
        else:
            print("PASS: no call waits: %s" % summary(printed))
        status, printed, logged = ran([str(plain), "held", "lock", str(HELD_CALLS), str(HELD_BOUND), "3"])
        if status != 1 or "waited for the mixer's lock" not in printed:
            print(printed)
            print(logged)
            print("FAIL: the same calls under debug.mixer_lock were not seen to wait for the lock (%s): the test "
                  "cannot see a call that waits" % explained(status))
            failed += 1
        else:
            print("PASS: negative control calls-under-the-lock: seen (%s)" % summary(printed))
        control = built(cc, work, "control", mutated(backend, *ORDER_CONTROL), ["-O2"])
        status, printed, logged = ran([str(control), "held", "queue", str(HELD_CALLS), str(HELD_BOUND), "120"])
        seen = [line for line in printed.splitlines() if "the order differs" in line]
        if status != 3 or not seen:
            print(printed)
            print(logged)
            print("FAIL: the mixer's voices in the order it heard of them were not told from the game's streams "
                  "(%s): the test cannot see their order" % explained(status))
            failed += 1
        else:
            print("PASS: negative control voices-in-the-order-heard: seen (%s)" % seen[0])

        # two threads
        for sanitizer, frames in (("thread", 600), ("address", 1200)):
            try:
                checked = built(cc, work, sanitizer, backend,
                                ["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=" + sanitizer])
            except RuntimeError as error:
                print("FAIL: two threads under -fsanitize=%s: %s" % (sanitizer, error))
                failed += 1
                continue
            cases = [["stress", "3", str(frames)]]
            if sanitizer == "address":
                cases.append(["held", "queue", str(HELD_CALLS), str(4 * HELD_BOUND), "120"])
            for case in cases:
                status, printed, logged = ran([str(checked), *case], timeout=300)
                named = "two threads" if case[0] == "stress" else "no call waits"
                if status != 0:
                    print(printed)
                    print(logged)
                    print("FAIL: %s under -fsanitize=%s: %s" % (named, sanitizer, explained(status, sanitizer)))
                    failed += 1
                else:
                    print("PASS: %s under -fsanitize=%s: %s" % (named, sanitizer, summary(printed)))
    if failed:
        print("FAIL: %d of the cases above" % failed)
    return 1 if failed else 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cc", default="clang")
    arguments = parser.parse_args()
    # (each case's line as it ends, also to a pipe: a run cut short shows how far it came)
    sys.stdout.reconfigure(line_buffering=True)
    sys.exit(run(arguments.cc))
