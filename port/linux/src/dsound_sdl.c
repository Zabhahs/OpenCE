/* Adapted from OpenH1/OpenH1, revision 6750db5a6c9716857bd1e63d9ec188a20c49f1d3.
 * Copyright OpenH1 contributors; AGPL-3.0-or-later.
 * Provenance and hardware measurements: docs/reading/xbox_audio.md. */

/*
DSOUND_SDL.C

Xbox DirectSound for all ports: a software mixer on an SDL3 audio stream.

The game plays most sounds through DirectSound streams: 16-bit stereo PCM
(music and other uncompressed sounds) and Xbox ADPCM, mono or stereo, at 22
or 44 kHz. A packet is decoded to 16-bit PCM when the game submits it, since
the sound cache may reuse its memory once the packet completes. The mixer
runs on SDL's audio thread; for every voice it resamples to the output rate
with the measured Xbox resampling kernel (which is how SetFrequency changes
pitch; resampling) and applies:
	- the stream volume (millibels),
	- the front left and right mix bin volumes of 2D voices,
	- for 3D voices, DirectSound's inverse distance rolloff between the
	  minimum and maximum distance, an equal power pan from the source's
	  direction in listener space when HRTF is disabled, and the I3DL2 direct path, obstruction
	  and occlusion levels, their high frequency levels a low pass at the
	  environment's HF reference: a sound behind a wall is muffled,
	- for 3D voices, the Doppler shift of the voice's and the listener's
	  velocities, which moves the resampling step (doppler_ratio). Positioned
	  stereo sources also shift when audio.stereo_doppler is enabled.
3D voices also send to an I3DL2 reverb of the environment the listener is in
(dsound_xbox_reverb.inl). Mono 3D voices use the measured Xbox HRTF
on stereo and surround outputs (dsound_xbox_hrtf.inl), enabled by default.
Cones are not modelled. A look-ahead limiter keeps the sum under
full scale (limit). A voice the game cuts off while it plays fades out over
5 ms rather than stopping dead, which clicked (voice_cut).

The output is stereo or 5.1 (audio.channels). For 5.1 the speaker config
reports AC-3, as an Xbox set to Dolby Digital does: the game then sends its
2D voices to the center and back mix bins too (dsound_initialize_channel),
3D voices and stereo voices positioned in the world are panned around the
front and back pairs (surround_split), and the reverb plays from the
front and back pairs. The mix bins 0-5 are in SDL's 5.1 order (FL, FR, FC,
LFE, BL, BR), so bin n is output channel n. The game sends nothing to the
LFE bin. An explicit LFE send is low-pass filtered at 86 Hz.

Packets the mixer has finished are completed from DirectSoundDoWork, which
the game calls every frame, and from Flush, never from the audio thread:
the game's completion callback is not meant to run concurrently with it.
On the desktop DirectSoundDoWork also runs on sdl_platform.c's swap sound
thread, but only while the game's thread is blocked in the driver showing a
frame (an unfocused window's long swaps), and the game's thread waits for it
to finish before going on: never at once with the game's.

The game's thread does not wait for the mixer: what its calls change goes to
the mixer through a queue, and what the mixer has played comes back through
memory the game only reads (the queue).

Without an audio device, a clock thread runs the same mixer into a scratch
buffer, so streams still drain at their real rate.

The loading screen's four pitched chant voices use DirectSound buffers.
Their PCM or Xbox ADPCM data is copied and decoded when set, then mixed
dry into the front speakers under the master and effects volumes.

audio.volume sets the master volume (default 1.0); audio.reverb = false
turns the reverb off; audio.hrtf = false selects the legacy pan;
audio.resampler = "xbox" uses the measured Xbox kernel by default. "sinc"
selects a band-limited low pass, and "linear" interpolates neighbouring frames; audio.enabled = false
skips opening a device; audio.channels chooses stereo or 5.1
(port_config.c).
*/

#include "platform.h"
#include "sdl_platform.h"
#include "port_config.h"
#include "voice_audio.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>

#define OUTPUT_RATE 48000
#define OUTPUT_CHANNELS 2 /* the stereo mix's, and the reverb's outputs */
#define MAXIMUM_OUTPUT_CHANNELS 6
#define MAXIMUM_STREAM_PACKETS 64
#define MIX_CHUNK_FRAMES 1024
/* the frames a voice cut off fades out over (voice_cut): 5 ms */
#define CUT_FADE_FRAMES 240

#include "dsound_xbox_types.h"


/* ---------- voices */

struct voice_packet
{
	XMEDIAPACKET packet;
	short *samples;           /* interleaved, source channel count */
	unsigned long frames;
	BOOL finished;            /* played out by the mixer, not yet completed */
};

struct sdl_stream
{
	/* must be first: in C an IDirectSoundStream is just { lpVtbl } */
	IDirectSoundStream object;
	struct sdl_stream *next;
	/* the last mix that mixed it (mix) */
	unsigned long mixed_pass;
	ULONG reference_count;
	LPFNXMEDIAOBJECTCALLBACK callback;
	LPVOID context;

	/* format */
	BOOL adpcm;
	unsigned long channels;
	DWORD sample_rate;
	DWORD frequency;

	BOOL paused;

	/* 2D gains */
	float volume;             /* SetVolume */
	float mix_left, mix_right;
	/* a stereo voice of a sound in the world: panned towards it, -1 left
	to 1 right, its distance, and the fade of its volume with distance that
	the game made (dsound_sdl_stream_set_stereo_position) */
	BOOL stereo_positioned;
	float stereo_pan;
	float stereo_distance;
	float stereo_distance_fade;
	/* how fast it comes towards the listener, in world units a second, for
	its Doppler effect (doppler_ratio) */
	float stereo_approach;
	float headroom;
	/* on 5.1 (output_channels 6): the gains from each source channel to
	each speaker mix bin (SetMixBins, SetMixBinVolumes) */
	float surround_bins[2][MAXIMUM_OUTPUT_CHANNELS];

	/* 3D */
	BOOL has_3d;
	DWORD mode;
	float position[3];
	float minimum_distance, maximum_distance;
	/* the I3DL2 direct path's level and high frequency level, in millibels
	with obstruction and occlusion (SetI3DL2Source) */
	LONG direct, direct_hf;
	/* the I3DL2 room (reverb) send's level and high frequency level, in
	millibels with occlusion, and its rolloff factor (SetI3DL2Source) */
	LONG room, room_hf;
	float room_rolloff_factor;
	/* the voice's velocity in the game's units a second (SetVelocity) */
	float velocity[3];

	struct voice_packet packets[MAXIMUM_STREAM_PACKETS];
	unsigned long packet_head;
	unsigned long packet_count;
	/* the next frame to take from the first packet not finished */
	unsigned long cursor;
	/* the resampler's (resampler_reset): the last RESAMPLER_HISTORY frames
	taken, each channel's apart and each frame twice, RESAMPLER_HISTORY apart,
	so that the frames a low pass reaches are side by side however the ring
	wraps (resampler_dot); how many were taken, the frame the output is at and
	how far past it, and the frames of silence taken since the packets ran
	out */
	float history[2][2 * RESAMPLER_HISTORY];
	unsigned long history_count;
	unsigned long center;
	double phase;
	unsigned long silence;
	/* gains and low pass coefficients the mixer is ramping from, to avoid
	clicks */
	float current_left, current_right, current_room;
	float current_direct_lowpass, current_room_lowpass;
	float current_surround[2][MAXIMUM_OUTPUT_CHANNELS];
	BOOL gains_valid;
	/* the direct path's low pass, for each channel, and the room send's */
	float direct_lowpass[2];
	float room_lowpass;
	/* what the voice was playing when the game cut it off, faded out
	(voice_cut): frames of output_channels floats and their room send, and
	how many of them have played */
	float cut[CUT_FADE_FRAMES * MAXIMUM_OUTPUT_CHANNELS];
	float cut_send[CUT_FADE_FRAMES];
	unsigned long cut_played;
	/* being flushed (stream_flush): the mixer leaves the packets not yet
	given back, which the cut has played already, while the game's callback
	runs without the lock */
	BOOL flushing;
	/* with the queue (the queue): the packets the mixer has been sent, and
	how many of them it has played out or dropped, which the game's thread
	reads to complete them (voice_done_publish) */
	unsigned int packets_taken, packets_done;
	/* with the queue: the game's number of the stream, greater the later it
	was made, by which the mixer keeps its voices newest first
	(mixer_queue_apply) */
	unsigned long made;
	double current_step;
	float current_doppler;
	float target_left, target_right, target_room;
	double target_step;
	float target_direct_lowpass, target_room_lowpass;
	float target_surround[2][MAXIMUM_OUTPUT_CHANNELS];
	unsigned long ramp_frames;
	BOOL hrtf_on;
	float hrtf_mix;
	struct hrtf_parameters hrtf_current, hrtf_target;
	float hrtf_frames[2][HRTF_FRAMES];
	float hrtf_bands[HRTF_BANDS - 1][2];
};

static pthread_mutex_t mixer_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sdl_stream *streams;

/* The mixer holds mixer_lock while it mixes, which is most of the time on a
slow processor (the HRTF and the resampler: 13 of every 21 ms on a
Cortex-A55). The game's thread does not take it while the game plays: its
calls reach the mixer through the queue (the queue), and the mixer finds
its lock free. A thread takes the lock against the mixer (mixer_lock_take)
in two cases only: the last release of the DirectSound object, once, to
leave nothing with the mixer (mixer_queue_drain), and every call of the game's
under debug.mixer_lock, which is how the calls worked before the queue.
Such a thread, finding the lock taken, says that it waits (mixer_waiting),
and the mixer, between two voices, gives the lock up until no thread waits
any more (mixer_hand_over; debug.mixer_handoff, read when the sound starts,
turns that off): its wait is one voice's mix long at most, and is counted
(dsound_mixer_wait_statistics), so a call that waited shows. */
static volatile int mixer_waiting;
static int mixer_handoff = 1;
static unsigned long mix_pass;
/* the waits since dsound_mixer_wait_statistics last asked, which reads them
without the lock */
static unsigned int mixer_wait_count, mixer_wait_microseconds, mixer_wait_longest;

static void mixer_lock_take(void)
{
	struct timespec start, end;
	unsigned long microseconds;

	if (pthread_mutex_trylock(&mixer_lock) == 0)
		return;
	clock_gettime(CLOCK_MONOTONIC, &start);
	__atomic_fetch_add(&mixer_waiting, 1, __ATOMIC_SEQ_CST);
	pthread_mutex_lock(&mixer_lock);
	__atomic_fetch_sub(&mixer_waiting, 1, __ATOMIC_SEQ_CST);
	clock_gettime(CLOCK_MONOTONIC, &end);
	microseconds = (unsigned long)((end.tv_sec - start.tv_sec) * 1000000L + (end.tv_nsec - start.tv_nsec) / 1000);
	__atomic_fetch_add(&mixer_wait_count, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&mixer_wait_microseconds, (unsigned int)microseconds, __ATOMIC_RELAXED);
	if (microseconds > __atomic_load_n(&mixer_wait_longest, __ATOMIC_RELAXED))
		__atomic_store_n(&mixer_wait_longest, (unsigned int)microseconds, __ATOMIC_RELAXED);
#ifdef HALO_ANDROID
	/* (and with the game thread's other waits in the app's PERF line: the
	kind is halo_wait.h's audio, the function the app's,
	port/android/host/host_perf.c) */
	{
		void host_perf_guest_waited(unsigned int kind, unsigned int nanoseconds);

		host_perf_guest_waited(4, microseconds > 4000000UL ? 4000000000U : (unsigned int)(microseconds * 1000UL));
	}
#endif
}

/* (the mixer's, with the lock: whether it gave the lock to another thread) */
static BOOL mixer_hand_over(void)
{
	if (!mixer_handoff || !__atomic_load_n(&mixer_waiting, __ATOMIC_SEQ_CST))
		return FALSE;
	pthread_mutex_unlock(&mixer_lock);
	/* (the unlock woke a waiting thread; until it, and any other, has the
	lock, taking it again here could win it back from them) */
	while (__atomic_load_n(&mixer_waiting, __ATOMIC_SEQ_CST))
		sched_yield();
	pthread_mutex_lock(&mixer_lock);
	return TRUE;
}

/* the listener, in DirectSound's left-handed +y up space */
static struct listener_state
{
	float position[3];
	float front[3];
	float top[3];
	float rolloff_factor;
	/* meters a unit (SetDistanceFactor): the game sets 3.048, a world unit
	being 10 feet. Only Doppler uses it (doppler_ratio) */
	float distance_factor;
	/* the listener's velocity in the game's units a second (SetVelocity):
	the game sets none, and gives each voice its velocity relative to the
	listener (sound_manager.c) */
	float velocity[3];
	/* DirectSound's Doppler factor, which the game leaves at 1: a multiple
	of the velocities */
	float doppler_factor;
} listener = { { 0, 0, 0 }, { 0, 0, 1 }, { 0, 1, 0 }, 1.0f, 1.0f, { 0, 0, 0 }, 1.0f };

static float master_volume = 1.0f;

/* Buffers own decoded samples independently of the game's loading memory.
All mutable buffer state and the list are the mixer's (under mixer_lock):
the game's changes come through the queue (mixer_queue_apply), or are made
under the lock with debug.mixer_lock. */
struct sdl_buffer
{
	struct sdl_buffer *next;
	ULONG reference_count;
	unsigned long channels, block_bytes, block_frames;
	BOOL adpcm, playing, looping;
	short *samples;
	unsigned long frames, loop_start, loop_end;
	double position, rate;
	float volume, current_volume;
	/* with the queue: the game's number of the buffer, as a stream's */
	unsigned long made;
};

static struct sdl_buffer *buffers;
/* 2 or 6 (audio.channels), chosen when the device first opens; the game
sets its mix bins by it, so it holds while the game runs */
static unsigned long output_channels = 2;
static BOOL hrtf_enabled = TRUE;

/* the I3DL2 listener properties (SetI3DL2Listener), which the reverb models:
DirectSound's defaults until the game sets an environment, their room level
leaving it silent; serial counts the changes */
static DSI3DL2LISTENER environment =
{
	DSBVOLUME_MIN, 0, 0.0f, 1.49f, 0.83f, -2602, 0.007f, 200, 0.011f, 100.0f, 100.0f, 5000.0f
};
static unsigned long environment_serial;
/* audio.reverb */
static BOOL reverb_enabled = TRUE;
/* audio.stereo_doppler: positioned stereo voices shift as 3D ones do
(doppler_ratio); the Xbox played stereo sounds at their own pitch */
static BOOL stereo_doppler_enabled = FALSE;

static float gain_from_millibels(LONG millibels)
{
	if (millibels <= DSBVOLUME_MIN)
		return 0.0f;
	return powf(10.0f, (float)millibels / 2000.0f);
}

/* value, or 0 once it is far too small to hear: the state of a filter or of
the reverb fed silence decays into the denormals, which many CPUs work out
slowly, and neither x86 nor ARM flushes them to zero by default */
static float voice_level(float gain)
{
	float size = fabsf(gain), level;

	if (size >= VOICE_LEVEL_KNEE)
		return gain;
	if (size <= 0.0f)
		return 0.0f;
	level = (VOICE_LEVEL_SILENT + 20.0f * log10f(size)) * VOICE_LEVEL_STEP;
	if (level <= 0.0f)
		return 0.0f;
	return gain < 0.0f ? -level : level;
}

static float flush_denormal(float value)
{
	return fabsf(value) < 1.0e-20f ? 0.0f : value;
}

/* ---------- vectors

On the 32-bit ARM guest (a Cortex-A55, where the mixer took two thirds of a
core) the mixer's two hottest loops have a second form: the HRTF's frames in
vectors of four floats (hrtf_process_vectors), and a voice's frames once its
ramp is over with what no longer changes worked out once (mix_voice). Both
must give the bits the loops beside them give, which every other port still
runs, so:
	- a vector's lanes are things those loops work out one by one and keep
	  apart (the HRTF's low passes, or four frames of a mix), never the
	  terms of one sum: each lane does the same operations in the same
	  order, and nothing is fused (-ffp-contract=off);
	- nothing is left out unless it is shown, at run time and bit for bit,
	  to change nothing (mixer_float_same).
tools/test_audio_vector.py compiles the mixer both ways on a PC
(HALO_AUDIO_VECTOR_TEST turns this form on there) and compares their output
bit for bit. One difference is the processor's, not the code's: NEON in
32-bit ARM code takes a denormal for 0 and gives 0 for one, where the scalar
instructions work them out. Those are under 1.2e-38 (-758 dB), and the
resampler's vectors (resampler_dot) are NEON's on the guest already.

The vectors are the compiler's own, as the guest has no <arm_neon.h>
(-nostdinc), and are loaded and stored as bytes: the guest's pointers are
taken to be aligned to 4 bytes and no more (-fmax-type-align=4), where an
aligned NEON load faults. */

#if (defined(HALO_ARM32_GUEST) && defined(__ARM_NEON)) || defined(HALO_AUDIO_VECTOR_TEST)
#define MIXER_VECTORS
/* (never a call: a vector goes to a function in the integer registers,
-mfloat-abi=softfp) */
#define MIXER_INLINE static __inline__ __attribute__((always_inline))
typedef float mixer_vector __attribute__((vector_size(16), aligned(4)));
typedef int mixer_lanes __attribute__((vector_size(16), aligned(4)));

MIXER_INLINE mixer_vector mixer_vector_load(const float *floats)
{
	mixer_vector vector;

	__builtin_memcpy(&vector, floats, sizeof(vector));
	return vector;
}

MIXER_INLINE void mixer_vector_store(float *floats, mixer_vector vector)
{
	__builtin_memcpy(floats, &vector, sizeof(vector));
}

MIXER_INLINE mixer_vector mixer_vector_of(float value)
{
	mixer_vector vector = { value, value, value, value };

	return vector;
}

/* flush_denormal of each lane: 0 where fabsf(value) < 1.0e-20f, which is
where value is within it both ways (a NaN is neither, and is kept, as there) */
MIXER_INLINE mixer_vector mixer_vector_flush_denormal(mixer_vector value)
{
	mixer_vector limit = mixer_vector_of(1.0e-20f);
	mixer_lanes within = (value < limit) & (value > -limit);

	return (mixer_vector)((mixer_lanes)value & ~within);
}

/* whether two values are the same bits: a value that a frame's step leaves
so is left so by every later frame's (a -0 that adding 0 turns to 0 is not
the same, and one more frame settles it) */
MIXER_INLINE BOOL mixer_float_same(float a, float b)
{
	return !memcmp(&a, &b, sizeof(a));
}

MIXER_INLINE BOOL mixer_double_same(double a, double b)
{
	return !memcmp(&a, &b, sizeof(a));
}
#endif

/* cos(2 pi f / OUTPUT_RATE) of a filter's frequency f, within what the
output rate holds */
static float frequency_cosine(float frequency)
{
	if (frequency < 20.0f)
		frequency = 20.0f;
	if (frequency > 0.45f * OUTPUT_RATE)
		frequency = 0.45f * OUTPUT_RATE;
	return cosf(2.0f * 3.14159265f * frequency / OUTPUT_RATE);
}

/* the coefficient a of the one-pole low pass y = x + a (y' - x) whose gain is
gain (at most 1) at the frequency of cosine (frequency_cosine) */
static float lowpass_coefficient(float gain, float cosine)
{
	float a, b;

	if (gain >= 1.0f)
		return 0.0f;
	if (gain < 0.001f)
		gain = 0.001f;
	a = 1.0f - gain * gain;
	b = 1.0f - gain * gain * cosine;
	return (b - sqrtf(b * b - a * a)) / a;
}

/* ---------- decoding */

static const int ima_index_table[16] =
{
	-1, -1, -1, -1, 2, 4, 6, 8,
	-1, -1, -1, -1, 2, 4, 6, 8,
};

static const int ima_step_table[89] =
{
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
	50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
	253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
	1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
	3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
	11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
	32767,
};

static int ima_expand(int nibble, int *predictor, int *index)
{
	int step = ima_step_table[*index];
	int difference = step >> 3;

	if (nibble & 1) difference += step >> 2;
	if (nibble & 2) difference += step >> 1;
	if (nibble & 4) difference += step;
	if (nibble & 8) difference = -difference;
	*predictor += difference;
	if (*predictor > 32767) *predictor = 32767;
	if (*predictor < -32768) *predictor = -32768;
	*index += ima_index_table[nibble];
	if (*index < 0) *index = 0;
	if (*index > 88) *index = 88;
	return *predictor;
}

/* Xbox ADPCM: per block, a 4-byte header per channel (first sample, step
index), then 4-byte groups of eight nibbles, low nibble first, alternating
between channels; 64 samples per channel. The header's sample is the block's
first, and the nibbles code the 63 after it: the 64th nibble only pads the
block (the maps' sounds always have 0 there), and decoding it in place of the
header's sample put a wrong sample in every 64, a buzz at 344 Hz in 22 kHz
sounds. */
static short *decode_adpcm(const unsigned char *source, unsigned long size, unsigned long channels,
	unsigned long *frame_count)
{
	unsigned long block_bytes = XBOX_ADPCM_BLOCK_BYTES * channels;
	unsigned long blocks = size / block_bytes;
	short *samples = malloc((blocks ? blocks : 1) * XBOX_ADPCM_BLOCK_SAMPLES * channels * sizeof(short));
	unsigned long block, channel;

	if (!samples)
	{
		*frame_count = 0;
		return NULL;
	}
	for (block = 0; block < blocks; block++)
	{
		const unsigned char *data = source + block * block_bytes;
		short *output = samples + block * XBOX_ADPCM_BLOCK_SAMPLES * channels;

		for (channel = 0; channel < channels; channel++)
		{
			const unsigned char *header = data + channel * 4;
			int predictor = (short)(header[0] | (header[1] << 8));
			int index = header[2] > 88 ? 88 : header[2];
			unsigned long group, byte;

			output[channel] = (short)predictor;
			for (group = 0; group < 8; group++)
			{
				const unsigned char *nibbles = data + 4 * channels + (group * channels + channel) * 4;

				for (byte = 0; byte < 4; byte++)
				{
					/* nibble n codes sample n + 1 */
					unsigned long sample = group * 8 + byte * 2 + 1;

					output[sample * channels + channel] = (short)ima_expand(nibbles[byte] & 0xf, &predictor, &index);
					if (sample + 1 < XBOX_ADPCM_BLOCK_SAMPLES)
						output[(sample + 1) * channels + channel] = (short)ima_expand(nibbles[byte] >> 4, &predictor, &index);
				}
			}
		}
	}
	*frame_count = blocks * XBOX_ADPCM_BLOCK_SAMPLES;
	return samples;
}

static short *decode_pcm(const unsigned char *source, unsigned long size, unsigned long channels,
	unsigned long *frame_count)
{
	unsigned long frames = size / (2 * channels);
	short *samples = malloc((frames ? frames : 1) * channels * sizeof(short));

	if (samples)
		memcpy(samples, source, frames * channels * sizeof(short));
	*frame_count = samples ? frames : 0;
	return samples;
}

/* ---------- 3D */

static float dot3(const float *a, const float *b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

/* DirectSound's inverse distance law, held beyond the maximum distance. The
game sets a voice's maximum distance before its minimum, so the maximum can
be under the minimum for a moment: it is held at the minimum */
static float distance_attenuation(const struct sdl_stream *stream, float distance, float rolloff_factor)
{
	float minimum = stream->minimum_distance;
	float maximum = stream->maximum_distance > minimum ? stream->maximum_distance : minimum;

	if (minimum <= 0.0f || distance <= minimum)
		return 1.0f;
	if (distance > maximum)
		distance = maximum;
	return minimum / (minimum + rolloff_factor * (distance - minimum));
}

/* ---------- Doppler

The game gives each 3D voice its velocity (units a second, relative to the
listener: sound_manager.c update_channels) and the Xbox's DirectSound shifted
its pitch by them, as a sound passing by is heard: a Banshee, a Ghost or a
plasma bolt rising as it comes and falling as it goes. An Xbox's shift is
the first order one: the frequency times 1 + (D v_listener - D v_source) / c,
c the speed of sound, D the Doppler factor, the velocities' parts along the
line from the listener to the source in metres a second (the distance
factor's metres a unit), the source's away from the listener, the
listener's towards the source. Recorded on an Xbox, a source passing at 20
units a second was shifted 1.178 coming and 0.822 going, and at 40, 1.356
and 0.644: the same either way, and twice as far at twice the speed, where
(c + D v_listener) / (c + D v_source) gives 1.216 and 0.849, then 1.551 and
0.738. Each part is held within the speed of sound, and the shift to an
octave either way, so that a projectile passing close by, or a velocity
that jumps (a teleport), takes no voice up out of hearing. A voice's shift
is the one its position and velocities give at each mix, moved to over
PARAMETER_RAMP_FRAMES as a change of its pitch is (doppler_heard): an
Xbox's moved with each of the game's updates and settled within 2 ms.
Recorded on an Xbox, a source passing at 40 units a second, its position set
every 34 ms, stepped its pitch at each set; a glide over 80 ms (as the mixer
had) was 166 cents off it, and 37 cents at 20 units a second. */

static float doppler_ratio(const struct sdl_stream *stream)
{
	float offset[3], distance, source_speed, listener_speed = 0.0f, ratio, limit = DOPPLER_SPEED_OF_SOUND;
	int axis;

	if (stereo_doppler_enabled && !stream->has_3d && stream->stereo_positioned)
	{
		ratio = 1.0f + stream->stereo_approach * listener.distance_factor * listener.doppler_factor / DOPPLER_SPEED_OF_SOUND;
		return ratio < 0.5f ? 0.5f : ratio > 2.0f ? 2.0f : ratio;
	}
	if (!stream->has_3d || stream->mode == DS3DMODE_DISABLE)
		return 1.0f;
	for (axis = 0; axis < 3; axis++)
	{
		offset[axis] = stream->position[axis] -
			(stream->mode == DS3DMODE_HEADRELATIVE ? 0.0f : listener.position[axis]);
	}
	distance = sqrtf(dot3(offset, offset));
	if (distance < 1.0e-4f)
		return 1.0f;
	source_speed = listener.doppler_factor * listener.distance_factor * dot3(stream->velocity, offset) / distance;
	/* (head-relative: the voice's velocity is the listener's already) */
	if (stream->mode != DS3DMODE_HEADRELATIVE)
		listener_speed = listener.doppler_factor * listener.distance_factor * dot3(listener.velocity, offset) / distance;
	source_speed = source_speed < -limit ? -limit : source_speed > limit ? limit : source_speed;
	listener_speed = listener_speed < -limit ? -limit : listener_speed > limit ? limit : listener_speed;
	ratio = 1.0f + (listener_speed - source_speed) / DOPPLER_SPEED_OF_SOUND;
	if (ratio > DOPPLER_MAXIMUM_RATIO)
		ratio = DOPPLER_MAXIMUM_RATIO;
	if (ratio < 1.0f / DOPPLER_MAXIMUM_RATIO)
		ratio = 1.0f / DOPPLER_MAXIMUM_RATIO;
	return ratio;
}

/* the shift a voice plays in a mix: its doppler_ratio, kept for the
voices' report (the step ramps to it, mix_voice) */
static float doppler_heard(struct sdl_stream *stream)
{
	stream->current_doppler = doppler_ratio(stream);
	return stream->current_doppler;
}

#include "dsound_xbox_hrtf.inl"

/* On 5.1 (AC-3) the Xbox played a 3D voice from the front pair of speakers
and the back pair, never the center or the LFE: the same pair of ears' sound
on both (the HRTF's, or the pan's), a sound behind heard as the direction
mirrored ahead (azimuth 180 - azimuth), and its power split between the
pairs by its direction, DirectSound's azimuth and elevation (hrtf_angles):
the back pair's share 0.5 + (1 - |elevation| / 90)(|azimuth| / 90 - 1),
held to 0 to 1. Ahead it is all in the front pair, behind all in the back,
to the side half in each, above and below towards half. Recorded on an Xbox
(its AC-3 decoded), a sweep at each 30 degrees around and at 45 and 135
degrees 40 above and below: each pair's two speakers alike in time and level
ahead and behind, both pairs the same time and level apart between their
speakers to the side (660 us, the HRTF's), the back pair's share 0, 0, 0.21,
0.50, 0.79, 1, 1 from ahead round to behind, 0.21 and 0.79 at 45 and 135
degrees, up or down; the center and the LFE silent. So here; on stereo the
front pair alone, all round (spatialize). pair: the front pair's gain and
the back pair's */
static void surround_split(float right, float up, float ahead, float *pair)
{
	float azimuth = 0.0f, elevation = 0.0f, share;

	if (output_channels != 6)
	{
		pair[0] = 1.0f;
		pair[1] = 0.0f;
		return;
	}
	if (right * right + up * up + ahead * ahead > 1.0e-8f)
		hrtf_angles(right, up, ahead, &azimuth, &elevation);
	share = 0.5f + (1.0f - fabsf(elevation) / 90.0f) * (fabsf(azimuth) / 90.0f - 1.0f);
	share = share < 0.0f ? 0.0f : share > 1.0f ? 1.0f : share;
	pair[0] = sqrtf(1.0f - share);
	pair[1] = sqrtf(share);
}

/* the gains of a 3D voice to the left and right (the pan's), the gains of
the front and back pairs of speakers (surround_split) and the distance
rolloff's attenuation (distance_gain); for a mono voice through the HRTF
(hrtf_on: chosen, or crossfading from it), its gain to each ear and its way
there (hrtf_out) */
static void spatialize(const struct sdl_stream *stream, float *left, float *right, float *pair,
	float *distance_gain, BOOL *hrtf_on, struct hrtf_parameters *hrtf_out)
{
	float offset[3], right_axis[3], distance, attenuation, pan, side, ahead, up;
	int axis;

	if (stream->mode == DS3DMODE_HEADRELATIVE)
	{
		for (axis = 0; axis < 3; axis++)
			offset[axis] = stream->position[axis];
		side = offset[0];
		up = offset[1];
		ahead = offset[2];
	}
	else
	{
		for (axis = 0; axis < 3; axis++)
			offset[axis] = stream->position[axis] - listener.position[axis];
		/* left-handed: right = top x front */
		right_axis[0] = listener.top[1] * listener.front[2] - listener.top[2] * listener.front[1];
		right_axis[1] = listener.top[2] * listener.front[0] - listener.top[0] * listener.front[2];
		right_axis[2] = listener.top[0] * listener.front[1] - listener.top[1] * listener.front[0];
		side = dot3(offset, right_axis);
		up = dot3(offset, listener.top);
		ahead = dot3(offset, listener.front);
	}
	/* in the game's units, those of the minimum and maximum distances: the
	distance factor turns units into meters for Doppler, and scaling by it
	here put every 3D sound 3 times as far away, up to 10 dB quieter */
	distance = sqrtf(dot3(offset, offset));
	attenuation = distance_attenuation(stream, distance, listener.rolloff_factor);
	*distance_gain = attenuation;

	/* equal power pan; close sources and sources straight ahead or behind
	stay centred, and neither ear drops below a quarter */
	{
		float horizontal = sqrtf(side * side + ahead * ahead);
		float angle;

		pan = horizontal > 1.0e-4f ? side / horizontal : 0.0f;
		if (distance < stream->minimum_distance && stream->minimum_distance > 0.0f)
			pan *= distance / stream->minimum_distance;
		pan *= 0.75f;
		angle = (pan + 1.0f) * 0.25f * 3.14159265f;
		*left = cosf(angle) * 1.41421356f * 0.70710678f;
		*right = sinf(angle) * 1.41421356f * 0.70710678f;
	}
	/* and through the HRTF, each ear at the pan's gain in the middle (-3
	dB), the head's filters doing the rest */
	surround_split(side, up, ahead, pair);
	*hrtf_on = stream->channels == 1 && (hrtf_enabled || stream->hrtf_mix > 0.0f);
	if (*hrtf_on)
	{
		/* (on 5.1 a sound behind as the direction mirrored ahead) */
		hrtf_place(side, up, output_channels == 6 ? fabsf(ahead) : ahead, distance,
			output_channels == 6 && ahead < 0.0f, hrtf_out);
		hrtf_out->gain = 0.70710678f * attenuation * gain_from_millibels(stream->direct);
		hrtf_out->pair[0] = pair[0];
		hrtf_out->pair[1] = pair[1];
	}
	*left *= attenuation * gain_from_millibels(stream->direct);
	*right *= attenuation * gain_from_millibels(stream->direct);
}

/* the voice's gains to the left and right, and to the reverb (only 3D voices
send to it, as their I3DL2 mix bin did on the Xbox), with the coefficients of
the low passes of its direct path (3D voices: obstruction and occlusion
muffle it) and of the send; a 3D voice's gains of the front and back pairs
of speakers (pair: surround_split; others 1 and 0); a 3D voice through the
HRTF (hrtf_on) has its way to each ear too (hrtf_out) */
static void voice_gains(const struct sdl_stream *stream, float *left, float *right, float *pair, float *room,
	float *direct_lowpass, float *room_lowpass, BOOL *hrtf_on, struct hrtf_parameters *hrtf_out)
{
	float level_3d = -1.0f, level_direct = -1.0f;

	pair[0] = 1.0f;
	pair[1] = 0.0f;
	*room = 0.0f;
	*direct_lowpass = 0.0f;
	*room_lowpass = 0.0f;
	*hrtf_on = FALSE;
	if (stream->has_3d && stream->mode != DS3DMODE_DISABLE)
	{
		float distance_gain, cosine = frequency_cosine(environment.flHFReference);

		spatialize(stream, left, right, pair, &distance_gain, hrtf_on, hrtf_out);
		level_3d = VOICE_LEVEL_3D * distance_gain * stream->volume;
		level_direct = level_3d * gain_from_millibels(stream->direct);
		if (stream->direct_hf < stream->direct)
			*direct_lowpass = lowpass_coefficient(gain_from_millibels(stream->direct_hf - stream->direct), cosine);
		if (reverb_enabled)
		{
			LONG level = environment.lRoom + stream->room;
			LONG high_level = environment.lRoom + environment.lRoomHF + stream->room_hf;

			/* VOICE_LEVEL_3D times the room level and the direct path's
			distance rolloff, whatever the room rolloff: recorded on an
			Xbox (issue 792's eighth run), the cave's reverb of a noise
			burst 0.5 to 20 m away (minimum distance 1 m) is 6.0 dB over
			its room level and rolloff to within 0.1 dB, at room levels of
			-20, -10 and 0 dB and the source's own -10 alike, and a room
			rolloff factor of 1 leaves it as it was. (#790's cap at the
			rolloff, fitted at 2 and 10 m, was 4 dB loud from 3 m and 6
			dB quiet within 1 m) */
			*room = VOICE_LEVEL_3D * gain_from_millibels(level) * distance_gain;
			if (*room > 0.0f && high_level < level)
				*room_lowpass = lowpass_coefficient(gain_from_millibels(high_level - level), cosine);
		}
	}
	else if (stream->channels == 2 && stream->stereo_positioned)
	{
		/* the equal power pan of a 3D voice, at the gains of a 2D one when
		centred (the game fades it with distance), its direct path muffled
		and its room send made as a 3D voice's are (SetI3DL2Source) */
		float angle = (stream->stereo_pan + 1.0f) * 0.25f * 3.14159265f;
		float direct = gain_from_millibels(stream->direct);
		float cosine = frequency_cosine(environment.flHFReference);

		*left = cosf(angle) * 1.41421356f * stream->mix_left * direct;
		*right = sinf(angle) * 1.41421356f * stream->mix_right * direct;
		if (stream->direct_hf < stream->direct)
			*direct_lowpass = lowpass_coefficient(gain_from_millibels(stream->direct_hf - stream->direct), cosine);
		if (reverb_enabled)
		{
			LONG level = environment.lRoom + stream->room;
			LONG high_level = environment.lRoom + environment.lRoomHF + stream->room_hf;

			/* the room's rolloff with distance, a 3D voice's; the volume
			holds the game's fade with it, which a 3D voice's room send does
			not take, so it is taken back out (no further than a twentieth:
			past that the send fades out with the sound) */
			*room = gain_from_millibels(level) *
				distance_attenuation(stream, stream->stereo_distance,
					environment.flRoomRolloffFactor + stream->room_rolloff_factor) /
				(stream->stereo_distance_fade > 0.05f ? stream->stereo_distance_fade : 0.05f);
			if (*room > 0.0f && high_level < level)
				*room_lowpass = lowpass_coefficient(gain_from_millibels(high_level - level), cosine);
		}
	}
	else
	{
		*left = stream->mix_left;
		*right = stream->mix_right;
	}
	/* (the Xbox's quietest levels before audio.volume, which it did not
	have: voice_level) */
	if (level_3d < 0.0f)
	{
		*left = voice_level(*left * stream->volume) * master_volume;
		*right = voice_level(*right * stream->volume) * master_volume;
		*room = voice_level(*room * stream->volume) * master_volume;
	}
	else
	{
		/* a 3D voice's are those of its volume and distance rolloff
		together, at VOICE_LEVEL_3D times, its other gains after them:
		recorded on an Xbox (issue 714's seventh run), a voice 10 m away
		(-20 dB of rolloff, -23 with the pan's) stepped down from -20 dB
		played as a 2D voice 14 dB quieter would, its direct path and its
		reverb alike: exact to -30 dB, -40 at -42.8, -42 at -52.1, silent
		from -44 (its whole level's would be silent from -34). Its direct
		path's are of its direct level too (obstruction and occlusion
		with it), its reverb's not: recorded again (issue 792's eighth
		run), voices 0.5 to 40 m away, ahead, to the right and at 45
		degrees, went silent where this says to within a dB, each ear at
		the same step (the pan after it), and a voice 10 m away with a
		direct level of -10 dB, or obstructed by -10 dB, 10 dB sooner,
		its reverb where the voice's without it went. The HRTF's gain
		too: without it every mono 3D voice on headphones played at full
		volume, whatever audio.volume, audio.effects_volume and the
		game's own gain said, and only the 2D voices followed them */
		float scale = level_direct > 0.0f ?
			voice_level(level_direct) / level_direct * stream->volume * master_volume : 0.0f;
		float room_scale = level_3d > 0.0f ? voice_level(level_3d) / level_3d * stream->volume * master_volume : 0.0f;

		*left *= scale;
		*right *= scale;
		*room *= room_scale;
		if (*hrtf_on)
			hrtf_out->gain *= scale;
	}
}

/* the 5.1 speakers around the listener, clockwise from the center, and
their directions in radians (ITU-R BS.775: fronts at 30 degrees, backs at
110) */
#define SURROUND_RING_SPEAKERS 5
static const unsigned long surround_ring_channel[SURROUND_RING_SPEAKERS] = { 2, 1, 5, 4, 0 };
static const float surround_ring_angle[SURROUND_RING_SPEAKERS + 1] =
{
	0.0f, 0.52359878f, 1.91986218f, 4.36332313f, 5.75958653f, 6.28318531f,
};

/* the speaker gains of a sound from a direction, side (right) and ahead:
vector base amplitude panning (Pulkki's VBAP, in the plane) between the two
speakers either side of it, blended (in power) towards all five equally by
spread, 0 to 1. Their power sums to 1, as the stereo pan's does.

VBAP takes the gains g1 and g2 whose sum g1 l1 + g2 l2 of the speakers'
directions l1 and l2 points the sound's way p, then scales them to a power
of 1: g1 = sin(a2 - a) / sin(a2 - a1) and g2 = sin(a - a1) / sin(a2 - a1),
a the sound's angle, a1 and a2 the speakers', the common divisor gone with
the scaling. So a sound at a speaker plays from it alone, one between two
from both, as the tangent law of stereo panning puts a phantom image (the
listener between them hears it where it is), and no pair is wider than 180
degrees (the backs' 140 is the widest). */
static void surround_pan(float side, float ahead, float spread, float *gains)
{
	float angle = atan2f(side, ahead);
	unsigned long segment, speaker;

	for (speaker = 0; speaker < MAXIMUM_OUTPUT_CHANNELS; speaker++)
		gains[speaker] = 0.0f;
	if (angle < 0.0f)
		angle += 6.28318531f;
	for (segment = 0; segment < SURROUND_RING_SPEAKERS - 1; segment++)
	{
		if (angle < surround_ring_angle[segment + 1])
			break;
	}
	{
		float first = sinf(surround_ring_angle[segment + 1] - angle);
		float second = sinf(angle - surround_ring_angle[segment]);
		float length;

		first = first > 0.0f ? first : 0.0f;
		second = second > 0.0f ? second : 0.0f;
		length = sqrtf(first * first + second * second);
		if (length < 1.0e-6f)
		{
			first = 1.0f;
			length = 1.0f;
		}
		gains[surround_ring_channel[segment]] = first / length;
		gains[surround_ring_channel[(segment + 1) % SURROUND_RING_SPEAKERS]] = second / length;
	}
	for (speaker = 0; speaker < SURROUND_RING_SPEAKERS; speaker++)
	{
		float *gain = &gains[surround_ring_channel[speaker]];

		*gain = sqrtf((1.0f - spread) * *gain * *gain + spread / SURROUND_RING_SPEAKERS);
	}
}

/* on 5.1, a voice's gains from each source channel to each speaker (the
direct path's; its room send and low passes are voice_gains'):
	- a 3D voice's left and right gains (voice_gains: the pan's, with its
	  volume) on the front pair and the back pair, at their gains (pair,
	  surround_split), a mono voice's both from its one channel, a stereo
	  voice's from its left and right; through the HRTF, its way to each
	  ear (hrtf_process) instead, crossfaded with these as the choice
	  changes;
	- a stereo voice positioned in the world has its channels' middle (the
	  first row) panned towards it in the front half, and their difference
	  (the second) kept on the front pair as wide as the stereo mix keeps it;
	- a 2D voice goes by its mix bins. */
static void voice_surround_gains(const struct sdl_stream *stream, float left, float right, const float *pair,
	float gains[2][MAXIMUM_OUTPUT_CHANNELS])
{
	unsigned long speaker;

	memset(gains, 0, 2 * sizeof(gains[0]));
	if (stream->has_3d && stream->mode != DS3DMODE_DISABLE)
	{
		unsigned long second = stream->channels == 2 ? 1 : 0;

		gains[0][0] = left * pair[0];
		gains[0][4] = left * pair[1];
		gains[second][1] = right * pair[0];
		gains[second][5] = right * pair[1];
		return;
	}
	if (stream->channels == 2 && stream->stereo_positioned)
	{
		float pan = stream->stereo_pan < -1.0f ? -1.0f : stream->stereo_pan > 1.0f ? 1.0f : stream->stereo_pan;
		float angle = (pan + 1.0f) * 0.25f * 3.14159265f;
		float direct = gain_from_millibels(stream->direct);
		float far_gain = (cosf(angle) < sinf(angle) ? cosf(angle) : sinf(angle)) * 1.41421356f;

		/* the middle at the stereo pan's level (1 on each side when centred,
		a power of 2) */
		surround_pan(sinf(pan * 1.57079633f), cosf(pan * 1.57079633f), 0.1f, gains[0]);
		for (speaker = 0; speaker < MAXIMUM_OUTPUT_CHANNELS; speaker++)
			gains[0][speaker] *= 1.41421356f * stream->mix_left * direct;
		gains[1][0] = far_gain * stream->mix_left * direct;
		gains[1][1] = -far_gain * stream->mix_right * direct;
	}
	else
	{
		memcpy(gains, stream->surround_bins, 2 * sizeof(gains[0]));
		if (stream->channels == 1)
			memset(gains[1], 0, sizeof(gains[1]));
	}
	/* (voice_level, as voice_gains) */
	for (speaker = 0; speaker < MAXIMUM_OUTPUT_CHANNELS; speaker++)
	{
		gains[0][speaker] = voice_level(gains[0][speaker] * stream->volume) * master_volume;
		gains[1][speaker] = voice_level(gains[1][speaker] * stream->volume) * master_volume;
	}
}

/* ---------- resampling

Each voice is resampled to the output rate by band-limited interpolation (J.
O. Smith's): an output sample is the source frames around its moment, each
weighted by a windowed sinc low pass centred there. The low pass keeps
RESAMPLER_CUTOFF of the source's band (a 22 kHz voice is 0.5 dB down at 10
kHz) and takes the images of it out (80 dB down), but for those of its last
few hundred hertz, which lie beside them, about 20 dB down. Linear
interpolation, which the mixer did before, left the images only 8 to 20 dB
down, a gritty haze above 11 kHz over every 22 kHz voice. A voice
played faster than the output rate takes its frames (a step over 1) gets the
low pass narrowed to match, up to RESAMPLER_MAXIMUM_STRETCH times, so it
does not alias. The frames come from the voice's packets in turn, so the low
pass reads straight across a packet's end into the next. */

/* the low pass's one side, RESAMPLER_TABLE_STEPS values a source frame */
static float resampler_table[RESAMPLER_ZERO_CROSSINGS * RESAMPLER_TABLE_STEPS + 2];
/* the same low pass as the weights of a voice's taps 1 - RESAMPLER_ZERO_CROSSINGS
to RESAMPLER_ZERO_CROSSINGS, at each of RESAMPLER_TABLE_STEPS phases between two
source frames (and one row more, for the last's blend): a voice at the output
rate or slower blends two rows by its phase, which is what the table gave tap
by tap, a third of the work. resampler_deltas holds each row's step to the
next, so the blend is a multiply and an add a tap */
#define RESAMPLER_TAPS (2 * RESAMPLER_ZERO_CROSSINGS)
static float resampler_phases[RESAMPLER_TABLE_STEPS + 1][RESAMPLER_TAPS] RESAMPLER_ALIGNED;
static float resampler_deltas[RESAMPLER_TABLE_STEPS][RESAMPLER_TAPS] RESAMPLER_ALIGNED;
/* the Xbox's resampler, as a voice's reverb send hears it: a sinc low pass at
the source's own Nyquist rate, Hann windowed to SEND_ZERO_CROSSINGS frames
each side (six taps), and never narrowed for a voice played faster than the
output rate, so that it lets through about half of the source's top few
kilohertz's images (-6 dB at the source's Nyquist rate) and aliases what a
voice pitched up has above the output's. The reverb takes every other frame
of the send unfiltered (reverb_process), which folds the send's top octave
onto its bottom one: so a 44.1 kHz voice's images at 22 to 24 kHz are the
reverb's low end. Recorded on an Xbox (OpenH1 issue 714, its sixth run:
clicks and noise in the cave at 22.05, 44.1 and 48 kHz, at pitches 0.75 to
1.5), a 44.1 kHz click's reverberation is 3.6 dB louder below 1 kHz at pitch
1 than through the mixer's resampler, 6 dB pitched up 1.5 times, and a 48
kHz one's 1 dB at 0.75; this low pass gives each within 0.5 dB (a width of
three frames each side fits best, of two to eight, and a cutoff at the
source's Nyquist rate, of 0.9 to 1.1 of it). At a phase of 0 it is the
frames themselves, so a voice at the output's rate sends its frames as they
are, as the Xbox's did. The direct path has a longer one (direct_phases). A row
a phase, and its step to the next, as resampler_phases and resampler_deltas */
static float send_phases[RESAMPLER_TABLE_STEPS + 1][SEND_TAPS] RESAMPLER_ALIGNED;
static float send_deltas[RESAMPLER_TABLE_STEPS][SEND_TAPS] RESAMPLER_ALIGNED;

/* the Xbox's resampler on a voice's direct path, audio.resampler's "xbox"
(the default): a low pass at the source's Nyquist rate, never narrowed, over
four source frames each side, as recorded on an Xbox (OpenH1 issue 792, its
eighth run: two trains of sixteen one-sample clicks at 22.05 kHz, pitched 1
and 0.9, each click on another phase, the clicks' frames laid on one time
line by the rate the Xbox played them at). In each source frame from the
center it is a polynomial of the distance into the frame, as here: these
play the recordings back to within -70 dB, with corners at the whole frames,
where the best smooth low pass's is -35 dB. With it the Xbox's 22.05 kHz
voices are played as the Xbox played them: the passband (-2.2 dB at 0.4 of
the source's rate, -6.9 at 0.5; the Kaiser windowed sinc fitted before, -1.9
and -6.0), the images a 4 kHz tone leaves at 0.82, 1.18 and 1.82 of the
source's rate (-63, -71 and -79 dB: the sinc's -70, -99, -101) and the low
pass's lobe from 1.3 to 1.6 of it, at -33 dB, which comes down to the
output's 13 to 19 kHz (issue 714's seventh run: a 22.05 kHz click's images
above 16 kHz, 9 to 40 dB over any smooth low pass's). It is the
coefficients, not their phases: tables of 16 to 64 phases, unblended, fit
the clicks worse than one blended. The Xbox's step a frame is rounded too
(22050 Hz played at 22042.97, 17640 at 17636.72, 24000 and 12000 exactly),
by under 0.6 cents, which is not copied. A row a frame from the center, its
coefficients from the constant up */
static const double direct_kernel[DIRECT_ZERO_CROSSINGS][DIRECT_KERNEL_ORDER + 1] =
{
	{ 1.0007795, -0.2495059, -1.3652166, 0.3404684, 0.4084059, -0.1349805 },
	{ -0.0001219, -0.6004896, 0.7474932, 0.0843083, -0.3094547, 0.0781494 },
	{ -0.0001317, 0.1000168, -0.0728184, -0.1081077, 0.1009553, -0.0199766 },
	{ -0.0001926, -0.0076839, -0.0064829, 0.0419929, -0.0412200, 0.0134312 },
};
/* direct_kernel as a table of phases: a row a phase, and its step to the
next, as resampler_phases */
static float direct_phases[RESAMPLER_TABLE_STEPS + 1][DIRECT_TAPS] RESAMPLER_ALIGNED;
static float direct_deltas[RESAMPLER_TABLE_STEPS][DIRECT_TAPS] RESAMPLER_ALIGNED;

/* how a voice's frames are converted to the output's rate: the Xbox's low
pass (direct_phases), the mixer's windowed sinc low pass, or between the two
frames either side (linear: it lets more of the images above the source's
rate through, which some hear as brighter) */
enum resampler_mode
{
	RESAMPLER_XBOX,
	RESAMPLER_SINC,
	RESAMPLER_LINEAR
};
/* audio.resampler */
static enum resampler_mode resampler_mode = RESAMPLER_XBOX;

/* audio.resampler's mode: the Xbox's for any value but "sinc" and "linear" */
static enum resampler_mode resampler_mode_read(void)
{
	const char *setting = config_string("audio.resampler");

	if (setting && !strcmp(setting, "sinc"))
		return RESAMPLER_SINC;
	return setting && !strcmp(setting, "linear") ? RESAMPLER_LINEAR : RESAMPLER_XBOX;
}

static double bessel_i0(double x)
{
	double sum = 1.0, term = 1.0;
	int k;

	for (k = 1; k < 64 && term > 1.0e-12 * sum; k++)
	{
		term *= (x / (2.0 * k)) * (x / (2.0 * k));
		sum += term;
	}
	return sum;
}

static void resampler_initialize(void)
{
	unsigned long index;

	for (index = 0; index <= RESAMPLER_ZERO_CROSSINGS * RESAMPLER_TABLE_STEPS; index++)
	{
		double distance = (double)index / RESAMPLER_TABLE_STEPS;
		double edge = distance / RESAMPLER_ZERO_CROSSINGS;
		double angle = 3.14159265358979 * RESAMPLER_CUTOFF * distance;
		double sinc = index ? sin(angle) / angle : 1.0;
		double window = bessel_i0(RESAMPLER_KAISER_BETA * sqrt(1.0 - edge * edge)) / bessel_i0(RESAMPLER_KAISER_BETA);

		resampler_table[index] = (float)(RESAMPLER_CUTOFF * sinc * window);
	}
	resampler_table[RESAMPLER_ZERO_CROSSINGS * RESAMPLER_TABLE_STEPS + 1] = 0.0f;
}

/* the low pass, distance source frames from its centre times
RESAMPLER_TABLE_STEPS */
static float resampler_weight(float distance)
{
	unsigned long index = (unsigned long)distance;
	float fraction;

	if (index >= RESAMPLER_ZERO_CROSSINGS * RESAMPLER_TABLE_STEPS)
		return 0.0f;
	fraction = distance - (float)index;
	return resampler_table[index] + (resampler_table[index + 1] - resampler_table[index]) * fraction;
}

static void resampler_phases_initialize(void)
{
	unsigned long phase, tap;

	for (phase = 0; phase <= RESAMPLER_TABLE_STEPS; phase++)
	{
		for (tap = 0; tap < 2 * RESAMPLER_ZERO_CROSSINGS; tap++)
		{
			float distance = fabsf((float)((long)tap + 1 - RESAMPLER_ZERO_CROSSINGS) -
				(float)phase / RESAMPLER_TABLE_STEPS);

			resampler_phases[phase][tap] = resampler_weight(distance * RESAMPLER_TABLE_STEPS);
		}
	}
	for (phase = 0; phase < RESAMPLER_TABLE_STEPS; phase++)
	{
		for (tap = 0; tap < RESAMPLER_TAPS; tap++)
			resampler_deltas[phase][tap] = resampler_phases[phase + 1][tap] - resampler_phases[phase][tap];
	}
	for (phase = 0; phase < RESAMPLER_TABLE_STEPS + 1; phase++)
	{
		for (tap = 0; tap < SEND_TAPS; tap++)
		{
			double distance = (double)((long)tap + 1 - SEND_ZERO_CROSSINGS) - (double)phase / RESAMPLER_TABLE_STEPS;
			double angle = 3.14159265358979 * distance;

			/* (on a frame, exactly it, and 0 at the others) */
			if (phase % RESAMPLER_TABLE_STEPS == 0)
				send_phases[phase][tap] = distance == 0.0 ? 1.0f : 0.0f;
			else if (fabs(distance) >= SEND_ZERO_CROSSINGS)
				send_phases[phase][tap] = 0.0f;
			else
			{
				send_phases[phase][tap] = (float)(sin(angle) / angle *
					(0.5 + 0.5 * cos(angle / SEND_ZERO_CROSSINGS)));
			}
		}
	}
	for (phase = 0; phase < RESAMPLER_TABLE_STEPS; phase++)
	{
		for (tap = 0; tap < SEND_TAPS; tap++)
			send_deltas[phase][tap] = send_phases[phase + 1][tap] - send_phases[phase][tap];
	}
	for (phase = 0; phase < RESAMPLER_TABLE_STEPS + 1; phase++)
	{
		for (tap = 0; tap < DIRECT_TAPS; tap++)
		{
			double distance = fabs((double)((long)tap + 1 - DIRECT_ZERO_CROSSINGS) -
				(double)phase / RESAMPLER_TABLE_STEPS);
			unsigned long frame = (unsigned long)distance;

			/* (on a frame, exactly it, and 0 at the others) */
			if (phase % RESAMPLER_TABLE_STEPS == 0)
				direct_phases[phase][tap] = distance == 0.0 ? 1.0f : 0.0f;
			else if (frame >= DIRECT_ZERO_CROSSINGS)
				direct_phases[phase][tap] = 0.0f;
			else
			{
				double into = distance - (double)frame, weight = 0.0;
				int power;

				for (power = DIRECT_KERNEL_ORDER; power >= 0; power--)
					weight = weight * into + direct_kernel[frame][power];
				direct_phases[phase][tap] = (float)weight;
			}
		}
	}
	for (phase = 0; phase < RESAMPLER_TABLE_STEPS; phase++)
	{
		for (tap = 0; tap < DIRECT_TAPS; tap++)
			direct_deltas[phase][tap] = direct_phases[phase + 1][tap] - direct_phases[phase][tap];
	}
}

/* The low pass over a voice's frames, the sum of each frame times its weight:
four taps at a time where the compiler has vectors (SSE, NEON), summed in four
lanes, then the lanes together. Only the order of the additions differs from
tap by tap, a difference of the order of float's rounding (-115 dB or less);
RESAMPLER_SCALAR adds them tap by tap (tools/harness/tests/test_mixer.py). */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(RESAMPLER_SCALAR)
typedef float resampler_vector __attribute__((vector_size(16)));
typedef float resampler_unaligned_vector __attribute__((vector_size(16), aligned(4)));
/* (each row of the phase tables whole vectors, aligned) */
typedef char resampler_taps_in_fours[RESAMPLER_TAPS % 4 ? -1 : 1];
#define RESAMPLER_LANES 4
#else
#define RESAMPLER_LANES 1
#endif

/* frames[0, RESAMPLER_TAPS) weighted by the phase table's row blended blend of
the way to the next */
static float resampler_dot(const float *frames, const float *weights, const float *deltas, float blend)
{
#if RESAMPLER_LANES == 4
	resampler_vector sum = { 0.0f, 0.0f, 0.0f, 0.0f }, blends = { blend, blend, blend, blend };
	int tap;

	for (tap = 0; tap < RESAMPLER_TAPS; tap += 4)
	{
		resampler_vector weight = *(const resampler_vector *)(weights + tap) +
			*(const resampler_vector *)(deltas + tap) * blends;

		sum += *(const resampler_unaligned_vector *)(frames + tap) * weight;
	}
	return (sum[0] + sum[1]) + (sum[2] + sum[3]);
#else
	float sum = 0.0f;
	int tap;

	for (tap = 0; tap < RESAMPLER_TAPS; tap++)
		sum += frames[tap] * (weights[tap] + deltas[tap] * blend);
	return sum;
#endif
}

/* frames[0, DIRECT_TAPS) weighted by a row of direct_phases, as resampler_dot */
static float direct_dot(const float *frames, const float *weights, const float *deltas, float blend)
{
#if RESAMPLER_LANES == 4
	resampler_vector sum = { 0.0f, 0.0f, 0.0f, 0.0f }, blends = { blend, blend, blend, blend };
	int tap;

	for (tap = 0; tap < DIRECT_TAPS; tap += 4)
	{
		resampler_vector weight = *(const resampler_vector *)(weights + tap) +
			*(const resampler_vector *)(deltas + tap) * blends;

		sum += *(const resampler_unaligned_vector *)(frames + tap) * weight;
	}
	return (sum[0] + sum[1]) + (sum[2] + sum[3]);
#else
	float sum = 0.0f;
	int tap;

	for (tap = 0; tap < DIRECT_TAPS; tap++)
		sum += frames[tap] * (weights[tap] + deltas[tap] * blend);
	return sum;
#endif
}

/* resampler_dot of two channels' frames, with the same weights */
static void resampler_dot2(const float *left_frames, const float *right_frames, const float *weights,
	const float *deltas, float blend, float *left, float *right)
{
#if RESAMPLER_LANES == 4
	resampler_vector left_sum = { 0.0f, 0.0f, 0.0f, 0.0f }, right_sum = left_sum;
	resampler_vector blends = { blend, blend, blend, blend };
	int tap;

	for (tap = 0; tap < RESAMPLER_TAPS; tap += 4)
	{
		resampler_vector weight = *(const resampler_vector *)(weights + tap) +
			*(const resampler_vector *)(deltas + tap) * blends;

		left_sum += *(const resampler_unaligned_vector *)(left_frames + tap) * weight;
		right_sum += *(const resampler_unaligned_vector *)(right_frames + tap) * weight;
	}
	*left = (left_sum[0] + left_sum[1]) + (left_sum[2] + left_sum[3]);
	*right = (right_sum[0] + right_sum[1]) + (right_sum[2] + right_sum[3]);
#else
	*left = resampler_dot(left_frames, weights, deltas, blend);
	*right = resampler_dot(right_frames, weights, deltas, blend);
#endif
}

/* the voice's frame at its phase, its channels' middle, through the Xbox's
resampler (send_phases), for the reverb's send: as resampler_dot, over
SEND_TAPS */
static float send_frame(const struct sdl_stream *stream)
{
	double position = stream->phase * RESAMPLER_TABLE_STEPS;
	unsigned long row = (unsigned long)position;
	float blend = (float)(position - (double)row);
	unsigned long first = (stream->center + 1 - SEND_ZERO_CROSSINGS) % RESAMPLER_HISTORY;
	const float *left = stream->history[0] + first, *right = stream->history[1] + first;
	const float *weights = send_phases[row], *deltas = send_deltas[row];
	int tap;
#if RESAMPLER_LANES == 4
	resampler_vector sum = { 0.0f, 0.0f, 0.0f, 0.0f }, blends = { blend, blend, blend, blend };

	for (tap = 0; tap < SEND_TAPS; tap += 4)
	{
		resampler_vector weight = *(const resampler_vector *)(weights + tap) +
			*(const resampler_vector *)(deltas + tap) * blends;
		resampler_vector frames = *(const resampler_unaligned_vector *)(left + tap);

		if (stream->channels == 2)
			frames = (frames + *(const resampler_unaligned_vector *)(right + tap)) * 0.5f;
		sum += frames * weight;
	}
	return (sum[0] + sum[1]) + (sum[2] + sum[3]);
#else
	float sum = 0.0f;

	for (tap = 0; tap < SEND_TAPS; tap++)
	{
		float frame = stream->channels == 2 ? 0.5f * (left[tap] + right[tap]) : left[tap];

		sum += frame * (weights[tap] + deltas[tap] * blend);
	}
	return sum;
#endif
}

/* a voice starting (over): silence before its first frame, which the output
starts at */
static void resampler_reset(struct sdl_stream *stream)
{
	memset(stream->history, 0, sizeof(stream->history));
	stream->history_count = RESAMPLER_ZERO_CROSSINGS * RESAMPLER_MAXIMUM_STRETCH;
	stream->center = stream->history_count;
	stream->phase = 0.0;
	stream->silence = 0;
}

/* how much the low pass is narrowed for a voice taking frames step at a time:
for one faster than the output rate, to keep what it takes above the output's
band out (up to RESAMPLER_MAXIMUM_STRETCH times) */
static float resampler_scale(double step)
{
	return step > 1.0 ? (float)(1.0 / (step < RESAMPLER_MAXIMUM_STRETCH ? step : RESAMPLER_MAXIMUM_STRETCH)) : 1.0f;
}

static float packet_sample(const struct voice_packet *packet, unsigned long frame, unsigned long channel,
	unsigned long channels)
{
	return packet->samples[frame * channels + channel] * (1.0f / 32768.0f);
}

/* the voice's next frame, finishing the packets it passes; FALSE once they
run out */
static BOOL take_frame(struct sdl_stream *stream, float *frame)
{
	for (;;)
	{
		struct voice_packet *packet = NULL;
		unsigned long position;

		for (position = 0; position < stream->packet_count; position++)
		{
			struct voice_packet *candidate = &stream->packets[(stream->packet_head + position) % MAXIMUM_STREAM_PACKETS];

			if (!candidate->finished)
			{
				packet = candidate;
				break;
			}
		}
		if (!packet)
			return FALSE;
		if (stream->cursor < packet->frames)
		{
			frame[0] = packet_sample(packet, stream->cursor, 0, stream->channels);
			frame[1] = packet_sample(packet, stream->cursor, stream->channels - 1, stream->channels);
			stream->cursor++;
			return TRUE;
		}
		stream->cursor = 0;
		packet->finished = TRUE;
	}
}

/* whether the voice has a frame to take; the packets with none left are
marked finished on the way, as take_frame marks them */
static BOOL voice_has_frames(struct sdl_stream *stream)
{
	unsigned long position;

	for (position = 0; position < stream->packet_count; position++)
	{
		struct voice_packet *packet = &stream->packets[(stream->packet_head + position) % MAXIMUM_STREAM_PACKETS];

		if (packet->finished)
			continue;
		if (stream->cursor < packet->frames)
			return TRUE;
		stream->cursor = 0;
		packet->finished = TRUE;
	}
	return FALSE;
}

/* ---------- mixing */

/* mixes one voice into output (frames of output_channels floats), and into
the reverb's send (frames of mono) */
static void mix_voice(struct sdl_stream *stream, float *output, float *send, unsigned long frames)
{
	double step, target_step, ramp_step;
	float target_left, target_right, target_room, left, right, room, ramp_left, ramp_right, ramp_room, scale;
	float target_direct_lowpass, target_room_lowpass, direct_lowpass, room_lowpass;
	float ramp_direct_lowpass, ramp_room_lowpass, share;
	float direct_state[2], room_state;
	long width;
	unsigned long frame, ramp_frames;
	/* (a stereo voice panned towards its sound: voice_gains) */
	BOOL positioned = stream->channels == 2 && stream->stereo_positioned;
	/* (through the HRTF: whether it may take the voice, and whether its
	filters run in this mix; how much of the voice they play, at the start,
	the end and a frame's step; its parameters, and the direct path the
	HRTF takes, hrtf_process) */
	BOOL hrtf_on, hrtf_running;
	float hrtf_mix, hrtf_mix_end, ramp_hrtf_mix, hrtf_mix_start;
	struct hrtf_parameters target_hrtf;
	float hrtf_direct[MIX_CHUNK_FRAMES];
	/* on 5.1, the speakers' gains (voice_surround_gains) */
	BOOL surround = output_channels == 6, surround_heard = FALSE;
	float target_surround[2][MAXIMUM_OUTPUT_CHANNELS], surround_gains[2][MAXIMUM_OUTPUT_CHANNELS];
	float ramp_surround[2][MAXIMUM_OUTPUT_CHANNELS], pair[2];
	unsigned long speaker;

	if (stream->paused || stream->flushing || !stream->packet_count || !stream->sample_rate)
		return;
	/* (at most MIX_CHUNK_FRAMES at a time: the HRTF's direct path) */
	if (frames > MIX_CHUNK_FRAMES)
	{
		mix_voice(stream, output, send, MIX_CHUNK_FRAMES);
		mix_voice(stream, output + MIX_CHUNK_FRAMES * output_channels, send + MIX_CHUNK_FRAMES,
			frames - MIX_CHUNK_FRAMES);
		return;
	}
	target_step = (double)(stream->frequency ? stream->frequency : stream->sample_rate) / OUTPUT_RATE *
		doppler_heard(stream);
	if (target_step * OUTPUT_RATE > VOICE_FREQUENCY_MAXIMUM)
		target_step = VOICE_FREQUENCY_MAXIMUM / OUTPUT_RATE;
	if (target_step * OUTPUT_RATE < VOICE_FREQUENCY_MINIMUM)
		target_step = VOICE_FREQUENCY_MINIMUM / OUTPUT_RATE;
	/* (the step ramps from the last mix's to it, as the gains do) */
	step = stream->gains_valid ? stream->current_step : target_step;
	scale = resampler_scale(step > target_step ? step : target_step);
	width = (long)ceilf(RESAMPLER_ZERO_CROSSINGS / scale);
	/* a voice that ran dry and stopped (below) starts over once it has
	frames again: stream_process starts over only a stream with no packets,
	and the next can come before the finished ones are completed */
	if (stream->silence > (unsigned long)(2 * width))
	{
		if (!voice_has_frames(stream))
			return;
		resampler_reset(stream);
		stream->gains_valid = FALSE;
		step = target_step;
		scale = resampler_scale(step);
		width = (long)ceilf(RESAMPLER_ZERO_CROSSINGS / scale);
	}
	voice_gains(stream, &target_left, &target_right, pair, &target_room, &target_direct_lowpass,
		&target_room_lowpass, &hrtf_on, &target_hrtf);
	/* how much of the voice the HRTF plays: towards all of it while it is
	chosen (hrtf_enabled), none otherwise, a frame's share of the crossfade
	each frame (hrtf_mix_step), however many frames the mixes have; a voice
	starting is at once where it is going */
	hrtf_mix = hrtf_on ? stream->hrtf_mix : 0.0f;
	hrtf_mix_end = hrtf_on && hrtf_enabled ? 1.0f : 0.0f;
	if (!stream->gains_valid)
		hrtf_mix = hrtf_mix_end;
	ramp_hrtf_mix = hrtf_mix_end > hrtf_mix ? 1.0f / HRTF_FADE_FRAMES :
		hrtf_mix_end < hrtf_mix ? -1.0f / HRTF_FADE_FRAMES : 0.0f;
	hrtf_running = hrtf_on && (hrtf_mix > 0.0f || hrtf_mix_end > 0.0f);
	/* (its filters start from silence, as the crossfade starts from none
	of them) */
	if (hrtf_running && (!stream->gains_valid || !stream->hrtf_on))
	{
		stream->hrtf_current = target_hrtf;
		memset(stream->hrtf_frames, 0, sizeof(stream->hrtf_frames));
		memset(stream->hrtf_bands, 0, sizeof(stream->hrtf_bands));
	}
	stream->hrtf_on = hrtf_running;
	if (surround)
		voice_surround_gains(stream, target_left, target_right, pair, target_surround);
	/* a voice starting is at once at its gains, step and way through the
	HRTF; a change to any of them, from the last mix's, ramps from where
	they are to the new ones over PARAMETER_RAMP_FRAMES, then holds them: a
	ramp the mix's frames end goes on in the next mix, and one changed
	before its end ramps on from where it was, so that a change takes the
	same frames however many the mixes have */
	if (!stream->gains_valid)
	{
		if (surround)
			memcpy(stream->current_surround, target_surround, sizeof(target_surround));
		stream->current_left = target_left;
		stream->current_right = target_right;
		stream->current_room = target_room;
		stream->current_step = target_step;
		stream->current_direct_lowpass = target_direct_lowpass;
		stream->current_room_lowpass = target_room_lowpass;
		stream->direct_lowpass[0] = stream->direct_lowpass[1] = 0.0f;
		stream->room_lowpass = 0.0f;
		stream->ramp_frames = 0;
		stream->gains_valid = TRUE;
	}
	else if (target_left != stream->target_left || target_right != stream->target_right ||
		target_room != stream->target_room || target_step != stream->target_step ||
		target_direct_lowpass != stream->target_direct_lowpass || target_room_lowpass != stream->target_room_lowpass ||
		(surround && memcmp(target_surround, stream->target_surround, sizeof(target_surround))) ||
		(hrtf_running && memcmp(&target_hrtf, &stream->hrtf_target, sizeof(target_hrtf))))
	{
		stream->ramp_frames = PARAMETER_RAMP_FRAMES;
	}
	stream->target_left = target_left;
	stream->target_right = target_right;
	stream->target_room = target_room;
	stream->target_step = target_step;
	stream->target_direct_lowpass = target_direct_lowpass;
	stream->target_room_lowpass = target_room_lowpass;
	if (surround)
		memcpy(stream->target_surround, target_surround, sizeof(target_surround));
	if (hrtf_running)
		stream->hrtf_target = target_hrtf;
	ramp_frames = stream->ramp_frames;
	share = ramp_frames ? 1.0f / (float)ramp_frames : 0.0f;
	step = stream->current_step;
	ramp_step = ramp_frames ? (target_step - step) / (double)ramp_frames : 0.0;
	left = stream->current_left;
	right = stream->current_right;
	room = stream->current_room;
	direct_lowpass = stream->current_direct_lowpass;
	room_lowpass = stream->current_room_lowpass;
	/* the low passes' states, here while the mix writes the output (which
	the compiler cannot tell from them) */
	direct_state[0] = stream->direct_lowpass[0];
	direct_state[1] = stream->direct_lowpass[1];
	room_state = stream->room_lowpass;
	ramp_left = (target_left - left) * share;
	ramp_right = (target_right - right) * share;
	ramp_room = (target_room - room) * share;
	ramp_direct_lowpass = (target_direct_lowpass - direct_lowpass) * share;
	ramp_room_lowpass = (target_room_lowpass - room_lowpass) * share;
	hrtf_mix_start = hrtf_mix;
	if (surround)
	{
		for (speaker = 0; speaker < MAXIMUM_OUTPUT_CHANNELS; speaker++)
		{
			surround_gains[0][speaker] = stream->current_surround[0][speaker];
			surround_gains[1][speaker] = stream->current_surround[1][speaker];
			ramp_surround[0][speaker] = (target_surround[0][speaker] - surround_gains[0][speaker]) * share;
			ramp_surround[1][speaker] = (target_surround[1][speaker] - surround_gains[1][speaker]) * share;
			/* (a 2D voice may be heard from the center, the backs or the
			LFE alone, its left and right gains 0) */
			if (surround_gains[0][speaker] || surround_gains[1][speaker] || target_surround[0][speaker] ||
				target_surround[1][speaker])
			{
				surround_heard = TRUE;
			}
		}
	}

	for (frame = 0; frame < frames; frame++)
	{
		float sample_left = 0.0f, sample_right = 0.0f;
		long tap;

#ifdef MIXER_VECTORS
		/* The frames after the voice's ramp, on a stereo output through the
		Xbox's resampler: once a frame's steps leave the gains, the low
		passes' coefficients, the step and the HRTF's share as they are
		(mixer_float_same), they do so for every frame left, and each choice
		the loop below makes of them falls the same way each time. So the
		rest of the mix is that loop with those choices made once, the
		additions that add nothing left out, and the voice's place held in
		registers, which a frame's stores to the output could have changed
		for all the compiler knows: the same operations on the same frames
		in the same order, and so the same bits. */
		if (!surround && resampler_mode == RESAMPLER_XBOX && frame >= ramp_frames &&
			mixer_float_same(left + ramp_left, left) && mixer_float_same(right + ramp_right, right) &&
			mixer_float_same(room + ramp_room, room) &&
			mixer_float_same(direct_lowpass + ramp_direct_lowpass, direct_lowpass) &&
			mixer_float_same(room_lowpass + ramp_room_lowpass, room_lowpass) &&
			mixer_double_same(step + ramp_step, step) &&
			(!hrtf_running || mixer_float_same(hrtf_mix_step(hrtf_mix, ramp_hrtf_mix, hrtf_mix_end), hrtf_mix)))
		{
			/* (the loop's choices: a voice turned all the way down, with no
			speakers of a 5.1 output to be heard from here; one that sends
			to the reverb; one muffled; the pan's share beside the HRTF) */
			BOOL unheard = !left && !right && !room && !ramp_left && !ramp_right && !ramp_room;
			BOOL sending = room || ramp_room, muffled = direct_lowpass || ramp_direct_lowpass;
			BOOL single = stream->channels == 1;
			float beside = 1.0f - hrtf_mix;
			double phase = stream->phase;
			unsigned long center = stream->center, taken_count = stream->history_count;

			for (; frame < frames; frame++)
			{
				float voice_left = 0.0f, voice_right = 0.0f;

				while ((long)(taken_count - center) <= width)
				{
					unsigned long slot = taken_count % RESAMPLER_HISTORY;
					float taken[2];

					if (take_frame(stream, taken))
					{
						stream->silence = 0;
					}
					else
					{
						taken[0] = taken[1] = 0.0f;
						stream->silence++;
					}
					stream->history[0][slot] = stream->history[0][slot + RESAMPLER_HISTORY] = taken[0];
					stream->history[1][slot] = stream->history[1][slot + RESAMPLER_HISTORY] = taken[1];
					taken_count++;
				}
				if (stream->silence > (unsigned long)(2 * width))
					break;
				if (!unheard)
				{
					double position = phase * RESAMPLER_TABLE_STEPS;
					unsigned long row = (unsigned long)position;
					float blend = (float)(position - (double)row);
					unsigned long first = (center + 1 - DIRECT_ZERO_CROSSINGS) % RESAMPLER_HISTORY;
					const float *weights = direct_phases[row], *deltas = direct_deltas[row];

					voice_left = direct_dot(stream->history[0] + first, weights, deltas, blend);
					voice_right = single ? voice_left : direct_dot(stream->history[1] + first, weights, deltas, blend);
				}
				if (sending)
				{
					float heard;

					/* (send_frame reads the voice's place) */
					stream->phase = phase;
					stream->center = center;
					heard = send_frame(stream);
					room_state = flush_denormal(heard + room_lowpass * (room_state - heard));
					send[frame] += room_state * room;
				}
				if (muffled)
				{
					voice_left = flush_denormal(voice_left + direct_lowpass * (direct_state[0] - voice_left));
					voice_right = flush_denormal(voice_right + direct_lowpass * (direct_state[1] - voice_right));
				}
				direct_state[0] = voice_left;
				direct_state[1] = voice_right;
				if (hrtf_running)
				{
					hrtf_direct[frame] = voice_left;
					if (beside > 0.0f)
					{
						output[frame * 2] += voice_left * left * beside;
						output[frame * 2 + 1] += voice_left * right * beside;
					}
				}
				else if (single)
				{
					output[frame * 2] += voice_left * left;
					output[frame * 2 + 1] += voice_left * right;
				}
				else if (positioned)
				{
					float middle = 0.5f * (voice_left + voice_right);
					float side = 0.5f * (voice_left - voice_right);
					float far_gain = left < right ? left : right;

					output[frame * 2] += middle * left + side * far_gain;
					output[frame * 2 + 1] += middle * right - side * far_gain;
				}
				else
				{
					output[frame * 2] += voice_left * left;
					output[frame * 2 + 1] += voice_right * right;
				}
				phase += step;
				while (phase >= 1.0)
				{
					phase -= 1.0;
					center++;
				}
			}
			stream->phase = phase;
			stream->center = center;
			stream->history_count = taken_count;
			/* (frame: all of the mix's, or those before the voice ran dry) */
			break;
		}
#endif

		/* the frames ahead the low pass reaches; after the last packet,
		silence, until what was taken has played out */
		while ((long)(stream->history_count - stream->center) <= width)
		{
			unsigned long slot = stream->history_count % RESAMPLER_HISTORY;
			float taken[2];

			if (take_frame(stream, taken))
			{
				stream->silence = 0;
			}
			else
			{
				taken[0] = taken[1] = 0.0f;
				stream->silence++;
			}
			stream->history[0][slot] = stream->history[0][slot + RESAMPLER_HISTORY] = taken[0];
			stream->history[1][slot] = stream->history[1][slot + RESAMPLER_HISTORY] = taken[1];
			stream->history_count++;
		}
		if (stream->silence > (unsigned long)(2 * width))
			break;

		if (!left && !right && !room && !ramp_left && !ramp_right && !ramp_room && !surround_heard)
		{
			/* a voice turned all the way down (out of earshot), and not
			sending to the reverb, only moves on */
		}
		else if (resampler_mode == RESAMPLER_LINEAR)
		{
			/* (the frame the output is at and the next, side by side
			however the ring wraps) */
			const float *left_frames = stream->history[0] + stream->center % RESAMPLER_HISTORY;
			const float *right_frames = stream->history[1] + stream->center % RESAMPLER_HISTORY;
			float fraction = (float)stream->phase;

			sample_left = left_frames[0] + (left_frames[1] - left_frames[0]) * fraction;
			sample_right = right_frames[0] + (right_frames[1] - right_frames[0]) * fraction;
		}
		else if (resampler_mode == RESAMPLER_XBOX)
		{
			/* the Xbox's low pass (direct_phases), never narrowed */
			double position = stream->phase * RESAMPLER_TABLE_STEPS;
			unsigned long row = (unsigned long)position;
			float blend = (float)(position - (double)row);
			unsigned long first = (stream->center + 1 - DIRECT_ZERO_CROSSINGS) % RESAMPLER_HISTORY;

			sample_left = direct_dot(stream->history[0] + first, direct_phases[row], direct_deltas[row], blend);
			sample_right = stream->channels == 1 ? sample_left :
				direct_dot(stream->history[1] + first, direct_phases[row], direct_deltas[row], blend);
		}
		else if (scale == 1.0f)
		{
			double position = stream->phase * RESAMPLER_TABLE_STEPS;
			unsigned long row = (unsigned long)position;
			float blend = (float)(position - (double)row);
			unsigned long first = (stream->center + 1 - RESAMPLER_ZERO_CROSSINGS) % RESAMPLER_HISTORY;

			/* (a mono voice's two channels are the same: take_frame) */
			if (stream->channels == 1)
			{
				sample_left = sample_right = resampler_dot(stream->history[0] + first, resampler_phases[row],
					resampler_deltas[row], blend);
			}
			else
			{
				resampler_dot2(stream->history[0] + first, stream->history[1] + first, resampler_phases[row],
					resampler_deltas[row], blend, &sample_left, &sample_right);
			}
		}
		else
		{
			unsigned long first = (stream->center + 1 - (unsigned long)width) % RESAMPLER_HISTORY;
			const float *left_frames = stream->history[0] + first, *right_frames = stream->history[1] + first;

			for (tap = 1 - width; tap <= width; tap++)
			{
				float weight = scale * resampler_weight(fabsf((float)tap - (float)stream->phase) * scale * RESAMPLER_TABLE_STEPS);

				sample_left += left_frames[tap + width - 1] * weight;
				if (stream->channels == 2)
					sample_right += right_frames[tap + width - 1] * weight;
			}
			if (stream->channels == 1)
				sample_right = sample_left;
		}
		/* the room send, with its own low pass, through the Xbox's resampler
		(send_phases), not the mixer's: the reverb folds the send's top
		octave onto its bottom one, and the Xbox's let through images and
		aliases there that the mixer's takes out (recorded, the cave's
		reverberation of a click was 4 dB louder below 500 Hz at 48 kHz, 3.6
		dB at 44.1 kHz) */
		if (room || ramp_room)
		{
			float mono = send_frame(stream);

			room_state = flush_denormal(mono + room_lowpass * (room_state - mono));
			send[frame] += room_state * room;
		}
		/* the direct path, muffled, or as it is; a mono voice's mix bins or pan
		split it across the speakers */
		if (direct_lowpass || ramp_direct_lowpass)
		{
			sample_left = flush_denormal(sample_left + direct_lowpass * (direct_state[0] - sample_left));
			sample_right = flush_denormal(sample_right + direct_lowpass * (direct_state[1] - sample_right));
		}
		direct_state[0] = sample_left;
		direct_state[1] = sample_right;
		if (surround)
		{
			/* the first row's gains take the left (a mono voice's only)
			channel, or a positioned voice's middle; the second the right, or
			its difference; through the HRTF (hrtf_process, after), the pan's
			share while the choice changes */
			float *speakers = output + frame * MAXIMUM_OUTPUT_CHANNELS;
			float panned = hrtf_running ? 1.0f - hrtf_mix : 1.0f;
			float first = (positioned ? 0.5f * (sample_left + sample_right) : sample_left) * panned;
			float second = (positioned ? 0.5f * (sample_left - sample_right) :
				stream->channels == 2 ? sample_right : 0.0f) * panned;

			if (hrtf_running)
			{
				hrtf_direct[frame] = sample_left;
				hrtf_mix = hrtf_mix_step(hrtf_mix, ramp_hrtf_mix, hrtf_mix_end);
			}
			for (speaker = 0; speaker < MAXIMUM_OUTPUT_CHANNELS; speaker++)
			{
				speakers[speaker] += first * surround_gains[0][speaker] + second * surround_gains[1][speaker];
				surround_gains[0][speaker] += ramp_surround[0][speaker];
				surround_gains[1][speaker] += ramp_surround[1][speaker];
			}
		}
		else if (hrtf_running)
		{
			/* through the HRTF (hrtf_process, after), crossfaded with the
			pan while the choice changes */
			float panned = 1.0f - hrtf_mix;

			hrtf_direct[frame] = sample_left;
			if (panned > 0.0f)
			{
				output[frame * 2] += sample_left * left * panned;
				output[frame * 2 + 1] += sample_left * right * panned;
			}
			hrtf_mix = hrtf_mix_step(hrtf_mix, ramp_hrtf_mix, hrtf_mix_end);
		}
		else if (stream->channels == 1)
		{
			output[frame * 2] += sample_left * left;
			output[frame * 2 + 1] += sample_left * right;
		}
		else if (positioned)
		{
			/* the channels' middle panned, and their difference kept as
			wide as the far ear's gain: the sound comes from where it is,
			still stereo */
			float middle = 0.5f * (sample_left + sample_right);
			float side = 0.5f * (sample_left - sample_right);
			float far_gain = left < right ? left : right;

			output[frame * 2] += middle * left + side * far_gain;
			output[frame * 2 + 1] += middle * right - side * far_gain;
		}
		else
		{
			output[frame * 2] += sample_left * left;
			output[frame * 2 + 1] += sample_right * right;
		}
		left += ramp_left;
		right += ramp_right;
		room += ramp_room;
		direct_lowpass += ramp_direct_lowpass;
		room_lowpass += ramp_room_lowpass;
		stream->phase += step;
		step += ramp_step;
		while (stream->phase >= 1.0)
		{
			stream->phase -= 1.0;
			stream->center++;
		}
		/* (at the ramp's end, exactly the new ones, held) */
		if (frame + 1 == ramp_frames)
		{
			left = target_left;
			right = target_right;
			room = target_room;
			direct_lowpass = target_direct_lowpass;
			room_lowpass = target_room_lowpass;
			step = target_step;
			ramp_left = ramp_right = ramp_room = ramp_direct_lowpass = ramp_room_lowpass = 0.0f;
			ramp_step = 0.0;
			if (surround)
			{
				memcpy(surround_gains, target_surround, sizeof(surround_gains));
				memset(ramp_surround, 0, sizeof(ramp_surround));
			}
		}
	}
	stream->direct_lowpass[0] = direct_state[0];
	stream->direct_lowpass[1] = direct_state[1];
	stream->room_lowpass = room_state;
	/* (the frames mixed: all of them, or those before the voice ran dry) */
	if (hrtf_running)
	{
		hrtf_process(stream, hrtf_direct, output, frame, ramp_frames, &target_hrtf, hrtf_mix_start, ramp_hrtf_mix,
			hrtf_mix_end);
	}
	stream->hrtf_mix = hrtf_running ? hrtf_mix : hrtf_mix_end;
	/* where the ramp got to, and the frames of it left */
	stream->current_left = left;
	stream->current_right = right;
	stream->current_room = room;
	stream->current_step = step;
	stream->current_direct_lowpass = direct_lowpass;
	stream->current_room_lowpass = room_lowpass;
	if (surround)
		memcpy(stream->current_surround, surround_gains, sizeof(surround_gains));
	stream->ramp_frames = ramp_frames > frame ? ramp_frames - frame : 0;
}

/* The game cuts a voice off (Flush) to play the next sound on its channel:
each shot of a weapon fired faster than its sound lasts takes the last's
channel (sound classes allow one weapon_fire sound an object). Stopped dead,
a waveform drops from wherever it was to nothing, a click, and a rifle's
shots crackled. The packets must go back to the game at once (it refills the
channel, and may reuse their memory), so what the voice would play next is
mixed now, CUT_FADE_FRAMES of it at its gains, faded out along half a cosine,
and played over the next mixes beside the new sound (mix_cut). What is left
of a cut still playing is kept under it. The fade is the voice's own output
only while that is its frames at its gains through its low passes (whose
state mix_voice carries on into it): processing of a voice that holds what
it played (an HRTF's filters, a delay) must take the fade through itself
too, or the cut jumps from the one to the other and clicks again. */
static void voice_cut(struct sdl_stream *stream)
{
	static float output[CUT_FADE_FRAMES * MAXIMUM_OUTPUT_CHANNELS], send[CUT_FADE_FRAMES];
	unsigned long frame, channel, left = CUT_FADE_FRAMES - stream->cut_played;

	if (stream->paused || !stream->packet_count || !stream->gains_valid)
		return;
	memset(output, 0, sizeof(output));
	memset(send, 0, sizeof(send));
	mix_voice(stream, output, send, CUT_FADE_FRAMES);
	for (frame = 0; frame < CUT_FADE_FRAMES; frame++)
	{
		float fade = 0.5f + 0.5f * (float)cos(3.14159265358979 * (double)(frame + 1) / CUT_FADE_FRAMES);

		/* (what is left of the earlier cut is read only where it is: past
		it is whatever it was, a NaN perhaps, which no factor of 0 hides) */
		for (channel = 0; channel < output_channels; channel++)
		{
			stream->cut[frame * output_channels + channel] = output[frame * output_channels + channel] * fade +
				(frame < left ? stream->cut[(stream->cut_played + frame) * output_channels + channel] : 0.0f);
		}
		stream->cut_send[frame] = send[frame] * fade +
			(frame < left ? stream->cut_send[stream->cut_played + frame] : 0.0f);
	}
	stream->cut_played = 0;
}

/* a cut voice's fade out (voice_cut), into the mix */
static void mix_cut(struct sdl_stream *stream, float *output, float *send, unsigned long frames)
{
	unsigned long frame, channel;

	for (frame = 0; frame < frames && stream->cut_played < CUT_FADE_FRAMES; frame++, stream->cut_played++)
	{
		for (channel = 0; channel < output_channels; channel++)
			output[frame * output_channels + channel] += stream->cut[stream->cut_played * output_channels + channel];
		send[frame] += stream->cut_send[stream->cut_played];
	}
}

#include "dsound_xbox_reverb.inl"

#include "dsound_xbox_lfe.inl"

/* ---------- limiter

The game sets its mix bins' headroom to 0 (sound_dsound_xbox.c), so the voices
sum at their full level, as on the Xbox, and a pile of loud ones goes over
full scale. Clipping each sample, or bending it near full scale, distorts the
sound: dialogue over gunfire crackled. Instead the whole mix is turned down
for as long as it would go over, both channels alike. The output is delayed
LIMITER_LOOKAHEAD - 1 frames (1.3 ms), so that the gain comes down smoothly
before each peak: the smallest gain the frames ahead need, averaged over the
last LIMITER_LOOKAHEAD frames, is never more than a peak needs when it plays.
The gain comes back up over LIMITER_RELEASE_SECONDS. */

#define LIMITER_CEILING 1.0f /* the measured Xbox output reaches full scale */
#define LIMITER_LOOKAHEAD 64
#define LIMITER_RELEASE_SECONDS 0.1f

static struct
{
	/* the frames the output is delayed by, and the gain each needs */
	float delay[LIMITER_LOOKAHEAD][MAXIMUM_OUTPUT_CHANNELS];
	float needed[LIMITER_LOOKAHEAD];
	/* how many of them are under 1: none while nothing is too loud, when the
	smallest is 1 without looking */
	unsigned long limiting;
	/* the gain held down to what the frames ahead need, coming back up */
	float held;
	/* its last LIMITER_LOOKAHEAD values, and their sum */
	float history[LIMITER_LOOKAHEAD];
	double history_sum;
	unsigned long position;
	BOOL initialized;
} limiter;

static void limit(float *output, unsigned long frames)
{
	float release = 1.0f - expf(-1.0f / (LIMITER_RELEASE_SECONDS * OUTPUT_RATE));
	unsigned long frame, index, channel;

	if (!limiter.initialized)
	{
		for (index = 0; index < LIMITER_LOOKAHEAD; index++)
		{
			limiter.needed[index] = 1.0f;
			limiter.history[index] = 1.0f;
		}
		limiter.held = 1.0f;
		limiter.history_sum = LIMITER_LOOKAHEAD;
		limiter.initialized = TRUE;
	}
	for (frame = 0; frame < frames; frame++)
	{
		float *sample = output + frame * output_channels;
		unsigned long position = limiter.position;
		unsigned long oldest = (position + 1) % LIMITER_LOOKAHEAD;
		float peak = 0.0f, lowest, gain;

		/* the new frame takes the slot of the oldest, which has played */
		for (channel = 0; channel < output_channels; channel++)
		{
			if (fabsf(sample[channel]) > peak)
				peak = fabsf(sample[channel]);
			limiter.delay[position][channel] = sample[channel];
		}
		limiter.limiting -= limiter.needed[position] < 1.0f;
		limiter.needed[position] = peak > LIMITER_CEILING ? LIMITER_CEILING / peak : 1.0f;
		limiter.limiting += limiter.needed[position] < 1.0f;
		lowest = 1.0f;
		if (limiter.limiting)
		{
			lowest = limiter.needed[0];
			for (index = 1; index < LIMITER_LOOKAHEAD; index++)
			{
				if (limiter.needed[index] < lowest)
					lowest = limiter.needed[index];
			}
		}
		if (lowest < limiter.held)
			limiter.held = lowest;
		else
			limiter.held += (lowest - limiter.held) * release;
		limiter.history_sum += limiter.held - limiter.history[position];
		limiter.history[position] = limiter.held;
		gain = (float)(limiter.history_sum / LIMITER_LOOKAHEAD);
		/* the frame LIMITER_LOOKAHEAD - 1 frames old plays */
		for (channel = 0; channel < output_channels; channel++)
			sample[channel] = limiter.delay[oldest][channel] * gain;
		limiter.position = oldest;
	}
}

/* The buffers' front pair, under the output limiter. Interpolate the two
samples around the cursor, wrapping at the loop boundary. Unlike stream
packets these samples stay alive until SetBufferData or Release. */
static void mix_buffers(float *output, unsigned long frames)
{
	struct sdl_buffer *buffer;

	for (buffer = buffers; buffer; buffer = buffer->next)
	{
		unsigned long frame, end;
		double step = buffer->rate / OUTPUT_RATE;
		float target = buffer->volume * master_volume;

		if (!buffer->playing || !buffer->samples || !buffer->frames)
			continue;
		end = buffer->looping ? buffer->loop_end : buffer->frames;
		for (frame = 0; frame < frames; frame++)
		{
			unsigned long index = (unsigned long)buffer->position, next = index + 1, channel;
			float fraction = (float)(buffer->position - index);

			if (next >= end)
				next = buffer->looping ? buffer->loop_start : index;
			/* About 10 ms to settle after starting or changing volume. */
			buffer->current_volume = flush_denormal(buffer->current_volume +
				(target - buffer->current_volume) * (1.0f / 120.0f));
			for (channel = 0; channel < 2; channel++)
			{
				unsigned long source_channel = buffer->channels == 1 ? 0 : channel;
				float a = buffer->samples[index * buffer->channels + source_channel];
				float b = buffer->samples[next * buffer->channels + source_channel];

				output[frame * output_channels + channel] +=
					(a + (b - a) * fraction) * buffer->current_volume * (1.0f / 32768.0f);
			}
			buffer->position += step;
			if (buffer->position >= end)
			{
				if (!buffer->looping)
				{
					buffer->playing = FALSE;
					buffer->position = 0;
					buffer->current_volume = 0;
					break;
				}
				buffer->position = buffer->loop_start +
					fmod(buffer->position - buffer->loop_start, end - buffer->loop_start);
			}
		}
	}
}

/* ---------- the queue

The game's thread does not wait for the mixer. The mixer holds mixer_lock
for the length of a mix, most of the time on a slow processor, and the game
makes hundreds of DirectSound calls a frame: with a lock between the two,
however briefly a call holds it, the game waits whenever a call meets a mix,
every frame. So the game's calls take no lock, and none of them waits for a
mix to end or asks how far one has got. Each side keeps its own state, and
what one has for the other is in memory that one of them writes and the
other only reads:
	- the game keeps what it wants of each voice, of the listener and of
	  the settings (queued_stream's wanted, mixer_wanted), and its own count
	  of the packets each stream holds. GetStatus, Process, Flush and the
	  voice status answer from that count, never from the mixer's;
	- what the mixer must do goes into a ring of commands that the game
	  writes and the mixer reads (mixer_queue.commands), in the order of
	  the calls. The mixer takes them when a mix starts (mixer_queue_take):
	  a mix hears every call published before it started, and none made
	  while it ran;
	- what the mixer has played comes back as a count in each voice
	  (packets_done). DirectSoundDoWork reads it and completes the packets
	  on the game's thread, the streams in the order they always were;
	- the memory the mixer was given (a packet's samples, a released
	  stream or buffer) it hands back through a second ring once it holds
	  it no longer (mixer_queue.blocks), and the game frees it: nothing is
	  freed that the mixer may still read, and the mixer neither allocates
	  nor frees.
Each ring has one writer and one reader. An index is written by its one
writer after the slots it covers (__ATOMIC_RELEASE) and read by the other
side before them (__ATOMIC_ACQUIRE); neither side retries or waits for the
other. The game's side is one thread at a time: the game's, or
sdl_platform.c's swap sound thread while the game's is blocked and waits
for it.

A voice's parameters, the listener and the settings go to the mixer when
the game commits them (IDirectSound_CommitDeferredSettings, which the game
calls before it starts a sound and when a frame ends, and DirectSoundDoWork)
and before anything of that voice's that plays by them (its packets, its
cut): a mix hears a frame's changes whole. A packet, a flush, a stream or a
buffer made or released, and a change to a buffer are published by the call
itself.

What the mixer does with a command is what the call did under the lock, so
the same calls published before the same mixes give the same samples
(tools/test_audio_queue.py: bit for bit). What differs is when: a call made
while a mix runs is heard from the next mix on, where under the lock it
waited for the voice being mixed and the rest of that mix heard it. And a
voice the game cuts off is cut by the mixer when it takes the flush
(voice_cut), no longer on the game's thread.

A ring with no room loses nothing. What a command would have said stays
with the game (a flag, a count or the value itself), and the next call or
commit that finds room sends it, in the order the mixer needs it
(queued_stream_emit, mixer_queue.deferred counts it); what was held back
may then go as one command where the calls were several, and a stream's
first command after that of a stream made later: the mixer keeps its voices
and its buffers in the order the game made them (made), as they were under
the lock, in whatever order it hears of them. Until then the mixer plays on
with what it has. That takes a mixer that has not run for
MIXER_QUEUE_COMMANDS commands: one that is not running at all (a browser's
before the page is clicked) leaves the game running, and takes everything
when it starts.

debug.mixer_lock (mixer_queued, read when the sound starts) has every call
take the lock instead, as before the queue: the reference the test compares
the queue with, and a way to tell a fault of the queue's from one of the
mixer's. The choice is made before the first stream or buffer exists, and a
queued stream has an interface of its own (queued_stream_vtable). */

/* (powers of two: the indices count on, and wrap with unsigned int) */
#define MIXER_QUEUE_COMMANDS 1024
#define MIXER_RELEASE_BLOCKS 4096

/* !debug.mixer_lock, from when the sound starts (audio_start) */
static BOOL mixer_queued = FALSE;

/* what the game sets of a voice: sdl_stream's members of these names */
struct voice_parameters
{
	DWORD frequency;
	BOOL paused;
	float volume;
	float mix_left, mix_right;
	BOOL stereo_positioned;
	float stereo_pan;
	float stereo_distance;
	float stereo_distance_fade;
	float stereo_approach;
	float surround_bins[2][MAXIMUM_OUTPUT_CHANNELS];
	DWORD mode;
	float position[3];
	float minimum_distance, maximum_distance;
	LONG direct, direct_hf;
	LONG room, room_hf;
	float room_rolloff_factor;
	float velocity[3];
};

/* (either way: a voice's from the game's, the game's from a new voice's) */
#define VOICE_PARAMETERS_COPY(to, from) \
	do \
	{ \
		(to)->frequency = (from)->frequency; \
		(to)->paused = (from)->paused; \
		(to)->volume = (from)->volume; \
		(to)->mix_left = (from)->mix_left; \
		(to)->mix_right = (from)->mix_right; \
		(to)->stereo_positioned = (from)->stereo_positioned; \
		(to)->stereo_pan = (from)->stereo_pan; \
		(to)->stereo_distance = (from)->stereo_distance; \
		(to)->stereo_distance_fade = (from)->stereo_distance_fade; \
		(to)->stereo_approach = (from)->stereo_approach; \
		memcpy((to)->surround_bins, (from)->surround_bins, sizeof((to)->surround_bins)); \
		(to)->mode = (from)->mode; \
		memcpy((to)->position, (from)->position, sizeof((to)->position)); \
		(to)->minimum_distance = (from)->minimum_distance; \
		(to)->maximum_distance = (from)->maximum_distance; \
		(to)->direct = (from)->direct; \
		(to)->direct_hf = (from)->direct_hf; \
		(to)->room = (from)->room; \
		(to)->room_hf = (from)->room_hf; \
		(to)->room_rolloff_factor = (from)->room_rolloff_factor; \
		memcpy((to)->velocity, (from)->velocity, sizeof((to)->velocity)); \
	} while (0)

/* the settings the mixer plays by, which the game's thread reads from the
file (DirectSoundDoWork) */
struct mixer_settings
{
	float master_volume;
	BOOL reverb_enabled, stereo_doppler_enabled, hrtf_enabled;
	int resampler_mode;
};

/* what a command changes of a buffer: each what its call did under the
lock, and taken in this order where one command has several
(mixer_queue_apply). Play is two of them, whether it loops and that it
plays: a Stop or new data that overtakes a Play held back leaves the first */
enum
{
	BUFFER_CHANGE_DATA = 1 << 0,     /* SetBufferData */
	BUFFER_CHANGE_LOOP = 1 << 1,     /* SetLoopRegion */
	BUFFER_CHANGE_POSITION = 1 << 2, /* SetCurrentPosition */
	BUFFER_CHANGE_STOP = 1 << 3,
	BUFFER_CHANGE_LOOPING = 1 << 4,
	BUFFER_CHANGE_PLAY = 1 << 5,
	BUFFER_CHANGE_RATE = 1 << 6,     /* SetPitch */
	BUFFER_CHANGE_VOLUME = 1 << 7
};

struct buffer_change
{
	unsigned long flags;
	short *samples;
	unsigned long frames;
	unsigned long loop_start, loop_end;
	unsigned long position;
	BOOL looping;
	double rate;
	float volume;
};

enum
{
	MIXER_COMMAND_SETTINGS,
	MIXER_COMMAND_LISTENER,
	MIXER_COMMAND_ENVIRONMENT,
	MIXER_COMMAND_STREAM_ADD,
	MIXER_COMMAND_STREAM_PARAMETERS,
	MIXER_COMMAND_STREAM_PACKET,
	/* the packets the game has completed leave the voice: count of them */
	MIXER_COMMAND_STREAM_COMPLETE,
	MIXER_COMMAND_STREAM_FLUSH,
	MIXER_COMMAND_STREAM_REMOVE,
	MIXER_COMMAND_BUFFER_ADD,
	MIXER_COMMAND_BUFFER_CHANGE,
	MIXER_COMMAND_BUFFER_REMOVE
};

struct mixer_command
{
	unsigned long type;
	/* the struct sdl_stream or the struct sdl_buffer it is for */
	void *object;
	union
	{
		struct mixer_settings settings;
		struct listener_state listener;
		struct
		{
			DSI3DL2LISTENER properties;
			unsigned long serial;
		} environment;
		struct voice_parameters parameters;
		struct
		{
			short *samples;
			unsigned long frames;
		} packet;
		unsigned long count;
		struct buffer_change change;
	} data;
};

static struct
{
	struct mixer_command commands[MIXER_QUEUE_COMMANDS];
	/* the game's: the commands it has written, and how many of them the
	mixer may take (mixer_queue_publish) */
	unsigned int written, published;
	/* the mixer's: the commands it has taken */
	unsigned int taken;
	void *blocks[MIXER_RELEASE_BLOCKS];
	/* the mixer's: the blocks it has handed back; the game's: how many of
	them it has freed */
	unsigned int released, freed;
	/* the game's: the blocks the mixer has yet to hand back or the game to
	free. The game sends nothing more that comes back as a block once they
	are MIXER_RELEASE_BLOCKS, so the ring of blocks always has room */
	unsigned long owed;
	/* the game's: how often something found no room and was held back */
	unsigned long deferred;
	/* the mixer's: what cannot happen and did (mixer_queue_apply) */
	unsigned int faults;
} mixer_queue;

/* the game's own record of a packet a stream holds */
struct queued_packet
{
	XMEDIAPACKET packet;
	/* the game's to free until the packet is sent, then the mixer's */
	short *samples;
	unsigned long frames;
	/* sent to the mixer, as the stream's packet of this number: played out
	once the voice's packets_done is past it */
	BOOL sent;
	unsigned int number;
};

/* a stream with the queue: the mixer's voice, and the game's side of it,
which the mixer never reads. Of the voice the game writes nothing once the
mixer has it but reference_count, and reads only what does not change
(its format, callback and context) and packets_done */
struct queued_stream
{
	/* must be first: the interface is its first member */
	struct sdl_stream voice;
	struct queued_stream *next;
	/* what the game last set, and what the mixer was last sent */
	struct voice_parameters wanted, given;
	BOOL wanted_changed;
	/* the packets not yet completed, oldest first: sent ones, then unsent */
	struct queued_packet packets[MAXIMUM_STREAM_PACKETS];
	unsigned long packet_head;
	unsigned long packet_count;
	unsigned long unsent;
	unsigned int packets_sent;
	/* what the mixer has yet to be told (queued_stream_emit): that the
	stream exists, how many packets the game completed, that it was
	flushed, that it was released */
	BOOL add_pending;
	unsigned long completes_pending;
	BOOL flush_pending;
	BOOL remove_pending;
	/* being flushed (queued_stream_flush): the game's callbacks run */
	BOOL flushing;
};

/* a buffer with the queue, likewise. frames, the loop and looping are the
mixer's buffer's, as the game's calls leave them: what the calls check and
work out positions with */
struct queued_buffer
{
	struct sdl_buffer voice;
	struct queued_buffer *next;
	unsigned long frames, loop_start, loop_end;
	BOOL looping;
	/* the changes the mixer has yet to be sent (flags), and their values */
	struct buffer_change wanted;
	BOOL add_pending;
	BOOL remove_pending;
};

/* the game's side: its streams, newest first (as the mixer's list is), its
buffers, and the listener, the environment and the settings as the game last
set them, with what of them the mixer has yet to be sent */
static struct queued_stream *queued_streams;
static struct queued_buffer *queued_buffers;
static struct
{
	struct mixer_settings settings;
	struct listener_state listener, listener_given;
	DSI3DL2LISTENER environment;
	unsigned long environment_serial;
	BOOL settings_changed, listener_changed, environment_changed;
} mixer_wanted;
/* the game's callbacks are running (DirectSoundDoWork's, a flush's): a
stream one of them releases stays in the list until they are over */
static unsigned long queue_completing;
/* the streams and the buffers the game has made, counted: each one's number
(made) */
static unsigned long queue_made;

/* (the game's) the next command, to fill in, or NULL with the ring full;
the mixer sees it once it is published */
static struct mixer_command *mixer_queue_command(unsigned long type, void *object)
{
	struct mixer_command *command;

	if (mixer_queue.written - __atomic_load_n(&mixer_queue.taken, __ATOMIC_ACQUIRE) >= MIXER_QUEUE_COMMANDS)
	{
		mixer_queue.deferred++;
		return NULL;
	}
	command = &mixer_queue.commands[mixer_queue.written % MIXER_QUEUE_COMMANDS];
	mixer_queue.written++;
	command->type = type;
	command->object = object;
	return command;
}

/* (the game's) the commands written so far are the mixer's to take */
static void mixer_queue_publish(void)
{
	if (mixer_queue.published != mixer_queue.written)
		__atomic_store_n(&mixer_queue.published, mixer_queue.written, __ATOMIC_RELEASE);
}

/* (the game's) frees the blocks the mixer has handed back */
static void mixer_queue_collect(void)
{
	unsigned int released = __atomic_load_n(&mixer_queue.released, __ATOMIC_ACQUIRE);
	unsigned int freed = mixer_queue.freed;

	if (freed == released)
		return;
	while (freed != released)
	{
		free(mixer_queue.blocks[freed % MIXER_RELEASE_BLOCKS]);
		freed++;
		mixer_queue.owed--;
	}
	__atomic_store_n(&mixer_queue.freed, freed, __ATOMIC_RELEASE);
}

/* (the mixer's) a block it no longer holds, for the game to free; NULL
counts, for a packet with no samples */
static void mixer_queue_release(void *block)
{
	if (mixer_queue.released - __atomic_load_n(&mixer_queue.freed, __ATOMIC_ACQUIRE) >= MIXER_RELEASE_BLOCKS)
	{
		/* (never, by mixer_queue.owed; the block is not freed) */
		__atomic_fetch_add(&mixer_queue.faults, 1, __ATOMIC_RELAXED);
		return;
	}
	mixer_queue.blocks[mixer_queue.released % MIXER_RELEASE_BLOCKS] = block;
	__atomic_store_n(&mixer_queue.released, mixer_queue.released + 1, __ATOMIC_RELEASE);
}

/* (the mixer's) the voice's oldest packet leaves it, as a completed packet
did under the lock (stream_complete_head) */
static void voice_packet_drop(struct sdl_stream *stream)
{
	struct voice_packet *entry = &stream->packets[stream->packet_head];

	if (!entry->finished)
		stream->cursor = 0;
	mixer_queue_release(entry->samples);
	entry->samples = NULL;
	entry->finished = FALSE;
	stream->packet_head = (stream->packet_head + 1) % MAXIMUM_STREAM_PACKETS;
	stream->packet_count--;
}

/* (the mixer's) says how many of the packets the voice was sent are played
out or dropped: all but the ones it still holds unfinished. The packets
finish in the order they came, so the game's packet of number n is done once
this is past n */
static void voice_done_publish(struct sdl_stream *stream)
{
	unsigned long finished = 0;
	unsigned int done;

	while (finished < stream->packet_count &&
		stream->packets[(stream->packet_head + finished) % MAXIMUM_STREAM_PACKETS].finished)
		finished++;
	done = stream->packets_taken - (unsigned int)(stream->packet_count - finished);
	if (done != stream->packets_done)
		__atomic_store_n(&stream->packets_done, done, __ATOMIC_RELEASE);
}

/* (the mixer's, with the lock) does what a command's call did under the
lock */
static void mixer_queue_apply(const struct mixer_command *command)
{
	struct sdl_stream *stream = (struct sdl_stream *)command->object, **link;
	struct sdl_buffer *buffer = (struct sdl_buffer *)command->object, **buffer_link;
	const struct buffer_change *change = &command->data.change;
	struct voice_packet *entry;
	unsigned long count;

	switch (command->type)
	{
	case MIXER_COMMAND_SETTINGS:
		master_volume = command->data.settings.master_volume;
		reverb_enabled = command->data.settings.reverb_enabled;
		stereo_doppler_enabled = command->data.settings.stereo_doppler_enabled;
		hrtf_enabled = command->data.settings.hrtf_enabled;
		resampler_mode = (enum resampler_mode)command->data.settings.resampler_mode;
		break;
	case MIXER_COMMAND_LISTENER:
		listener = command->data.listener;
		break;
	case MIXER_COMMAND_ENVIRONMENT:
		environment = command->data.environment.properties;
		environment_serial = command->data.environment.serial;
		break;
	case MIXER_COMMAND_STREAM_ADD:
		/* (newest first, as the lock left them: at the head, but for one
		held back whose command comes after a later stream's) */
		for (link = &streams; *link && (*link)->made > stream->made; link = &(*link)->next)
			;
		stream->next = *link;
		*link = stream;
		break;
	case MIXER_COMMAND_STREAM_PARAMETERS:
		VOICE_PARAMETERS_COPY(stream, &command->data.parameters);
		break;
	case MIXER_COMMAND_STREAM_PACKET:
		stream->packets_taken++;
		if (stream->packet_count == MAXIMUM_STREAM_PACKETS)
		{
			/* (never: the game holds no more than these itself) */
			__atomic_fetch_add(&mixer_queue.faults, 1, __ATOMIC_RELAXED);
			mixer_queue_release(command->data.packet.samples);
			break;
		}
		entry = &stream->packets[(stream->packet_head + stream->packet_count) % MAXIMUM_STREAM_PACKETS];
		entry->samples = command->data.packet.samples;
		entry->frames = command->data.packet.frames;
		entry->finished = FALSE;
		if (!stream->packet_count)
		{
			/* a stream that ran dry starts over (stream_process) */
			stream->cursor = 0;
			resampler_reset(stream);
			stream->gains_valid = FALSE;
		}
		stream->packet_count++;
		break;
	case MIXER_COMMAND_STREAM_COMPLETE:
		for (count = command->data.count; count && stream->packet_count; count--)
			voice_packet_drop(stream);
		if (count)
			__atomic_fetch_add(&mixer_queue.faults, 1, __ATOMIC_RELAXED);
		break;
	case MIXER_COMMAND_STREAM_FLUSH:
		/* (stream_flush; the game's side says that the voice is no longer
		positioned, with its parameters: queued_stream_flush) */
		voice_cut(stream);
		while (stream->packet_count)
			voice_packet_drop(stream);
		stream->cursor = 0;
		resampler_reset(stream);
		break;
	case MIXER_COMMAND_STREAM_REMOVE:
		for (link = &streams; *link; link = &(*link)->next)
		{
			if (*link == stream)
			{
				*link = stream->next;
				break;
			}
		}
		while (stream->packet_count)
			voice_packet_drop(stream);
		mixer_queue_release(stream);
		break;
	case MIXER_COMMAND_BUFFER_ADD:
		for (buffer_link = &buffers; *buffer_link && (*buffer_link)->made > buffer->made;
			buffer_link = &(*buffer_link)->next)
			;
		buffer->next = *buffer_link;
		*buffer_link = buffer;
		break;
	case MIXER_COMMAND_BUFFER_CHANGE:
		if (change->flags & BUFFER_CHANGE_DATA)
		{
			mixer_queue_release(buffer->samples);
			buffer->samples = change->samples;
			buffer->frames = buffer->loop_end = change->frames;
			buffer->loop_start = 0;
			buffer->position = 0;
			buffer->playing = FALSE;
			buffer->current_volume = 0;
		}
		if (change->flags & BUFFER_CHANGE_LOOP)
		{
			buffer->loop_start = change->loop_start;
			buffer->loop_end = change->loop_end;
			if (buffer->looping && buffer->position >= buffer->loop_end)
				buffer->position = buffer->loop_start;
		}
		if (change->flags & BUFFER_CHANGE_POSITION)
			buffer->position = change->position;
		if (change->flags & BUFFER_CHANGE_STOP)
		{
			buffer->playing = FALSE;
			buffer->current_volume = 0;
		}
		if (change->flags & BUFFER_CHANGE_LOOPING)
		{
			buffer->looping = change->looping;
			if (buffer->looping && buffer->position >= buffer->loop_end)
				buffer->position = buffer->loop_start;
		}
		if (change->flags & BUFFER_CHANGE_PLAY)
			buffer->playing = buffer->frames != 0;
		if (change->flags & BUFFER_CHANGE_RATE)
			buffer->rate = change->rate;
		if (change->flags & BUFFER_CHANGE_VOLUME)
			buffer->volume = change->volume;
		break;
	case MIXER_COMMAND_BUFFER_REMOVE:
		for (buffer_link = &buffers; *buffer_link && *buffer_link != buffer; buffer_link = &(*buffer_link)->next)
			;
		if (*buffer_link)
			*buffer_link = buffer->next;
		mixer_queue_release(buffer->samples);
		mixer_queue_release(buffer);
		break;
	default:
		__atomic_fetch_add(&mixer_queue.faults, 1, __ATOMIC_RELAXED);
		break;
	}
}

/* (the mixer's, with the lock, as a mix starts) what the game has published */
static void mixer_queue_take(void)
{
	unsigned int published = __atomic_load_n(&mixer_queue.published, __ATOMIC_ACQUIRE);
	unsigned int taken = mixer_queue.taken;

	if (taken == published)
		return;
	while (taken != published)
	{
		mixer_queue_apply(&mixer_queue.commands[taken % MIXER_QUEUE_COMMANDS]);
		taken++;
	}
	/* (the game may write over them from here) */
	__atomic_store_n(&mixer_queue.taken, taken, __ATOMIC_RELEASE);
}

/* (the game's) the settings, the listener and the environment to the mixer,
those that changed; what finds no room stays changed */
static void mixer_wanted_emit(void)
{
	struct mixer_command *command;

	if (mixer_wanted.settings_changed)
	{
		command = mixer_queue_command(MIXER_COMMAND_SETTINGS, NULL);
		if (command)
		{
			command->data.settings = mixer_wanted.settings;
			mixer_wanted.settings_changed = FALSE;
		}
	}
	if (mixer_wanted.listener_changed)
	{
		/* (the game sets the listener every frame, moved or not) */
		if (!memcmp(&mixer_wanted.listener, &mixer_wanted.listener_given, sizeof(mixer_wanted.listener)))
		{
			mixer_wanted.listener_changed = FALSE;
		}
		else
		{
			command = mixer_queue_command(MIXER_COMMAND_LISTENER, NULL);
			if (command)
			{
				command->data.listener = mixer_wanted.listener;
				mixer_wanted.listener_given = mixer_wanted.listener;
				mixer_wanted.listener_changed = FALSE;
			}
		}
	}
	if (mixer_wanted.environment_changed)
	{
		command = mixer_queue_command(MIXER_COMMAND_ENVIRONMENT, NULL);
		if (command)
		{
			command->data.environment.properties = mixer_wanted.environment;
			command->data.environment.serial = mixer_wanted.environment_serial;
			mixer_wanted.environment_changed = FALSE;
		}
	}
}

/* (the game's) a stream's parameters to the mixer, unless it has them (the
game sets them every frame, changed or not); FALSE with no room */
static BOOL queued_stream_parameters_emit(struct queued_stream *stream)
{
	struct mixer_command *command;

	if (!stream->wanted_changed)
		return TRUE;
	if (memcmp(&stream->wanted, &stream->given, sizeof(stream->wanted)))
	{
		command = mixer_queue_command(MIXER_COMMAND_STREAM_PARAMETERS, &stream->voice);
		if (!command)
			return FALSE;
		command->data.parameters = stream->wanted;
		stream->given = stream->wanted;
	}
	stream->wanted_changed = FALSE;
	return TRUE;
}

/* (the game's) what the mixer has yet to be told of a stream, in the order
it must take it: that it exists; the packets completed, which leave the
voice before a new one joins them; a flush, after what its cut plays by (the
listener, the settings, the voice's parameters: voice_cut), then the packets
not yet sent, after the same. It stops at the first thing that finds no
room, and the next call takes it up from there; with room, each call's own
command goes as the call is made, in the calls' order. (A released stream's
is mixer_queue_sweep's.) */
static void queued_stream_emit(struct queued_stream *stream)
{
	struct mixer_command *command;

	if (stream->remove_pending)
		return;
	if (stream->add_pending)
	{
		command = mixer_queue_command(MIXER_COMMAND_STREAM_ADD, &stream->voice);
		if (!command)
			return;
		stream->add_pending = FALSE;
	}
	if (stream->completes_pending)
	{
		command = mixer_queue_command(MIXER_COMMAND_STREAM_COMPLETE, &stream->voice);
		if (!command)
			return;
		command->data.count = stream->completes_pending;
		stream->completes_pending = 0;
	}
	if (!stream->flush_pending && (!stream->unsent || stream->flushing))
		return;
	mixer_wanted_emit();
	if (!queued_stream_parameters_emit(stream))
		return;
	if (stream->flush_pending)
	{
		command = mixer_queue_command(MIXER_COMMAND_STREAM_FLUSH, &stream->voice);
		if (!command)
			return;
		stream->flush_pending = FALSE;
	}
	/* (none while its flush runs: a packet a callback of the flush's
	submits is flushed with the rest, as under the lock) */
	while (stream->unsent && !stream->flushing)
	{
		struct queued_packet *entry = &stream->packets[
			(stream->packet_head + stream->packet_count - stream->unsent) % MAXIMUM_STREAM_PACKETS];

		if (mixer_queue.owed >= MIXER_RELEASE_BLOCKS)
		{
			mixer_queue.deferred++;
			return;
		}
		command = mixer_queue_command(MIXER_COMMAND_STREAM_PACKET, &stream->voice);
		if (!command)
			return;
		command->data.packet.samples = entry->samples;
		command->data.packet.frames = entry->frames;
		/* (the mixer's from here: it comes back as a block) */
		entry->samples = NULL;
		entry->sent = TRUE;
		entry->number = stream->packets_sent++;
		stream->unsent--;
		mixer_queue.owed++;
	}
}

/* (the game's) what the mixer has yet to be told of a buffer: that it
exists, then its changes, as one command */
static void queued_buffer_emit(struct queued_buffer *buffer)
{
	struct mixer_command *command;

	if (buffer->remove_pending)
		return;
	if (buffer->add_pending)
	{
		command = mixer_queue_command(MIXER_COMMAND_BUFFER_ADD, &buffer->voice);
		if (!command)
			return;
		buffer->add_pending = FALSE;
	}
	if (!buffer->wanted.flags)
		return;
	/* (new samples: the old ones come back as a block, or NULL for none) */
	if ((buffer->wanted.flags & BUFFER_CHANGE_DATA) && mixer_queue.owed >= MIXER_RELEASE_BLOCKS)
	{
		mixer_queue.deferred++;
		return;
	}
	command = mixer_queue_command(MIXER_COMMAND_BUFFER_CHANGE, &buffer->voice);
	if (!command)
		return;
	command->data.change = buffer->wanted;
	if (buffer->wanted.flags & BUFFER_CHANGE_DATA)
	{
		buffer->wanted.samples = NULL;
		mixer_queue.owed++;
	}
	buffer->wanted.flags = 0;
}

/* (the game's: a commit, DirectSoundDoWork, a release) frees what the mixer
handed back, and sends it everything that changed or was held back: the
listener and the settings, each stream's and each buffer's, and the streams
and buffers released, which leave the game's lists as their command goes */
static void mixer_queue_sweep(void)
{
	struct queued_stream *stream, **link;
	struct queued_buffer *buffer, **buffer_link;

	mixer_queue_collect();
	mixer_wanted_emit();
	for (link = &queued_streams; *link; )
	{
		stream = *link;
		if (!stream->remove_pending)
		{
			queued_stream_emit(stream);
			if (!stream->add_pending)
				queued_stream_parameters_emit(stream);
		}
		else if (!queue_completing)
		{
			if (stream->add_pending)
			{
				/* (the mixer never had it, nor a packet of its) */
				*link = stream->next;
				free(stream);
				continue;
			}
			/* (the stream comes back as a block; its flush and the
			packets completed need not be told: the mixer drops what the
			voice holds) */
			if (mixer_queue.owed >= MIXER_RELEASE_BLOCKS)
			{
				mixer_queue.deferred++;
			}
			else if (mixer_queue_command(MIXER_COMMAND_STREAM_REMOVE, &stream->voice))
			{
				*link = stream->next;
				mixer_queue.owed++;
				continue;
			}
		}
		link = &stream->next;
	}
	for (buffer_link = &queued_buffers; *buffer_link; )
	{
		buffer = *buffer_link;
		if (!buffer->remove_pending)
		{
			queued_buffer_emit(buffer);
		}
		else if (buffer->add_pending)
		{
			/* (the mixer never had it: IDirectSoundBuffer_Release freed
			the samples it was to be sent) */
			*buffer_link = buffer->next;
			free(buffer);
			continue;
		}
		else if (mixer_queue.owed + 2 > MIXER_RELEASE_BLOCKS)
		{
			mixer_queue.deferred++;
		}
		else if (mixer_queue_command(MIXER_COMMAND_BUFFER_REMOVE, &buffer->voice))
		{
			/* (its samples, or NULL, and the buffer come back as blocks) */
			*buffer_link = buffer->next;
			mixer_queue.owed += 2;
			continue;
		}
		buffer_link = &buffer->next;
	}
	mixer_queue_publish();
}

/* (the game's: the DirectSound object's last release) leaves nothing with
the mixer that a stream or buffer still alive does not hold: with the
mixer's lock, which waits for a mix in progress to end, the game's thread
takes its commands as the mixer would, and frees what comes back. The one
place the game waits for the mixer: the game is closing its sound, and what
was released must be freed whether a mixer runs or not */
static void mixer_queue_drain(void)
{
	unsigned long pass;

	/* (twice: what the first pass frees makes room for what was held back) */
	for (pass = 0; pass < 2; pass++)
	{
		mixer_queue_sweep();
		mixer_lock_take();
		mixer_queue_take();
		pthread_mutex_unlock(&mixer_lock);
	}
	mixer_queue_collect();
}

static void mix(float *output, unsigned long frames)
{
	struct sdl_stream *stream;
	DSI3DL2LISTENER properties;
	BOOL enabled, changed = FALSE;
	unsigned long serial = 0;

	memset(output, 0, frames * output_channels * sizeof(float));
	memset(reverb.send, 0, frames * sizeof(float));
	pthread_mutex_lock(&mixer_lock);
	if (mixer_queued)
		mixer_queue_take();
	enabled = reverb_enabled;
	/* each voice once: after a voice the lock goes to a thread that waits
	for it (mixer_hand_over), which may add or remove voices, so the list
	is then walked again, past the voices this mix has done */
	mix_pass++;
	for (stream = streams; stream; stream = stream ? stream->next : streams)
	{
		if (stream->mixed_pass == mix_pass)
			continue;
		stream->mixed_pass = mix_pass;
		mix_voice(stream, output, reverb.send, frames);
		mix_cut(stream, output, reverb.send, frames);
		if (mixer_queued)
			voice_done_publish(stream);
		if (mixer_hand_over())
			stream = NULL;
	}
	mix_buffers(output, frames);
	/* a new environment, once the fade to the last is over */
	if (reverb.serial != environment_serial && !reverb.fade)
	{
		properties = environment;
		serial = environment_serial;
		changed = TRUE;
	}
	pthread_mutex_unlock(&mixer_lock);
	if (changed)
		reverb_update(&properties, serial);
	/* the reverb runs while something reverberates, and stops once it is
	turned off and faded out, or quiet */
	if (!reverb.silent || (enabled && reverb_sent(reverb.send, frames)))
	{
		reverb_process(reverb.send, output, frames, enabled ? 1.0f : 0.0f);
		if ((!enabled && reverb.level <= 0.0f) || reverb.quiet > REVERB_QUIET_FRAMES)
			reverb_clear();
	}
	/* OpenH1's Xbox captures put the final game mix at half the voice sum. */
	{
		unsigned long sample;
		for (sample = 0; sample < frames * output_channels; sample++)
			output[sample] *= 0.5f;
	}
	lfe_lowpass(output, frames);
	/* the players' voices (voice_audio.c), dry, under the limiter; on 5.1
	from the front pair */
	if (output_channels == 6)
	{
		float voices[MIX_CHUNK_FRAMES * OUTPUT_CHANNELS];
		unsigned long frame;

		memset(voices, 0, frames * OUTPUT_CHANNELS * sizeof(float));
		voice_audio_mix(voices, frames);
		for (frame = 0; frame < frames; frame++)
		{
			output[frame * 6] += voices[frame * 2];
			output[frame * 6 + 1] += voices[frame * 2 + 1];
		}
	}
	else
	{
		voice_audio_mix(output, frames);
	}
	limit(output, frames);
}

/* ---------- output */

/* how often and how long threads waited for the mixer since the last call
(display.stats_log's line, port/linux/game/stats_log.c): the calls that
found its lock taken (mixer_lock_take), which with the queue is none while
the game plays. It takes no lock itself */
void dsound_mixer_wait_statistics(unsigned long *count, unsigned long *microseconds, unsigned long *longest)
{
	*count = __atomic_exchange_n(&mixer_wait_count, 0, __ATOMIC_RELAXED);
	*microseconds = __atomic_exchange_n(&mixer_wait_microseconds, 0, __ATOMIC_RELAXED);
	*longest = __atomic_exchange_n(&mixer_wait_longest, 0, __ATOMIC_RELAXED);
}

/* (the game's thread) the queue's counts since the sound started: how often
something of the game's found no room and was held back, and the mixer's
faults; and the commands the mixer has yet to take */
void dsound_mixer_queue_statistics(unsigned long *deferred, unsigned long *faults, unsigned long *waiting)
{
	*deferred = mixer_queue.deferred;
	*faults = __atomic_load_n(&mixer_queue.faults, __ATOMIC_RELAXED);
	*waiting = mixer_queue.written - __atomic_load_n(&mixer_queue.taken, __ATOMIC_ACQUIRE);
}

static SDL_AudioStream *audio_stream;
static BOOL audio_started = FALSE;
/* the device it plays on (audio.output_device), and when it was looked at */
static char audio_device_name[PLATFORM_AUDIO_DEVICE_NAME_SIZE];
static unsigned long audio_device_read_at = (unsigned long)-1;

/* audio.output_device ("default": the system's; none on Android) */
static const char *audio_device_setting(void)
{
	const char *name = config_string("audio.output_device");

	return name && name[0] ? name : "default";
}

static void SDLCALL audio_callback(void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount)
{
	float buffer[MIX_CHUNK_FRAMES * MAXIMUM_OUTPUT_CHANNELS];

	(void)userdata;
	(void)total_amount;
	while (additional_amount > 0)
	{
		unsigned long frames = (unsigned long)additional_amount / (output_channels * sizeof(float));

		if (frames > MIX_CHUNK_FRAMES)
			frames = MIX_CHUNK_FRAMES;
		if (!frames)
			frames = 1;
		mix(buffer, frames);
		SDL_PutAudioStreamData(stream, buffer, (int)(frames * output_channels * sizeof(float)));
		additional_amount -= (int)(frames * output_channels * sizeof(float));
	}
}

/* without a device, drain voices in real time */
static void *silent_clock_thread(void *parameter)
{
	float buffer[480 * MAXIMUM_OUTPUT_CHANNELS];
	struct timespec next;

	(void)parameter;
	clock_gettime(CLOCK_MONOTONIC, &next);
	for (;;)
	{
		mix(buffer, 480);
		next.tv_nsec += 10000000L;
		if (next.tv_nsec >= 1000000000L)
		{
			next.tv_nsec -= 1000000000L;
			next.tv_sec++;
		}
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
	}
	return NULL;
}

/* audio.channels: "stereo", "5.1", or "auto" for 5.1 when the device has
at least six channels. Android and the browser play stereo */
static unsigned long choose_output_channels(SDL_AudioDeviceID device)
{
#if defined(HALO_ANDROID) || defined(HALO_WEB) || defined(HALO_ARM64_GUEST)
	(void)device;
	return 2;
#else
	const char *setting = config_string("audio.channels");
	SDL_AudioSpec format;

	if (!strcmp(setting, "5.1"))
		return 6;
	if (strcmp(setting, "auto"))
	{
		if (strcmp(setting, "stereo"))
			platform_log("audio.channels \"%s\" is not \"auto\", \"stereo\" or \"5.1\"; using stereo", setting);
		return 2;
	}
	if ((SDL_GetAudioDeviceFormat(device, &format, NULL) ||
		SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &format, NULL)) && format.channels >= 6)
		return 6;
	return 2;
#endif
}

static void audio_start(void)
{
	SDL_AudioSpec spec;

	if (audio_started)
		return;
	audio_started = TRUE;
	master_volume = (float)config_real("audio.volume");
	reverb_enabled = config_boolean("audio.reverb");
	stereo_doppler_enabled = config_boolean("audio.stereo_doppler");
	hrtf_enabled = config_boolean("audio.hrtf");
	resampler_mode = resampler_mode_read();
	hrtf_initialize();
	resampler_initialize();
	resampler_phases_initialize();
	reverb_initialize();
	/* the queue, unless debug.mixer_lock: chosen before a stream or a buffer
	exists and before a mixer runs, and the game's side starts from what
	the mixer starts from (the queue) */
	mixer_queued = !config_boolean("debug.mixer_lock");
	mixer_wanted.settings.master_volume = master_volume;
	mixer_wanted.settings.reverb_enabled = reverb_enabled;
	mixer_wanted.settings.stereo_doppler_enabled = stereo_doppler_enabled;
	mixer_wanted.settings.hrtf_enabled = hrtf_enabled;
	mixer_wanted.settings.resampler_mode = resampler_mode;
	mixer_wanted.listener = listener;
	mixer_wanted.listener_given = listener;
	mixer_wanted.environment = environment;
	mixer_wanted.environment_serial = environment_serial;

	if (config_boolean("audio.enabled") && platform_sdl_initialize())
	{
		snprintf(audio_device_name, sizeof(audio_device_name), "%s", audio_device_setting());
		mixer_handoff = config_boolean("debug.mixer_handoff") != 0;
		output_channels = choose_output_channels(platform_audio_device(FALSE, audio_device_name));
		platform_log("sound: %s", output_channels == 6 ? "5.1 surround" : "stereo");
		spec.format = SDL_AUDIO_F32;
		spec.channels = (int)output_channels;
		spec.freq = OUTPUT_RATE;
#ifdef HALO_ARM64_GUEST
		/* frames per callback: on Android each callback is handed to a thread
		that can run the guest (host_sdl.c): 512 left it too little time and
		the menus' music broke up, which 1024 does not (about 21 ms at 48 kHz,
		11 ms more than 512) */
		SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
#elif !defined(HALO_WEB)
		/* (a browser's, SDL's own: with room for the page's scheduling, which
		512 frames underran) */
		{
			/* audio.buffer_frames: the device's buffer (port_config.c) */
			long buffer_frames = config_integer("audio.buffer_frames");
			char frames[16];

			if (buffer_frames < 64)
				buffer_frames = 64;
			if (buffer_frames > 8192)
				buffer_frames = 8192;
			snprintf(frames, sizeof(frames), "%ld", buffer_frames);
			SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, frames);
		}
#endif
		audio_device_read_at = config_changes();
		audio_stream = SDL_OpenAudioDeviceStream(platform_audio_device(FALSE, audio_device_name), &spec,
			audio_callback, NULL);
		if (!audio_stream && strcmp(audio_device_name, "default"))
			audio_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_callback, NULL);
		if (audio_stream)
		{
			SDL_ResumeAudioStreamDevice(audio_stream);
			return;
		}
		platform_log("cannot open an audio device (%s); sound is silent", SDL_GetError());
		output_channels = 2;
	}
	{
		pthread_t thread;

		pthread_create(&thread, NULL, silent_clock_thread, NULL);
		pthread_detach(thread);
	}
}

/* (the event thread, each frame: sdl_platform.c) audio.output_device
changed (Settings > Audio): the sound goes on on the new device, else the
system's default */
void dsound_sdl_output_device_check(void)
{
	SDL_AudioSpec spec;
	SDL_AudioStream *stream;

	if (!audio_stream || audio_device_read_at == config_changes())
		return;
	audio_device_read_at = config_changes();
	if (!strcmp(audio_device_name, audio_device_setting()))
		return;
	snprintf(audio_device_name, sizeof(audio_device_name), "%s", audio_device_setting());
	spec.format = SDL_AUDIO_F32;
	/* (the game's mix bins are set for the channels the sound started with;
	SDL turns them into the new device's) */
	spec.channels = (int)output_channels;
	spec.freq = OUTPUT_RATE;
	SDL_DestroyAudioStream(audio_stream);
	stream = SDL_OpenAudioDeviceStream(platform_audio_device(FALSE, audio_device_name), &spec, audio_callback, NULL);
	if (!stream)
		stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_callback, NULL);
	audio_stream = stream;
	if (audio_stream)
	{
		SDL_ResumeAudioStreamDevice(audio_stream);
		platform_log("audio: playing on %s", audio_device_name);
	}
	else
	{
		pthread_t thread;

		/* (none at all: the voices drained in real time, as at the start) */
		platform_log("audio: cannot open an audio device (%s); sound is silent", SDL_GetError());
		pthread_create(&thread, NULL, silent_clock_thread, NULL);
		pthread_detach(thread);
	}
}

/* ---------- completion */

static void packet_release(struct voice_packet *entry)
{
	free(entry->samples);
	entry->samples = NULL;
}

/* completes the head packet; called with the lock held, which the game's
callback runs without */
static void stream_complete_head(struct sdl_stream *stream, DWORD status, DWORD completed_size)
{
	struct voice_packet *entry = &stream->packets[stream->packet_head];
	XMEDIAPACKET packet = entry->packet;

	/* (one not played to its end, flushed: the cursor was its place, and the
	mixer may take the next while the lock is let go below) */
	if (!entry->finished)
		stream->cursor = 0;
	packet_release(entry);
	entry->finished = FALSE;
	stream->packet_head = (stream->packet_head + 1) % MAXIMUM_STREAM_PACKETS;
	stream->packet_count--;
	if (packet.pdwCompletedSize)
		*packet.pdwCompletedSize = completed_size;
	if (packet.pdwStatus)
		*packet.pdwStatus = status;
	if (stream->callback)
	{
		pthread_mutex_unlock(&mixer_lock);
		stream->callback(stream->context, packet.pContext, status);
		mixer_lock_take();
	}
	else if (packet.hCompletionEvent)
	{
		SetEvent(packet.hCompletionEvent);
	}
}

static void streams_complete_finished(void)
{
	struct sdl_stream *stream;

	mixer_lock_take();
	for (stream = streams; stream; stream = stream->next)
	{
		while (stream->packet_count && stream->packets[stream->packet_head].finished)
			stream_complete_head(stream, XMEDIAPACKET_STATUS_SUCCESS, stream->packets[stream->packet_head].packet.dwMaxSize);
	}
	pthread_mutex_unlock(&mixer_lock);
}

/* ---------- stream interface */

static struct sdl_stream *stream_from_interface(void *stream)
{
	return (struct sdl_stream *)stream;
}

static ULONG STDMETHODCALLTYPE stream_add_reference(IDirectSoundStream *object)
{
	struct sdl_stream *stream = stream_from_interface(object);
	ULONG count;

	mixer_lock_take();
	count = ++stream->reference_count;
	pthread_mutex_unlock(&mixer_lock);
	return count;
}

static HRESULT STDMETHODCALLTYPE stream_flush(IDirectSoundStream *object);

static ULONG STDMETHODCALLTYPE stream_release(IDirectSoundStream *object)
{
	struct sdl_stream *stream = stream_from_interface(object);
	struct sdl_stream **link;
	ULONG count;

	mixer_lock_take();
	count = --stream->reference_count;
	pthread_mutex_unlock(&mixer_lock);
	if (count)
		return count;

	stream_flush(object);
	mixer_lock_take();
	for (link = &streams; *link; link = &(*link)->next)
	{
		if (*link == stream)
		{
			*link = stream->next;
			break;
		}
	}
	pthread_mutex_unlock(&mixer_lock);
	free(stream);
	return 0;
}

static HRESULT STDMETHODCALLTYPE stream_get_info(IDirectSoundStream *object, LPXMEDIAINFO information)
{
	struct sdl_stream *stream = stream_from_interface(object);

	memset(information, 0, sizeof(*information));
	information->dwFlags = XMO_STREAMF_FIXED_SAMPLE_SIZE | XMO_STREAMF_INPUT_ASYNC;
	information->dwInputSize = stream->adpcm ? XBOX_ADPCM_BLOCK_BYTES * stream->channels : 2 * stream->channels;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_get_status(IDirectSoundStream *object, LPDWORD status)
{
	struct sdl_stream *stream = stream_from_interface(object);

	mixer_lock_take();
	*status = stream->packet_count < MAXIMUM_STREAM_PACKETS ? XMO_STATUSF_ACCEPT_INPUT_DATA : 0;
	pthread_mutex_unlock(&mixer_lock);
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_process(IDirectSoundStream *object, LPCXMEDIAPACKET input, LPCXMEDIAPACKET output)
{
	struct sdl_stream *stream = stream_from_interface(object);
	struct voice_packet *entry;
	unsigned long frames = 0;
	short *samples;

	(void)output;
	if (!input)
		return E_INVALIDARG;
	/* decode outside the lock */
	samples = stream->adpcm ?
		decode_adpcm(input->pvBuffer, input->dwMaxSize, stream->channels, &frames) :
		decode_pcm(input->pvBuffer, input->dwMaxSize, stream->channels, &frames);
	mixer_lock_take();
	if (stream->packet_count == MAXIMUM_STREAM_PACKETS)
	{
		pthread_mutex_unlock(&mixer_lock);
		free(samples);
		return E_OUTOFMEMORY;
	}
	entry = &stream->packets[(stream->packet_head + stream->packet_count) % MAXIMUM_STREAM_PACKETS];
	entry->packet = *input;
	entry->samples = samples;
	entry->frames = samples ? frames : 0;
	entry->finished = FALSE;
	if (input->pdwStatus)
		*input->pdwStatus = XMEDIAPACKET_STATUS_PENDING;
	if (input->pdwCompletedSize)
		*input->pdwCompletedSize = 0;
	if (!stream->packet_count)
	{
		/* a stream that ran dry starts over */
		stream->cursor = 0;
		resampler_reset(stream);
		stream->gains_valid = FALSE;
	}
	stream->packet_count++;
	pthread_mutex_unlock(&mixer_lock);
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_discontinuity(IDirectSoundStream *object)
{
	(void)object;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE stream_flush(IDirectSoundStream *object)
{
	struct sdl_stream *stream = stream_from_interface(object);

	mixer_lock_take();
	if (stream->flushing)
	{
		pthread_mutex_unlock(&mixer_lock);
		return S_OK;
	}
	voice_cut(stream);
	/* Completion callbacks release the lock. Only the captured fade may
	play then, not the packets still awaiting cancellation. */
	stream->flushing = TRUE;
	while (stream->packet_count)
	{
		struct voice_packet *head = &stream->packets[stream->packet_head];

		/* Cancellation is synchronous. SUCCESS would let the game's
		completion callback refill the stream we are stopping. */
		stream_complete_head(stream, XMEDIAPACKET_STATUS_FLUSHED,
			head->finished ? head->packet.dwMaxSize : 0);
	}
	stream->flushing = FALSE;
	stream->cursor = 0;
	resampler_reset(stream);
	/* (the next sound on the channel says where it is) */
	stream->stereo_positioned = FALSE;
	pthread_mutex_unlock(&mixer_lock);
	return S_OK;
}

/* (dsound_sdl_stream_set_stereo_position's, from its arguments. record: the
voice, under the lock, or what the game wants of it, with the queue. As the
game gives a 3D channel, there is no maximum distance) */
#define STEREO_POSITION_SET(record) \
	(record)->stereo_positioned = positioned && stream->channels == 2; \
	(record)->stereo_pan = pan < -1.0f ? -1.0f : (pan > 1.0f ? 1.0f : pan); \
	(record)->stereo_distance = distance > 0.0f ? distance : 0.0f; \
	(record)->stereo_distance_fade = distance_fade < 0.0f ? 0.0f : (distance_fade > 1.0f ? 1.0f : distance_fade); \
	(record)->stereo_approach = approach == approach ? approach : 0.0f; \
	(record)->minimum_distance = minimum_distance > 0.0f ? minimum_distance : 0.0f; \
	(record)->maximum_distance = 3.4e38f;

/* A stereo voice of a sound in the world (`positioned`) is panned towards
it, `pan` from -1 (left) to 1 (right), and muffled and reverberated as a 3D
voice is (its I3DL2 source, which the game sets as a 3D channel's), its room
send rolling off from `minimum_distance` with `distance`. The game fades its
volume with distance itself, by `distance_fade`. Not positioned, it plays as
the Xbox played every stereo sound, unpanned and dry. It is shifted as a 3D
voice is by `approach`, how fast it comes towards the listener in world units
a second (doppler_ratio). (sound_manager.c,
update_channels: sound_dsound_xbox.c calls this.) */
void dsound_sdl_stream_set_stereo_position(IDirectSoundStream *object, BOOL positioned, float pan,
	float distance, float minimum_distance, float distance_fade, float approach)
{
	struct sdl_stream *stream = stream_from_interface(object);

	if (mixer_queued)
	{
		struct queued_stream *queued = (struct queued_stream *)object;

		STEREO_POSITION_SET(&queued->wanted)
		queued->wanted_changed = TRUE;
		return;
	}
	mixer_lock_take();
	STEREO_POSITION_SET(stream)
	pthread_mutex_unlock(&mixer_lock);
}

static IDirectSoundStreamVtbl stream_vtable =
{
	stream_add_reference,
	stream_release,
	stream_get_info,
	stream_get_status,
	stream_process,
	stream_discontinuity,
	stream_flush,
};

/* ---------- stream interface, with the queue

The same calls on the game's own record of the stream (queued_stream). None
takes the mixer's lock, and none reads anything of the mixer's but the count
a voice publishes (packets_done): the queue. */

static struct queued_stream *queued_stream_from_interface(void *stream)
{
	return (struct queued_stream *)stream;
}

static ULONG STDMETHODCALLTYPE queued_stream_add_reference(IDirectSoundStream *object)
{
	struct queued_stream *stream = queued_stream_from_interface(object);

	return ++stream->voice.reference_count;
}

/* gives a packet back to the game, as stream_complete_head does: its size
and status, then the stream's callback or else the packet's event. (packet:
a copy, as the callback may submit a packet into the place it had) */
static void queued_packet_complete(struct queued_stream *stream, const XMEDIAPACKET *packet, DWORD status,
	DWORD completed_size)
{
	if (packet->pdwCompletedSize)
		*packet->pdwCompletedSize = completed_size;
	if (packet->pdwStatus)
		*packet->pdwStatus = status;
	if (stream->voice.callback)
		stream->voice.callback(stream->voice.context, packet->pContext, status);
	else if (packet->hCompletionEvent)
		SetEvent(packet->hCompletionEvent);
}

/* The game's packets go back to it at once, flushed, as under the lock; the
mixer cuts the voice and drops its packets when it takes the flush, at its
next mix (voice_cut), and until then plays what it has. A stream that holds
no packet has nothing for the mixer to flush: its voice is empty too, or
will be once the mixer has dropped the packets completed, and a voice
starts over with its next packet whether flushed or not. */
static HRESULT STDMETHODCALLTYPE queued_stream_flush(IDirectSoundStream *object)
{
	struct queued_stream *stream = queued_stream_from_interface(object);
	unsigned int done;

	if (stream->flushing)
		return S_OK;
	if (stream->packet_count)
	{
		done = __atomic_load_n(&stream->voice.packets_done, __ATOMIC_ACQUIRE);
		/* (the mixer is told before the game's callbacks run: what they
		do to the stream comes after its flush) */
		stream->flushing = TRUE;
		stream->flush_pending = TRUE;
		queued_stream_emit(stream);
		mixer_queue_publish();
		queue_completing++;
		while (stream->packet_count)
		{
			struct queued_packet *head = &stream->packets[stream->packet_head];
			XMEDIAPACKET packet = head->packet;
			/* (played out as far as the game knew: its size is whole) */
			BOOL played = head->sent && (int)(done - head->number) > 0;

			if (!head->sent)
			{
				/* (never the mixer's) */
				free(head->samples);
				stream->unsent--;
			}
			head->samples = NULL;
			stream->packet_head = (stream->packet_head + 1) % MAXIMUM_STREAM_PACKETS;
			stream->packet_count--;
			/* Cancellation is synchronous. SUCCESS would let the game's
			completion callback refill the stream we are stopping. */
			queued_packet_complete(stream, &packet, XMEDIAPACKET_STATUS_FLUSHED, played ? packet.dwMaxSize : 0);
		}
		queue_completing--;
		stream->flushing = FALSE;
	}
	/* (the next sound on the channel says where it is; the mixer hears it
	with the voice's parameters, before its next packet) */
	if (stream->wanted.stereo_positioned)
	{
		stream->wanted.stereo_positioned = FALSE;
		stream->wanted_changed = TRUE;
	}
	return S_OK;
}

/* The last release flushes the stream and tells the mixer to let the voice
go; the mixer hands the stream back when it has, and the game frees it then
(mixer_queue_sweep, mixer_queue_collect). */
static ULONG STDMETHODCALLTYPE queued_stream_release(IDirectSoundStream *object)
{
	struct queued_stream *stream = queued_stream_from_interface(object);
	ULONG count = --stream->voice.reference_count;

	if (count)
		return count;
	queued_stream_flush(object);
	stream->remove_pending = TRUE;
	mixer_queue_sweep();
	return 0;
}

static HRESULT STDMETHODCALLTYPE queued_stream_get_status(IDirectSoundStream *object, LPDWORD status)
{
	struct queued_stream *stream = queued_stream_from_interface(object);

	*status = stream->packet_count < MAXIMUM_STREAM_PACKETS ? XMO_STATUSF_ACCEPT_INPUT_DATA : 0;
	return S_OK;
}

/* The packet joins the game's record of the stream, which is what the
stream is full by, and goes to the mixer with the call if the ring has room
(queued_stream_emit): a stream is never refused a packet for the ring's
sake. */
static HRESULT STDMETHODCALLTYPE queued_stream_process(IDirectSoundStream *object, LPCXMEDIAPACKET input, LPCXMEDIAPACKET output)
{
	struct queued_stream *stream = queued_stream_from_interface(object);
	struct queued_packet *entry;
	unsigned long frames = 0;
	short *samples;

	(void)output;
	if (!input)
		return E_INVALIDARG;
	if (stream->packet_count == MAXIMUM_STREAM_PACKETS)
		return E_OUTOFMEMORY;
	samples = stream->voice.adpcm ?
		decode_adpcm(input->pvBuffer, input->dwMaxSize, stream->voice.channels, &frames) :
		decode_pcm(input->pvBuffer, input->dwMaxSize, stream->voice.channels, &frames);
	entry = &stream->packets[(stream->packet_head + stream->packet_count) % MAXIMUM_STREAM_PACKETS];
	entry->packet = *input;
	entry->samples = samples;
	entry->frames = samples ? frames : 0;
	entry->sent = FALSE;
	entry->number = 0;
	if (input->pdwStatus)
		*input->pdwStatus = XMEDIAPACKET_STATUS_PENDING;
	if (input->pdwCompletedSize)
		*input->pdwCompletedSize = 0;
	stream->packet_count++;
	stream->unsent++;
	queued_stream_emit(stream);
	mixer_queue_publish();
	return S_OK;
}

/* (DirectSoundDoWork) completes the packets the mixer has played out, a
stream's oldest first and the streams in the order of their list, as
streams_complete_finished does. The mixer is told to drop each before the
game's callback runs, so before whatever the callback submits */
static void queued_streams_complete_finished(void)
{
	struct queued_stream *stream;

	queue_completing++;
	for (stream = queued_streams; stream; stream = stream->next)
	{
		unsigned int done;

		if (!stream->packet_count || stream->remove_pending)
			continue;
		done = __atomic_load_n(&stream->voice.packets_done, __ATOMIC_ACQUIRE);
		/* (not one a callback up the stack is flushing) */
		while (stream->packet_count && !stream->flushing)
		{
			struct queued_packet *head = &stream->packets[stream->packet_head];
			XMEDIAPACKET packet = head->packet;

			if (!head->sent || (int)(done - head->number) <= 0)
				break;
			stream->packet_head = (stream->packet_head + 1) % MAXIMUM_STREAM_PACKETS;
			stream->packet_count--;
			stream->completes_pending++;
			queued_stream_emit(stream);
			queued_packet_complete(stream, &packet, XMEDIAPACKET_STATUS_SUCCESS, packet.dwMaxSize);
		}
	}
	queue_completing--;
}

/* (DirectSoundDoWork) says when the queue held something back, or the
mixer met what cannot happen: the first time, then each time there is twice
as much of it */
static void mixer_queue_report(void)
{
	static unsigned long deferred_said, faults_said;
	unsigned long faults = __atomic_load_n(&mixer_queue.faults, __ATOMIC_RELAXED);

	if (mixer_queue.deferred && mixer_queue.deferred >= 2 * deferred_said)
	{
		deferred_said = mixer_queue.deferred;
		platform_log("sound: the mixer is not taking what the game sends it (held back %lu times so far); "
			"nothing is lost", deferred_said);
	}
	if (faults && faults >= 2 * faults_said)
	{
		faults_said = faults;
		platform_log("sound: the mixer's queue is out of step with the game (%lu faults so far)", faults_said);
	}
}

static IDirectSoundStreamVtbl queued_stream_vtable =
{
	queued_stream_add_reference,
	queued_stream_release,
	stream_get_info,
	queued_stream_get_status,
	queued_stream_process,
	stream_discontinuity,
	queued_stream_flush,
};

/* ---------- the DirectSound object */

struct sdl_direct_sound
{
	ULONG reference_count;
};

static struct sdl_direct_sound direct_sound = { 0 };

HRESULT WINAPI DirectSoundCreate(LPGUID device_id, LPDIRECTSOUND *result, LPUNKNOWN outer)
{
	(void)device_id;
	(void)outer;
	audio_start();
	direct_sound.reference_count++;
	*result = (LPDIRECTSOUND)&direct_sound;
	return DS_OK;
}

ULONG WINAPI IDirectSound_Release(LPDIRECTSOUND sound)
{
	(void)sound;
	if (!direct_sound.reference_count)
		return 0;
	/* (the game is closing its sound: what it released is freed now,
	whether a mixer runs or not) */
	if (!--direct_sound.reference_count && mixer_queued)
		mixer_queue_drain();
	return direct_sound.reference_count;
}

VOID WINAPI DirectSoundDoWork(void)
{
	static unsigned long volume_read_at = (unsigned long)-1;

	/* (audio settings read again when the
	settings change: on the game's thread, not the mixer's, whose lock the
	config's file I/O would hold) */
	if (volume_read_at != config_changes())
	{
		float volume = (float)config_real("audio.volume");
		BOOL room = config_boolean("audio.reverb");
		BOOL stereo_doppler = config_boolean("audio.stereo_doppler");
		BOOL hrtf = config_boolean("audio.hrtf");
		int resampler = resampler_mode_read();

		volume_read_at = config_changes();
		if (mixer_queued)
		{
			mixer_wanted.settings.master_volume = volume;
			mixer_wanted.settings.reverb_enabled = room;
			mixer_wanted.settings.stereo_doppler_enabled = stereo_doppler;
			mixer_wanted.settings.hrtf_enabled = hrtf;
			mixer_wanted.settings.resampler_mode = resampler;
			mixer_wanted.settings_changed = TRUE;
		}
		else
		{
			mixer_lock_take();
			master_volume = volume;
			reverb_enabled = room;
			stereo_doppler_enabled = stereo_doppler;
			hrtf_enabled = hrtf;
			resampler_mode = resampler;
			pthread_mutex_unlock(&mixer_lock);
		}
	}
	if (mixer_queued)
	{
		/* (what came back first: room for what the callbacks submit) */
		mixer_queue_collect();
		queued_streams_complete_finished();
		mixer_queue_sweep();
		mixer_queue_report();
	}
	else
	{
		streams_complete_finished();
	}
}

VOID WINAPI DirectSoundUseFullHRTF(void)
{
	/* The measured full HRTF is already the default on every output. The
	user can override it with audio.hrtf; there is no reduced HRTF bank. */
}

HRESULT WINAPI IDirectSound_GetCaps(LPDIRECTSOUND sound, LPDSCAPS caps)
{
	(void)sound;
	memset(caps, 0, sizeof(*caps));
	caps->dwFree2DBuffers = 64;
	caps->dwFree3DBuffers = 64;
	caps->dwFreeBufferSGEs = 2047;
	caps->dwMemoryAllocated = 0;
	return DS_OK;
}

HRESULT WINAPI IDirectSound_GetSpeakerConfig(LPDIRECTSOUND sound, LPDWORD speaker_config)
{
	(void)sound;
	*speaker_config = output_channels == 6 ? DSSPEAKER_ENABLE_AC3 : DSSPEAKER_STEREO;
	return DS_OK;
}

HRESULT WINAPI IDirectSound_DownloadEffectsImage(LPDIRECTSOUND sound, LPCVOID image, DWORD image_size,
	LPCDSEFFECTIMAGELOC image_location, LPDSEFFECTIMAGEDESC *image_description)
{
	(void)sound;
	/* Halo's environment effect is implemented by dsound_xbox_reverb.inl;
	this backend does not execute uploaded MCPX DSP machine code. */
	(void)image;
	(void)image_size;
	(void)image_location;
	if (image_description)
		*image_description = NULL;
	return DS_OK;
}

/* With the queue, what the game set since its last commit goes to the mixer
here: the listener, the settings and every voice's parameters (the queue).
Under the lock each took effect as it was set. */
HRESULT WINAPI IDirectSound_CommitDeferredSettings(LPDIRECTSOUND sound)
{
	(void)sound;
	if (mixer_queued)
		mixer_queue_sweep();
	return DS_OK;
}

HRESULT WINAPI IDirectSound_SetMixBinHeadroom(LPDIRECTSOUND sound, DWORD mix_bin_mask, DWORD headroom) { (void)sound; (void)mix_bin_mask; (void)headroom; return DS_OK; }
HRESULT WINAPI IDirectSound_SetI3DL2Listener(LPDIRECTSOUND sound, LPCDSI3DL2LISTENER listener_properties, DWORD apply)
{
	(void)sound;
	(void)apply;
	if (mixer_queued)
	{
		mixer_wanted.environment = *listener_properties;
		mixer_wanted.environment_serial++;
		mixer_wanted.environment_changed = TRUE;
		return DS_OK;
	}
	mixer_lock_take();
	environment = *listener_properties;
	environment_serial++;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}

/* sets something of the listener (record): the mixer's, under the lock, or
what the game wants of it, which the next commit sends (the queue) */
#define LISTENER_SETTER(body) \
	if (mixer_queued) \
	{ \
		struct listener_state *record = &mixer_wanted.listener; \
		body; \
		mixer_wanted.listener_changed = TRUE; \
	} \
	else \
	{ \
		struct listener_state *record = &listener; \
		mixer_lock_take(); \
		body; \
		pthread_mutex_unlock(&mixer_lock); \
	} \
	return DS_OK;

HRESULT WINAPI IDirectSound_SetDistanceFactor(LPDIRECTSOUND sound, FLOAT factor, DWORD apply)
{
	(void)sound;
	(void)apply;
	LISTENER_SETTER(record->distance_factor = factor > 0.0f ? factor : 1.0f)
}

HRESULT WINAPI IDirectSound_SetRolloffFactor(LPDIRECTSOUND sound, FLOAT factor, DWORD apply)
{
	(void)sound;
	(void)apply;
	LISTENER_SETTER(record->rolloff_factor = factor >= 0.0f ? factor : 1.0f)
}

HRESULT WINAPI IDirectSound_SetPosition(LPDIRECTSOUND sound, FLOAT x, FLOAT y, FLOAT z, DWORD apply)
{
	(void)sound;
	(void)apply;
	LISTENER_SETTER(record->position[0] = x; record->position[1] = y; record->position[2] = z)
}

HRESULT WINAPI IDirectSound_SetVelocity(LPDIRECTSOUND sound, FLOAT x, FLOAT y, FLOAT z, DWORD apply)
{
	(void)sound;
	(void)apply;
	LISTENER_SETTER(record->velocity[0] = x; record->velocity[1] = y; record->velocity[2] = z)
}

static void normalize3(float *vector)
{
	float length = sqrtf(dot3(vector, vector));

	if (length > 1.0e-6f)
	{
		vector[0] /= length;
		vector[1] /= length;
		vector[2] /= length;
	}
}

HRESULT WINAPI IDirectSound_SetOrientation(LPDIRECTSOUND sound, FLOAT x_front, FLOAT y_front, FLOAT z_front,
	FLOAT x_top, FLOAT y_top, FLOAT z_top, DWORD apply)
{
	(void)sound;
	(void)apply;
	LISTENER_SETTER(
		record->front[0] = x_front;
		record->front[1] = y_front;
		record->front[2] = z_front;
		record->top[0] = x_top;
		record->top[1] = y_top;
		record->top[2] = z_top;
		normalize3(record->front);
		normalize3(record->top))
}

HRESULT WINAPI IDirectSound_CreateSoundStream(LPDIRECTSOUND sound, LPCDSSTREAMDESC description,
	LPDIRECTSOUNDSTREAM *result, LPUNKNOWN outer)
{
	struct sdl_stream *stream;
	struct queued_stream *queued = NULL;
	const WAVEFORMATEX *format = description->lpwfxFormat;

	(void)sound;
	(void)outer;
	/* (the sound has started, with the DirectSound object: the queue or
	the lock is chosen) */
	audio_start();
	if (mixer_queued)
	{
		queued = calloc(1, sizeof(*queued));
		stream = queued ? &queued->voice : NULL;
	}
	else
	{
		stream = calloc(1, sizeof(*stream));
	}
	if (!stream)
		return E_OUTOFMEMORY;
	stream->object.lpVtbl = queued ? &queued_stream_vtable : &stream_vtable;
	stream->reference_count = 1;
	stream->callback = description->lpfnCallback;
	stream->context = description->lpvContext;
	stream->adpcm = format && format->wFormatTag == WAVE_FORMAT_XBOX_ADPCM;
	stream->channels = format && format->nChannels == 2 ? 2 : 1;
	stream->sample_rate = format ? format->nSamplesPerSec : 0;
	stream->frequency = stream->sample_rate;
	/* (no cut playing: voice_cut) */
	stream->cut_played = CUT_FADE_FRAMES;
	stream->volume = 1.0f;
	/* DirectSound's default mix bins: a mono voice to both fronts, a
	stereo voice's channels to the front left and right */
	stream->mix_left = 1.0f;
	stream->mix_right = 1.0f;
	stream->surround_bins[0][0] = 1.0f;
	stream->surround_bins[stream->channels - 1][1] = 1.0f;
	stream->has_3d = (description->dwFlags & DSSTREAMCAPS_CTRL3D) != 0;
	stream->mode = DS3DMODE_NORMAL;
	stream->minimum_distance = DS3D_DEFAULTMINDISTANCE;
	stream->maximum_distance = DS3D_DEFAULTMAXDISTANCE;
	resampler_reset(stream);
	if (queued)
	{
		/* (the voice is the game's to write until the mixer has it: from
		here the game sets what it wants of it, and the mixer the voice) */
		VOICE_PARAMETERS_COPY(&queued->wanted, stream);
		queued->given = queued->wanted;
		stream->made = ++queue_made;
		queued->add_pending = TRUE;
		queued->next = queued_streams;
		queued_streams = queued;
		queued_stream_emit(queued);
		mixer_queue_publish();
	}
	else
	{
		mixer_lock_take();
		stream->next = streams;
		streams = stream;
		pthread_mutex_unlock(&mixer_lock);
	}
	*result = &stream->object;
	return DS_OK;
}

/* January-era DirectSound exports the game declares itself
(sound_dsound_xbox.c); the XDK 3911 headers no longer carry them */

void __stdcall DirectSoundStopStream(LPDIRECTSOUNDSTREAM stream)
{
	if (mixer_queued)
		queued_stream_flush(stream);
	else
		stream_flush(stream);
}

/* (with the queue, by the game's own count of the stream's packets, which
are the same packets: those not yet completed) */
unsigned long __stdcall DirectSoundGetStreamVoiceStatus(LPDIRECTSOUNDSTREAM stream)
{
	struct sdl_stream *record = stream_from_interface(stream);
	unsigned long active;

	if (mixer_queued)
		return queued_stream_from_interface(stream)->packet_count != 0;
	mixer_lock_take();
	active = record->packet_count != 0;
	pthread_mutex_unlock(&mixer_lock);
	return active;
}

/* sets something of a stream (record; voice is the stream's voice, for what
of it never changes): the voice's own, under the lock, or what the game
wants of it, which goes to the mixer with the next commit or the stream's
next packet or flush (the queue) */
#define STREAM_SETTER(body) \
	struct sdl_stream *voice = stream_from_interface(stream); \
	if (mixer_queued) \
	{ \
		struct voice_parameters *record = &((struct queued_stream *)voice)->wanted; \
		body; \
		((struct queued_stream *)voice)->wanted_changed = TRUE; \
	} \
	else \
	{ \
		struct sdl_stream *record = voice; \
		mixer_lock_take(); \
		body; \
		pthread_mutex_unlock(&mixer_lock); \
	} \
	return DS_OK;

HRESULT WINAPI IDirectSoundStream_SetFrequency(LPDIRECTSOUNDSTREAM stream, DWORD frequency)
{
	STREAM_SETTER(record->frequency = frequency ? frequency : voice->sample_rate)
}

HRESULT WINAPI IDirectSoundStream_SetVolume(LPDIRECTSOUNDSTREAM stream, LONG volume)
{
	STREAM_SETTER(record->volume = gain_from_millibels(volume))
}

/* the speaker bins of a mask, for 5.1, in the order of its set bits: a stereo
voice sends its left channel to the first, third, ... and its right to the
second, fourth, ... (the game's stereo voices on AC-3 take front left, front
right, back left, back right). The crosstalk, reverb and effect sends are not
speakers. volumes is NULL for 0 dB. (bins: a voice's surround_bins, or the
game's of it with the queue; channels: the voice's) */
static void stream_set_surround_bins(float (*bins)[MAXIMUM_OUTPUT_CHANNELS], unsigned long channels,
	DWORD mix_bin_mask, const LONG *volumes, BOOL clear)
{
	unsigned long bit, index = 0;

	if (clear)
		memset(bins, 0, 2 * sizeof(bins[0]));
	for (bit = 0; bit < 32; bit++)
	{
		if (!(mix_bin_mask & (1UL << bit)))
			continue;
		if ((1UL << bit) & DSMIXBIN_SPEAKER_MASK)
		{
			bins[channels == 2 ? index & 1 : 0][bit] =
				volumes ? gain_from_millibels(volumes[index]) : 1.0f;
		}
		index++;
	}
}

HRESULT WINAPI IDirectSoundStream_SetMixBins(LPDIRECTSOUNDSTREAM stream, DWORD mix_bin_mask)
{
	STREAM_SETTER(
		record->mix_left = (mix_bin_mask & DSMIXBIN_FRONT_LEFT) ? 1.0f : 0.0f;
		record->mix_right = (mix_bin_mask & DSMIXBIN_FRONT_RIGHT) ? 1.0f : 0.0f;
		stream_set_surround_bins(record->surround_bins, voice->channels, mix_bin_mask, NULL, TRUE))
}

/* the front pair's gains of a mask's volumes, and the speaker bins' */
static void stream_set_mix_bin_volumes(float *mix_left, float *mix_right, float (*bins)[MAXIMUM_OUTPUT_CHANNELS],
	unsigned long channels, DWORD mix_bin_mask, const LONG *volumes)
{
	unsigned long bit, index = 0;

	for (bit = 0; bit < 32; bit++)
	{
		if (!(mix_bin_mask & (1UL << bit)))
			continue;
		if ((1UL << bit) == DSMIXBIN_FRONT_LEFT)
			*mix_left = gain_from_millibels(volumes[index]);
		else if ((1UL << bit) == DSMIXBIN_FRONT_RIGHT)
			*mix_right = gain_from_millibels(volumes[index]);
		index++;
	}
	stream_set_surround_bins(bins, channels, mix_bin_mask, volumes, FALSE);
}

/* volumes come in the order of the set bits of the mask */
HRESULT WINAPI IDirectSoundStream_SetMixBinVolumes(LPDIRECTSOUNDSTREAM stream, DWORD mix_bin_mask, const LONG *volumes)
{
	STREAM_SETTER(stream_set_mix_bin_volumes(&record->mix_left, &record->mix_right, record->surround_bins,
		voice->channels, mix_bin_mask, volumes))
}

HRESULT WINAPI IDirectSoundStream_SetMode(LPDIRECTSOUNDSTREAM stream, DWORD mode, DWORD apply)
{
	(void)apply;
	STREAM_SETTER(record->mode = mode)
}

HRESULT WINAPI IDirectSoundStream_SetPosition(LPDIRECTSOUNDSTREAM stream, FLOAT x, FLOAT y, FLOAT z, DWORD apply)
{
	(void)apply;
	STREAM_SETTER(record->position[0] = x; record->position[1] = y; record->position[2] = z)
}

HRESULT WINAPI IDirectSoundStream_SetMinDistance(LPDIRECTSOUNDSTREAM stream, FLOAT distance, DWORD apply)
{
	(void)apply;
	STREAM_SETTER(record->minimum_distance = distance)
}

HRESULT WINAPI IDirectSoundStream_SetMaxDistance(LPDIRECTSOUNDSTREAM stream, FLOAT distance, DWORD apply)
{
	(void)apply;
	STREAM_SETTER(record->maximum_distance = distance)
}

HRESULT WINAPI IDirectSoundStream_SetI3DL2Source(LPDIRECTSOUNDSTREAM stream, LPCDSI3DL2BUFFER source, DWORD apply)
{
	LONG direct, direct_hf, room, room_hf;

	(void)apply;
	/* the direct path: at low frequencies obstruction and occlusion take
	their LF ratio of their high frequency levels, which (with the source's
	own) muffle it above the HF reference */
	direct = source->lDirect +
		(LONG)(source->Obstruction.lHFLevel * source->Obstruction.flLFRatio) +
		(LONG)(source->Occlusion.lHFLevel * source->Occlusion.flLFRatio);
	if (direct > 0)
		direct = 0;
	direct_hf = source->lDirect + source->lDirectHF + source->Obstruction.lHFLevel + source->Occlusion.lHFLevel;
	/* the room send: occlusion lowers and muffles it as it does the direct
	path; obstruction does not lower it, but its muffling (its high
	frequency level over its LF ratio's part) reaches it too. The Xbox
	muffles a voice once, before its mix bins, the reverb's among them: an
	Xbox recording of a voice obstructed by -1200 (LF ratio 0) in a hall is
	the recording of it occluded by -1200, sample for sample (the
	difference 38 dB down, the noise's), the reverb's tail as muffled as
	the direct sound */
	room = source->lRoom + (LONG)(source->Occlusion.lHFLevel * source->Occlusion.flLFRatio);
	/* the source's own Room HF does nothing: recorded on an Xbox (the test
	bed's ninth run), the cave's reverb of a voice at a Room HF of -1204
	was as loud at 10 kHz as at 250 Hz, and one at a Room and Room HF of
	-1204 (the game's for most of its 3D sounds) or -2000 was 12 or 20 dB
	down at every frequency, to 0.1 dB; the listener's Room HF (each
	environment's) and occlusion's muffling reach the send as before. Taken
	as the I3DL2 level it is, it muffled the reverberation of nearly every
	3D sound by 12 dB more at the HF reference */
	room_hf = source->lRoom + source->Occlusion.lHFLevel +
		(source->Obstruction.lHFLevel - (LONG)(source->Obstruction.lHFLevel * source->Obstruction.flLFRatio));
	{
		STREAM_SETTER(
			record->direct = direct;
			record->direct_hf = direct_hf;
			record->room = room;
			record->room_hf = room_hf;
			record->room_rolloff_factor = source->flRoomRolloffFactor)
	}
}

HRESULT WINAPI IDirectSoundStream_Pause(LPDIRECTSOUNDSTREAM stream, DWORD pause)
{
	STREAM_SETTER(record->paused = pause == DSSTREAMPAUSE_PAUSE)
}

HRESULT WINAPI IDirectSoundStream_SetVelocity(LPDIRECTSOUNDSTREAM stream, FLOAT x, FLOAT y, FLOAT z, DWORD apply)
{
	(void)apply;
	STREAM_SETTER(record->velocity[0] = x; record->velocity[1] = y; record->velocity[2] = z)
}

HRESULT WINAPI IDirectSoundStream_SetConeAngles(LPDIRECTSOUNDSTREAM stream, DWORD inside, DWORD outside, DWORD apply) { (void)stream; (void)inside; (void)outside; (void)apply; return DS_OK; }
HRESULT WINAPI IDirectSoundStream_SetConeOrientation(LPDIRECTSOUNDSTREAM stream, FLOAT x, FLOAT y, FLOAT z, DWORD apply) { (void)stream; (void)x; (void)y; (void)z; (void)apply; return DS_OK; }
HRESULT WINAPI IDirectSoundStream_SetConeOutsideVolume(LPDIRECTSOUNDSTREAM stream, LONG volume, DWORD apply) { (void)stream; (void)volume; (void)apply; return DS_OK; }

/* ---------- buffers */

/* (with the queue) what the call changed of the buffer goes to the mixer
with the call */
static void queued_buffer_send(struct queued_buffer *queued)
{
	queued_buffer_emit(queued);
	mixer_queue_publish();
}

HRESULT WINAPI DirectSoundCreateBuffer(LPCDSBUFFERDESC description, LPDIRECTSOUNDBUFFER *result)
{
	struct sdl_buffer *buffer;
	struct queued_buffer *queued = NULL;
	const WAVEFORMATEX *format;

	if (!result)
		return DSERR_INVALIDCALL;
	*result = NULL;
	if (!description || !description->lpwfxFormat)
		return DSERR_INVALIDCALL;
	format = description->lpwfxFormat;
	if ((format->nChannels != 1 && format->nChannels != 2) || !format->nSamplesPerSec ||
		(format->wFormatTag != WAVE_FORMAT_XBOX_ADPCM &&
			(format->wFormatTag != WAVE_FORMAT_PCM || format->wBitsPerSample != 16)))
		return DSERR_UNSUPPORTED;
	/* (before the buffer exists: the sound's start chooses the queue or the
	lock) */
	audio_start();
	if (mixer_queued)
	{
		queued = calloc(1, sizeof(*queued));
		buffer = queued ? &queued->voice : NULL;
	}
	else
	{
		buffer = calloc(1, sizeof(*buffer));
	}
	if (!buffer)
		return E_OUTOFMEMORY;
	buffer->reference_count = 1;
	buffer->channels = format->nChannels;
	buffer->rate = format->nSamplesPerSec;
	buffer->adpcm = format->wFormatTag == WAVE_FORMAT_XBOX_ADPCM;
	buffer->block_bytes = buffer->channels * (buffer->adpcm ? XBOX_ADPCM_BLOCK_BYTES : 2);
	buffer->block_frames = buffer->adpcm ? XBOX_ADPCM_BLOCK_SAMPLES : 1;
	buffer->volume = (float)config_real("audio.effects_volume");
	if (queued)
	{
		buffer->made = ++queue_made;
		queued->add_pending = TRUE;
		queued->next = queued_buffers;
		queued_buffers = queued;
		queued_buffer_send(queued);
	}
	else
	{
		mixer_lock_take();
		buffer->next = buffers;
		buffers = buffer;
		pthread_mutex_unlock(&mixer_lock);
	}
	*result = (LPDIRECTSOUNDBUFFER)buffer;
	return DS_OK;
}

HRESULT WINAPI IDirectSound_CreateSoundBuffer(LPDIRECTSOUND sound, LPCDSBUFFERDESC description,
	LPDIRECTSOUNDBUFFER *result, LPUNKNOWN outer)
{
	(void)sound;
	(void)outer;
	return DirectSoundCreateBuffer(description, result);
}

ULONG WINAPI IDirectSoundBuffer_Release(LPDIRECTSOUNDBUFFER buffer)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer, **link;
	ULONG count;

	if (!record)
		return 0;
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		count = --record->reference_count;
		if (!count)
		{
			/* (samples the mixer was never sent are the game's to free;
			the mixer hands back the buffer and the samples it has, and
			the game frees them then: mixer_queue_sweep) */
			if (queued->wanted.flags & BUFFER_CHANGE_DATA)
				free(queued->wanted.samples);
			queued->wanted.samples = NULL;
			queued->wanted.flags = 0;
			queued->remove_pending = TRUE;
			mixer_queue_sweep();
		}
		return count;
	}
	mixer_lock_take();
	count = --record->reference_count;
	if (!count)
	{
		for (link = &buffers; *link && *link != record; link = &(*link)->next)
			;
		if (*link)
			*link = record->next;
		free(record->samples);
		free(record);
	}
	pthread_mutex_unlock(&mixer_lock);
	return count;
}

HRESULT WINAPI IDirectSoundBuffer_SetBufferData(LPDIRECTSOUNDBUFFER buffer, LPVOID data, DWORD size)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer;
	short *samples = NULL;
	unsigned long frames = 0;

	if (!record || (!data && size) || size % record->block_bytes ||
		size / record->block_bytes > (size_t)-1 / (record->block_frames * record->channels * sizeof(short)))
		return DSERR_INVALIDCALL;
	if (size)
	{
		samples = record->adpcm ? decode_adpcm(data, size, record->channels, &frames) :
			decode_pcm(data, size, record->channels, &frames);
		if (!samples)
			return E_OUTOFMEMORY;
	}
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		/* (samples held back and never sent give way to these. New data
		stops the buffer at its start, its loop the whole of it: a loop, a
		position, a stop or a start held back is over) */
		if (queued->wanted.flags & BUFFER_CHANGE_DATA)
			free(queued->wanted.samples);
		queued->wanted.flags &= BUFFER_CHANGE_LOOPING | BUFFER_CHANGE_RATE | BUFFER_CHANGE_VOLUME;
		queued->wanted.flags |= BUFFER_CHANGE_DATA;
		queued->wanted.samples = samples;
		queued->wanted.frames = frames;
		queued->frames = queued->loop_end = frames;
		queued->loop_start = 0;
		queued_buffer_send(queued);
		return DS_OK;
	}
	mixer_lock_take();
	free(record->samples);
	record->samples = samples;
	record->frames = record->loop_end = frames;
	record->loop_start = 0;
	record->position = 0;
	record->playing = FALSE;
	record->current_volume = 0;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}

HRESULT WINAPI IDirectSoundBuffer_Play(LPDIRECTSOUNDBUFFER buffer, DWORD reserved1, DWORD reserved2, DWORD flags)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer;

	(void)reserved1;
	(void)reserved2;
	if (!record)
		return DSERR_INVALIDCALL;
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		queued->looping = (flags & DSBPLAY_LOOPING) != 0;
		queued->wanted.looping = queued->looping;
		queued->wanted.flags |= BUFFER_CHANGE_LOOPING | BUFFER_CHANGE_PLAY;
		queued_buffer_send(queued);
		return DS_OK;
	}
	mixer_lock_take();
	record->looping = (flags & DSBPLAY_LOOPING) != 0;
	if (record->looping && record->position >= record->loop_end)
		record->position = record->loop_start;
	record->playing = record->frames != 0;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}

HRESULT WINAPI IDirectSoundBuffer_Stop(LPDIRECTSOUNDBUFFER buffer)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer;

	if (!record)
		return DSERR_INVALIDCALL;
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		/* (a start held back is over) */
		queued->wanted.flags &= ~(unsigned long)BUFFER_CHANGE_PLAY;
		queued->wanted.flags |= BUFFER_CHANGE_STOP;
		queued_buffer_send(queued);
		return DS_OK;
	}
	mixer_lock_take();
	record->playing = FALSE;
	record->current_volume = 0;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}

HRESULT WINAPI IDirectSoundBuffer_SetCurrentPosition(LPDIRECTSOUNDBUFFER buffer, DWORD play_cursor)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer;
	unsigned long frame;

	if (!record || play_cursor % record->block_bytes)
		return DSERR_INVALIDCALL;
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		if (play_cursor / record->block_bytes > queued->frames / record->block_frames)
			return DSERR_INVALIDCALL;
		frame = play_cursor / record->block_bytes * record->block_frames;
		if (frame >= queued->frames && (frame || queued->frames))
			return DSERR_INVALIDCALL;
		queued->wanted.position = queued->looping && frame >= queued->loop_end ? queued->loop_start : frame;
		queued->wanted.flags |= BUFFER_CHANGE_POSITION;
		queued_buffer_send(queued);
		return DS_OK;
	}
	mixer_lock_take();
	if (play_cursor / record->block_bytes > record->frames / record->block_frames)
	{
		pthread_mutex_unlock(&mixer_lock);
		return DSERR_INVALIDCALL;
	}
	frame = play_cursor / record->block_bytes * record->block_frames;
	if (frame >= record->frames && (frame || record->frames))
	{
		pthread_mutex_unlock(&mixer_lock);
		return DSERR_INVALIDCALL;
	}
	record->position = record->looping && frame >= record->loop_end ? record->loop_start : frame;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}

HRESULT WINAPI IDirectSoundBuffer_SetLoopRegion(LPDIRECTSOUNDBUFFER buffer, DWORD loop_start, DWORD loop_length)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer;
	unsigned long start, length;

	if (!record || loop_start % record->block_bytes || loop_length % record->block_bytes || !loop_length)
		return DSERR_INVALIDCALL;
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		if (loop_start / record->block_bytes > queued->frames / record->block_frames ||
			loop_length / record->block_bytes > queued->frames / record->block_frames)
			return DSERR_INVALIDCALL;
		start = loop_start / record->block_bytes * record->block_frames;
		length = loop_length / record->block_bytes * record->block_frames;
		if (start >= queued->frames || length > queued->frames - start)
			return DSERR_INVALIDCALL;
		queued->loop_start = queued->wanted.loop_start = start;
		queued->loop_end = queued->wanted.loop_end = start + length;
		queued->wanted.flags |= BUFFER_CHANGE_LOOP;
		queued_buffer_send(queued);
		return DS_OK;
	}
	mixer_lock_take();
	if (loop_start / record->block_bytes > record->frames / record->block_frames ||
		loop_length / record->block_bytes > record->frames / record->block_frames)
	{
		pthread_mutex_unlock(&mixer_lock);
		return DSERR_INVALIDCALL;
	}
	start = loop_start / record->block_bytes * record->block_frames;
	length = loop_length / record->block_bytes * record->block_frames;
	if (start >= record->frames || length > record->frames - start)
	{
		pthread_mutex_unlock(&mixer_lock);
		return DSERR_INVALIDCALL;
	}
	record->loop_start = start;
	record->loop_end = start + length;
	if (record->looping && record->position >= record->loop_end)
		record->position = start;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}

HRESULT WINAPI IDirectSoundBuffer_SetPitch(LPDIRECTSOUNDBUFFER buffer, LONG pitch)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer;
	double rate;

	if (!record)
		return DSERR_INVALIDCALL;
	/* Xbox pitch is absolute: zero means 48 kHz, with 4096 units per octave
	(xboxdevwiki.net/APU, Pitch calculation). It is not a multiplier of the
	buffer's original sample rate. Bound the exponent before applying the
	same frequency limits as the game's stream voices. */
	if (pitch < -32768) pitch = -32768;
	if (pitch > 32767) pitch = 32767;
	rate = 48000.0 * pow(2.0, (double)pitch / 4096.0);
	if (rate < DSBFREQUENCY_MIN) rate = DSBFREQUENCY_MIN;
	if (rate > DSBFREQUENCY_MAX) rate = DSBFREQUENCY_MAX;
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		queued->wanted.rate = rate;
		queued->wanted.flags |= BUFFER_CHANGE_RATE;
		queued_buffer_send(queued);
		return DS_OK;
	}
	mixer_lock_take();
	record->rate = rate;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}

HRESULT WINAPI IDirectSoundBuffer_SetVolume(LPDIRECTSOUNDBUFFER buffer, LONG volume)
{
	struct sdl_buffer *record = (struct sdl_buffer *)buffer;
	float gain;

	if (!record)
		return DSERR_INVALIDCALL;
	if (volume > 0) volume = 0;
	gain = gain_from_millibels(volume) * (float)config_real("audio.effects_volume");
	if (mixer_queued)
	{
		struct queued_buffer *queued = (struct queued_buffer *)buffer;

		queued->wanted.volume = gain;
		queued->wanted.flags |= BUFFER_CHANGE_VOLUME;
		queued_buffer_send(queued);
		return DS_OK;
	}
	mixer_lock_take();
	record->volume = gain;
	pthread_mutex_unlock(&mixer_lock);
	return DS_OK;
}
