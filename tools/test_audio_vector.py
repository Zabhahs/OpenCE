"""The mixer's vector form (dsound_sdl.c's MIXER_VECTORS, which the 32-bit ARM guest runs) against the scalar
form every other port runs: the same bits.

The mixer is taken from the sources (dsound_sdl.c from its constants to the end of the mixing, with its
dsound_xbox_*.inl and .h), not copied, and compiled twice into one program: as it is, and with
HALO_AUDIO_VECTOR_TEST, which turns the guest's vectors on wherever the compiler has vectors. Both run the same
cases on the same pseudo-random numbers, and every result must be the same bytes (memcmp):
  - hrtf_process: every length of mix from 0 to 9 frames and others up to 1024 that are not multiples of 4, ramps
    that end before, in, at the end of and after the mix, the crossfade with the pan still, moving and ending, whole
    and fractional delays, stereo and 5.1, on ordinary samples, on ones with zeros, -0 and denormals among them, on
    ones around the 1e-20 that flush_denormal cuts off at, and on silence;
  - mix_voice: mono, stereo, 2D, 3D and positioned voices at several rates and pitches, through each resampler,
    over mixes of many lengths, with and without a reverb send and a muffled direct path, moving and still,
    running out of frames mid-mix, the HRTF switched on and off;
  - mix: a dozen voices at once through the reverb and the limiter;
  - resampler_dot, resampler_dot2 and direct_dot at each of the 256 phases (the same code in both forms).
Then the vector form with a deliberate fault must be told from the scalar one (the negative controls): a test
that cannot fail proves nothing, and one whose vectors were never compiled in would pass.

Needs only clang (or --cc) and the C library; no game assets.

    python3 tools/test_audio_vector.py [--cc clang] [--m32]
(--m32: for the guest's 32-bit long and pointers, where a 32-bit C runtime is installed)

A PC's vectors keep denormals, as its scalar arithmetic does. NEON in 32-bit ARM code takes them for 0, so on the
guest itself the two forms can differ where a denormal (under 1.2e-38) comes up; this test cannot see that.
"""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = ROOT / "port" / "linux" / "src"


def mixer_source():
    """dsound_sdl.c with its private includes, from its constants to the end of the mixing (before the output)."""
    text = (SOURCES / "dsound_sdl.c").read_text(encoding="latin-1")
    for name in ("dsound_xbox_types.h", "dsound_xbox_hrtf.inl", "dsound_xbox_reverb.inl", "dsound_xbox_lfe.inl"):
        include = '#include "' + name + '"'
        if text.count(include) != 1:
            raise LookupError("dsound_sdl.c no longer includes " + name + " once")
        text = text.replace(include, (SOURCES / name).read_text(encoding="latin-1"))
    return text[text.index("#define OUTPUT_RATE"):text.index("/* ---------- output")]


def mutated(text, before, after):
    """The code with one deliberate fault; LookupError once the code no longer has the line."""
    if text.count(before) != 1:
        raise LookupError("negative control no longer applies (found %d times): %r" % (text.count(before), before))
    return text.replace(before, after, 1)


# a fault in the vector form that the comparison must see
NEGATIVE_CONTROLS = {
    # an ear's bands summed from the top band down: the same sum but for the order of its additions
    "hrtf-sum-reordered": ("sum += weight[ear][band] * low[band];",
                           "sum += weight[ear][HRTF_BANDS - 2 - band] * low[HRTF_BANDS - 2 - band];"),
    # a low pass's second state not flushed under 1e-20
    "hrtf-state-not-flushed": (
        "lowpasses->state[half][1] = mixer_vector_flush_denormal(passed - lowpasses->a2[half] * y);",
        "lowpasses->state[half][1] = passed - lowpasses->a2[half] * y;"),
    # a mono voice's right speaker at its left gain, in the frames after its ramp
    "voice-right-at-left-gain": ("output[frame * 2 + 1] += voice_left * right;",
                                 "output[frame * 2 + 1] += voice_left * left;"),
}

RECORD_H = r'''
#ifndef RECORD_H
#define RECORD_H

#include <stddef.h>

struct recording;

/* keeps a result of a case: the function it came from, which case, what it is, and its bytes */
void record(struct recording *recording, const char *function, unsigned long test_case, const char *what,
	const void *data, size_t bytes);

/* the cases, run on each form of the mixer */
void audio_cases_scalar(struct recording *recording);
void audio_cases_vector(struct recording *recording);

#endif
'''

# what the mixer takes from the platform's and the SDK's headers
WORLD = r'''
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "record.h"

typedef int BOOL;
#define TRUE 1
#define FALSE 0
typedef unsigned long DWORD;
typedef unsigned long ULONG;
typedef long LONG;
typedef void *LPVOID;
typedef void (*LPFNXMEDIAOBJECTCALLBACK)(void *, void *, DWORD);
typedef struct { void *lpVtbl; } IDirectSoundStream;
typedef struct
{
	void *pvBuffer;
	DWORD dwMaxSize;
	DWORD *pdwCompletedSize, *pdwStatus;
	void *pContext, *hCompletionEvent;
} XMEDIAPACKET;
typedef struct
{
	LONG lRoom, lRoomHF;
	float flRoomRolloffFactor, flDecayTime, flDecayHFRatio;
	LONG lReflections;
	float flReflectionsDelay;
	LONG lReverb;
	float flReverbDelay, flDiffusion, flDensity, flHFReference;
} DSI3DL2LISTENER;
#define DSBVOLUME_MIN (-10000)
#define DS3DMODE_NORMAL 0
#define DS3DMODE_HEADRELATIVE 1
#define DS3DMODE_DISABLE 2

/* the settings (port_config.c): none read */
static const char *config_string(const char *name)
{
	(void)name;
	return NULL;
}

/* the players' voices (voice_audio.c): none */
static void voice_audio_mix(float *output, unsigned long frames)
{
	(void)output;
	(void)frames;
}

'''

# the cases, compiled after each form of the mixer (its functions and state are static)
CASES = r'''

/* ---------- the cases */

#define PASTE(a, b) a##b
#define EXPAND(a, b) PASTE(a, b)
#define RECORD(function, what, data, bytes) record(recording, function, test_case, what, data, bytes)

/* (one call of these a statement: the order two calls in one expression are made in is the compiler's choice, and
both forms must draw the same numbers) */
static unsigned int random_state;

static unsigned int random_bits(void)
{
	random_state ^= random_state << 13;
	random_state ^= random_state >> 17;
	random_state ^= random_state << 5;
	return random_state;
}

static unsigned long random_below(unsigned long count)
{
	return (unsigned long)(random_bits() % count);
}

/* -1 to 1 */
static float random_unit(void)
{
	return (float)(random_bits() >> 8) * (2.0f / 16777216.0f) - 1.0f;
}

/* 0 to 1 */
static float random_share(void)
{
	return 0.5f * (random_unit() + 1.0f);
}

enum
{
	FLOATS_ORDINARY, /* -1 to 1 */
	FLOATS_AWKWARD,  /* with zeros, -0, denormals and values under flush_denormal's 1e-20 among them */
	FLOATS_TINY,     /* around 1e-20 */
	FLOATS_ZERO,
	NUMBER_OF_FLOAT_KINDS
};

static float random_float(int kind)
{
	unsigned long pick = random_below(16);
	float value = random_unit();

	if (kind == FLOATS_ZERO)
		return 0.0f;
	if (kind == FLOATS_TINY)
		return value * 4.0e-20f;
	if (kind == FLOATS_AWKWARD)
	{
		if (pick == 0)
			return 0.0f;
		if (pick == 1)
			return -0.0f;
		/* (denormals, made at run time) */
		if (pick == 2)
			return value * 1.0e-20f * 1.0e-19f;
		if (pick == 3)
			return value * 1.0e-20f * 1.0e-25f;
		if (pick == 4)
			return value * 3.0e-20f;
	}
	return value;
}

static const DSI3DL2LISTENER cave =
{
	-1000, -600, 0.0f, 1.49f, 0.83f, -2602, 0.007f, 200, 0.011f, 100.0f, 100.0f, 5000.0f
};

/* ---------- resampler_dot, resampler_dot2, direct_dot: every phase */

static void cases_dots(struct recording *recording)
{
	static float sums[4][RESAMPLER_TABLE_STEPS * NUMBER_OF_FLOAT_KINDS];
	float frames[2][RESAMPLER_TAPS];
	unsigned long test_case = 0, row, tap, count = 0;
	int kind;

	for (row = 0; row < RESAMPLER_TABLE_STEPS; row++)
	{
		for (kind = 0; kind < NUMBER_OF_FLOAT_KINDS; kind++)
		{
			float blend = 0.0f;

			if (kind)
				blend = random_share();
			for (tap = 0; tap < RESAMPLER_TAPS; tap++)
			{
				frames[0][tap] = random_float(kind);
				frames[1][tap] = random_float(kind);
			}
			sums[0][count] = resampler_dot(frames[0], resampler_phases[row], resampler_deltas[row], blend);
			resampler_dot2(frames[0], frames[1], resampler_phases[row], resampler_deltas[row], blend,
				&sums[1][count], &sums[2][count]);
			sums[3][count] = direct_dot(frames[0], direct_phases[row], direct_deltas[row], blend);
			count++;
		}
	}
	RECORD("resampler_dot", "sum of each phase", sums[0], sizeof(sums[0]));
	RECORD("resampler_dot2", "left sum of each phase", sums[1], sizeof(sums[1]));
	RECORD("resampler_dot2", "right sum of each phase", sums[2], sizeof(sums[2]));
	RECORD("direct_dot", "sum of each phase", sums[3], sizeof(sums[3]));
}

/* ---------- hrtf_process */

/* an HRTF's parameters: each ear's delay a whole number of frames (as hrtf_place gives) or not (as in a ramp), up
to 60 (hrtf_read reads within the HRTF_FRAMES the line keeps) */
static void random_hrtf_parameters(struct hrtf_parameters *parameters, int kind, BOOL whole_delays)
{
	int ear, band;

	for (ear = 0; ear < 2; ear++)
	{
		if (whole_delays)
			parameters->delay[ear] = (float)random_below(61);
		else
			parameters->delay[ear] = 60.0f * random_share();
		for (band = 0; band < HRTF_BANDS; band++)
		{
			parameters->weights[ear][band] = 1.5f * random_float(kind);
			parameters->decibels[ear][band] = 20.0f * random_unit();
		}
	}
	parameters->gain = 0.0f;
	if (random_below(8))
		parameters->gain = random_share();
	parameters->pair[0] = random_share();
	parameters->pair[1] = random_share();
}

static void cases_hrtf_process(struct recording *recording)
{
	static const unsigned long lengths[] =
	{
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 63, 64, 65, 66, 67, 127, 128, 129, 255, 480, 511, 512, 1021, 1022,
		1023, 1024
	};
	/* the crossfade with the pan: where it is, a frame's step, and where it ends */
	static const float mixes[7][3] =
	{
		{ 1.0f, 0.0f, 1.0f },
		{ 1.0f, 1.0f / HRTF_FADE_FRAMES, 1.0f },
		{ 0.5f, 1.0f / HRTF_FADE_FRAMES, 1.0f },
		{ 1.0f - 9.5f / HRTF_FADE_FRAMES, 1.0f / HRTF_FADE_FRAMES, 1.0f },
		{ 0.7f, -1.0f / HRTF_FADE_FRAMES, 0.0f },
		{ 9.5f / HRTF_FADE_FRAMES, -1.0f / HRTF_FADE_FRAMES, 0.0f },
		{ 0.0f, 0.0f, 0.0f },
	};
	static float direct[MIX_CHUNK_FRAMES], output[MIX_CHUNK_FRAMES * MAXIMUM_OUTPUT_CHANNELS];
	const unsigned long number_of_lengths = sizeof(lengths) / sizeof(lengths[0]);
	struct sdl_stream *stream = calloc(1, sizeof(*stream));
	struct hrtf_parameters target;
	unsigned long test_case, index;
	int ear, band;

	for (test_case = 0; test_case < NUMBER_OF_FLOAT_KINDS * 29 * 24; test_case++)
	{
		int kind = (int)(test_case % NUMBER_OF_FLOAT_KINDS);
		int state_kind = kind == FLOATS_AWKWARD ? FLOATS_AWKWARD : FLOATS_ORDINARY;
		unsigned long frames = lengths[(test_case / NUMBER_OF_FLOAT_KINDS) % number_of_lengths];
		unsigned long ramp_frames = 0, choice;
		const float *mix;

		/* the voice's HRTF as a mix before left it, or (every third case) another */
		if (test_case % 3 == 0)
		{
			random_hrtf_parameters(&stream->hrtf_current, state_kind, (BOOL)(test_case % 2));
			for (ear = 0; ear < 2; ear++)
			{
				for (index = 0; index < HRTF_FRAMES; index++)
					stream->hrtf_frames[ear][index] = random_float(kind == FLOATS_ZERO ? FLOATS_ORDINARY : kind);
			}
			for (band = 0; band < HRTF_BANDS - 1; band++)
			{
				stream->hrtf_bands[band][0] = 0.5f * random_float(kind == FLOATS_ZERO ? FLOATS_TINY : kind);
				stream->hrtf_bands[band][1] = 0.5f * random_float(kind == FLOATS_ZERO ? FLOATS_TINY : kind);
			}
		}
		/* where it is going: nowhere, or somewhere else */
		target = stream->hrtf_current;
		if (random_below(4))
		{
			choice = random_below(2);
			random_hrtf_parameters(&target, state_kind, (BOOL)choice);
		}
		/* the frames of the ramp left: none, a few, the mix's but one, the mix's, more */
		choice = random_below(12);
		switch (choice)
		{
		case 0: case 1: case 2: ramp_frames = 0; break;
		case 3: ramp_frames = 1; break;
		case 4: ramp_frames = 2; break;
		case 5: ramp_frames = 3; break;
		case 6: ramp_frames = 5; break;
		case 7: ramp_frames = PARAMETER_RAMP_FRAMES; break;
		case 8: ramp_frames = frames ? frames - 1 : 0; break;
		case 9: ramp_frames = frames; break;
		case 10: ramp_frames = frames / 2; break;
		default: ramp_frames = frames + 1 + random_below(2000); break;
		}
		mix = mixes[random_below(7)];
		output_channels = random_below(8) ? 2 : 6;
		for (index = 0; index < frames; index++)
			direct[index] = random_float(kind);
		for (index = 0; index < frames * output_channels; index++)
			output[index] = random_float(FLOATS_AWKWARD);

		hrtf_process(stream, direct, output, frames, ramp_frames, &target, mix[0], mix[1], mix[2]);

		RECORD("hrtf_process", "output", output, frames * output_channels * sizeof(float));
		RECORD("hrtf_process", "hrtf_frames (each ear's line)", stream->hrtf_frames, sizeof(stream->hrtf_frames));
		RECORD("hrtf_process", "hrtf_bands (the low passes' states)", stream->hrtf_bands, sizeof(stream->hrtf_bands));
		RECORD("hrtf_process", "hrtf_current", &stream->hrtf_current, sizeof(stream->hrtf_current));
	}
	output_channels = 2;
	free(stream);
}

/* ---------- mix_voice */

static void random_listener(void)
{
	float angle = 3.14159265f * random_unit();

	listener.position[0] = 4.0f * random_unit();
	listener.position[1] = 1.0f * random_unit();
	listener.position[2] = 4.0f * random_unit();
	listener.front[0] = sinf(angle);
	listener.front[1] = 0.0f;
	listener.front[2] = cosf(angle);
	listener.top[0] = 0.0f;
	listener.top[1] = 1.0f;
	listener.top[2] = 0.0f;
}

/* a voice as the game might set one, with a packet or a few of noise (now and then of silence, or very short) */
static struct sdl_stream *random_voice(void)
{
	static const unsigned long rates[4] = { 22050, 44100, 11025, 48000 };
	static const LONG levels[6] = { 0, 0, -300, -1200, -4000, DSBVOLUME_MIN };
	struct sdl_stream *stream = calloc(1, sizeof(*stream));
	unsigned long packets, packet, sample, choice;
	int axis, speaker;

	stream->cut_played = CUT_FADE_FRAMES;
	stream->reference_count = 1;
	stream->channels = random_below(4) ? 1 : 2;
	stream->sample_rate = rates[random_below(4)];
	/* (played at its own rate, or from half of it to two and a half times it) */
	if (!random_below(3))
		stream->frequency = stream->sample_rate / 2 + random_below(2 * stream->sample_rate);
	stream->volume = 0.0f;
	if (random_below(6))
		stream->volume = random_share();
	stream->mix_left = random_share();
	stream->mix_right = random_share();
	for (speaker = 0; speaker < MAXIMUM_OUTPUT_CHANNELS; speaker++)
	{
		stream->surround_bins[0][speaker] = random_share();
		stream->surround_bins[1][speaker] = random_share();
	}
	stream->has_3d = random_below(4) != 0;
	choice = random_below(6);
	stream->mode = choice == 0 ? DS3DMODE_HEADRELATIVE : choice == 1 ? DS3DMODE_DISABLE : DS3DMODE_NORMAL;
	for (axis = 0; axis < 3; axis++)
	{
		stream->position[axis] = 8.0f * random_unit();
		stream->velocity[axis] = 30.0f * random_unit();
	}
	stream->minimum_distance = 0.5f + random_share();
	stream->maximum_distance = stream->minimum_distance + 20.0f;
	stream->direct = levels[random_below(6)];
	stream->direct_hf = stream->direct;
	if (random_below(2))
		stream->direct_hf = stream->direct - 1500;
	stream->room = levels[random_below(6)];
	stream->room_hf = stream->room;
	if (random_below(2))
		stream->room_hf = stream->room - 800;
	if (stream->channels == 2 && random_below(2))
	{
		stream->stereo_positioned = TRUE;
		stream->stereo_pan = random_unit();
		stream->stereo_distance = 10.0f * random_share();
		stream->stereo_distance_fade = random_share();
		stream->stereo_approach = 10.0f * random_unit();
	}
	packets = 1 + random_below(3);
	for (packet = 0; packet < packets; packet++)
	{
		unsigned long frames = 1 + random_below(120);
		BOOL silent = !random_below(6);
		short *samples;

		if (random_below(4))
			frames = 200 + random_below(6000);
		samples = malloc(frames * stream->channels * sizeof(short));
		for (sample = 0; sample < frames * stream->channels; sample++)
		{
			unsigned int bits = random_bits();

			samples[sample] = silent ? 0 : (short)((int)(bits >> 16) - 32768);
		}
		stream->packets[packet].samples = samples;
		stream->packets[packet].frames = frames;
	}
	stream->packet_count = packets;
	resampler_reset(stream);
	return stream;
}

static void voice_delete(struct sdl_stream *stream)
{
	unsigned long packet;

	for (packet = 0; packet < MAXIMUM_STREAM_PACKETS; packet++)
		free(stream->packets[packet].samples);
	free(stream);
}

/* everything a mix leaves in a voice for the next */
static void record_voice(struct recording *recording, unsigned long test_case, const struct sdl_stream *stream)
{
	unsigned long place[6 + MAXIMUM_STREAM_PACKETS], packet;
	double steps[3];
	float gains[15];

	place[0] = stream->history_count;
	place[1] = stream->center;
	place[2] = stream->silence;
	place[3] = stream->cursor;
	place[4] = stream->ramp_frames;
	place[5] = (unsigned long)stream->gains_valid * 2 + (unsigned long)stream->hrtf_on;
	for (packet = 0; packet < MAXIMUM_STREAM_PACKETS; packet++)
		place[6 + packet] = (unsigned long)stream->packets[packet].finished;
	steps[0] = stream->phase;
	steps[1] = stream->current_step;
	steps[2] = stream->target_step;
	gains[0] = stream->current_left;
	gains[1] = stream->current_right;
	gains[2] = stream->current_room;
	gains[3] = stream->current_direct_lowpass;
	gains[4] = stream->current_room_lowpass;
	gains[5] = stream->direct_lowpass[0];
	gains[6] = stream->direct_lowpass[1];
	gains[7] = stream->room_lowpass;
	gains[8] = stream->hrtf_mix;
	gains[9] = stream->current_doppler;
	gains[10] = stream->target_left;
	gains[11] = stream->target_right;
	gains[12] = stream->target_room;
	gains[13] = stream->target_direct_lowpass;
	gains[14] = stream->target_room_lowpass;
	RECORD("mix_voice", "history (the resampler's frames)", stream->history, sizeof(stream->history));
	RECORD("mix_voice", "history_count, center, silence, cursor, ramp_frames, flags, packets finished", place,
		sizeof(place));
	RECORD("mix_voice", "phase, current_step, target_step (doubles)", steps, sizeof(steps));
	RECORD("mix_voice", "gains and low passes (current, states, hrtf_mix, doppler, targets)", gains, sizeof(gains));
	RECORD("mix_voice", "current_surround", stream->current_surround, sizeof(stream->current_surround));
	RECORD("mix_voice", "target_surround", stream->target_surround, sizeof(stream->target_surround));
	RECORD("mix_voice", "hrtf_current", &stream->hrtf_current, sizeof(stream->hrtf_current));
	RECORD("mix_voice", "hrtf_target", &stream->hrtf_target, sizeof(stream->hrtf_target));
	RECORD("mix_voice", "hrtf_frames", stream->hrtf_frames, sizeof(stream->hrtf_frames));
	RECORD("mix_voice", "hrtf_bands", stream->hrtf_bands, sizeof(stream->hrtf_bands));
}

#define VOICE_FRAMES 2048

static const unsigned long voice_lengths[17] =
{
	1, 2, 3, 4, 5, 7, 17, 63, 64, 65, 100, 240, 480, 511, 512, 1024, 1500
};

static void cases_mix_voice(struct recording *recording)
{
	static float output[VOICE_FRAMES * MAXIMUM_OUTPUT_CHANNELS], send[VOICE_FRAMES];
	unsigned long voice, mixes, mix_index, index, choice;

	for (voice = 0; voice < 400; voice++)
	{
		struct sdl_stream *stream;

		choice = random_below(10);
		resampler_mode = choice < 8 ? RESAMPLER_XBOX : choice == 8 ? RESAMPLER_SINC : RESAMPLER_LINEAR;
		output_channels = random_below(8) ? 2 : 6;
		hrtf_enabled = random_below(5) != 0;
		reverb_enabled = random_below(5) != 0;
		master_volume = random_below(4) ? 1.0f : 0.5f;
		environment = cave;
		if (!random_below(4))
			environment.lRoom = DSBVOLUME_MIN;
		random_listener();
		stream = random_voice();
		mixes = 2 + random_below(7);
		for (mix_index = 0; mix_index < mixes; mix_index++)
		{
			unsigned long test_case = voice * 100 + mix_index;
			unsigned long frames = voice_lengths[random_below(17)];
			BOOL silence = random_below(4) != 0;

			/* between mixes: nothing (no ramp), or the voice or the listener moves, the HRTF is switched, the
			volume changes */
			choice = random_below(8);
			if (choice == 1)
				stream->position[0] += random_unit();
			if (choice == 2)
				random_listener();
			if (choice == 3)
				hrtf_enabled = !hrtf_enabled;
			if (choice == 4)
				stream->volume = random_share();
			if (choice == 5)
				stream->position[2] += 3.0f * random_unit();
			/* (the mix so far: silence, as a mix's first voice finds, or something) */
			for (index = 0; index < frames * output_channels; index++)
				output[index] = silence ? 0.0f : random_float(FLOATS_AWKWARD);
			for (index = 0; index < frames; index++)
				send[index] = silence ? 0.0f : random_float(FLOATS_AWKWARD);

			mix_voice(stream, output, send, frames);

			RECORD("mix_voice", "output", output, frames * output_channels * sizeof(float));
			RECORD("mix_voice", "send (to the reverb)", send, frames * sizeof(float));
			record_voice(recording, test_case, stream);
		}
		voice_delete(stream);
	}
	output_channels = 2;
	resampler_mode = RESAMPLER_XBOX;
	hrtf_enabled = TRUE;
	reverb_enabled = TRUE;
	master_volume = 1.0f;
	environment = cave;
}

/* ---------- mix: voices together, the reverb, the limiter */

#define MIX_VOICES 12

static void cases_mix(struct recording *recording)
{
	static const unsigned long lengths[8] = { 1, 7, 240, 333, 480, 512, 1023, 1024 };
	static float output[MIX_CHUNK_FRAMES * MAXIMUM_OUTPUT_CHANNELS];
	struct sdl_stream *voices[MIX_VOICES];
	unsigned long channels, block, index;

	for (channels = 2; channels <= 6; channels += 4)
	{
		output_channels = channels;
		environment = cave;
		environment_serial++;
		random_listener();
		for (index = 0; index < MIX_VOICES; index++)
		{
			voices[index] = random_voice();
			voices[index]->next = streams;
			streams = voices[index];
		}
		for (block = 0; block < 80; block++)
		{
			unsigned long test_case = channels * 1000 + block;
			unsigned long frames = lengths[random_below(8)];

			if (!random_below(3))
				random_listener();
			/* (another room, part of the way through) */
			if (block == 40)
			{
				environment.lRoom = -400;
				environment.flDecayTime = 2.5f;
				environment_serial++;
			}
			mix(output, frames);
			RECORD("mix", "output", output, frames * output_channels * sizeof(float));
		}
		streams = NULL;
		for (index = 0; index < MIX_VOICES; index++)
			voice_delete(voices[index]);
	}
	output_channels = 2;
}

void EXPAND(audio_cases_, VARIANT)(struct recording *recording)
{
	random_state = 0x2545f491u;
	hrtf_initialize();
	resampler_initialize();
	resampler_phases_initialize();
	resampler_mode = RESAMPLER_XBOX;
	environment = cave;
	reverb_initialize();
	cases_dots(recording);
	cases_hrtf_process(recording);
	cases_mix_voice(recording);
	cases_mix(recording);
}
'''

MAIN = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "record.h"

struct result
{
	const char *function, *what;
	unsigned long test_case;
	size_t offset, bytes;
};

struct recording
{
	struct result *results;
	size_t count, capacity;
	unsigned char *data;
	size_t size, room;
};

void record(struct recording *recording, const char *function, unsigned long test_case, const char *what,
	const void *data, size_t bytes)
{
	struct result *result;

	if (recording->count == recording->capacity)
	{
		recording->capacity = recording->capacity ? 2 * recording->capacity : 4096;
		recording->results = realloc(recording->results, recording->capacity * sizeof(*recording->results));
	}
	while (recording->size + bytes > recording->room)
	{
		recording->room = recording->room ? 2 * recording->room : (size_t)1 << 22;
		recording->data = realloc(recording->data, recording->room);
	}
	if (!recording->results || !recording->data)
	{
		fprintf(stderr, "out of memory\n");
		exit(2);
	}
	result = &recording->results[recording->count++];
	result->function = function;
	result->what = what;
	result->test_case = test_case;
	result->offset = recording->size;
	result->bytes = bytes;
	if (bytes)
		memcpy(recording->data + recording->size, data, bytes);
	recording->size += bytes;
}

int main(void)
{
	static struct recording scalar, vector;
	size_t index, different = 0;

	audio_cases_scalar(&scalar);
	audio_cases_vector(&vector);
	if (scalar.count != vector.count)
	{
		printf("FAIL: the scalar mixer left %lu results, the vector mixer %lu\n", (unsigned long)scalar.count,
			(unsigned long)vector.count);
		return 1;
	}
	for (index = 0; index < scalar.count; index++)
	{
		const struct result *a = &scalar.results[index], *b = &vector.results[index];
		const unsigned char *scalar_bytes = scalar.data + a->offset, *vector_bytes = vector.data + b->offset;

		if (strcmp(a->function, b->function) || strcmp(a->what, b->what) || a->test_case != b->test_case ||
			a->bytes != b->bytes)
		{
			printf("FAIL: result %lu is %s case %lu, %s (%lu bytes) of the scalar mixer, and %s case %lu, %s "
				"(%lu bytes) of the vector mixer\n", (unsigned long)index, a->function, a->test_case, a->what,
				(unsigned long)a->bytes, b->function, b->test_case, b->what, (unsigned long)b->bytes);
			return 1;
		}
		if (a->bytes && memcmp(scalar_bytes, vector_bytes, a->bytes))
		{
			/* (the first 4 bytes that differ: a float, but for the voice's counts and steps) */
			size_t word = 0;
			unsigned int scalar_bits = 0, vector_bits = 0;
			float scalar_value = 0.0f, vector_value = 0.0f;

			while (4 * word + 4 <= a->bytes && !memcmp(scalar_bytes + 4 * word, vector_bytes + 4 * word, 4))
				word++;
			if (4 * word + 4 <= a->bytes)
			{
				memcpy(&scalar_bits, scalar_bytes + 4 * word, 4);
				memcpy(&vector_bits, vector_bytes + 4 * word, 4);
				memcpy(&scalar_value, scalar_bytes + 4 * word, 4);
				memcpy(&vector_value, vector_bytes + 4 * word, 4);
			}
			if (different < 25)
			{
				printf("MISMATCH: %s, case %lu, %s: index %lu of %lu is %.9g (0x%08x) scalar, %.9g (0x%08x) vector\n",
					a->function, a->test_case, a->what, (unsigned long)word, (unsigned long)(a->bytes / 4),
					(double)scalar_value, scalar_bits, (double)vector_value, vector_bits);
			}
			different++;
		}
	}
	if (different)
	{
		printf("FAIL: %lu of %lu results differ between the scalar and the vector mixer\n", (unsigned long)different,
			(unsigned long)scalar.count);
		return 1;
	}
	printf("the same bits: %lu results, %lu bytes\n", (unsigned long)scalar.count, (unsigned long)scalar.size);
	return 0;
}
'''


def unit(variant, mixer, vectors):
    """A translation unit: the fake world, one form of the mixer, and the cases, which record under its name."""
    text = "#define VARIANT " + variant + "\n"
    if vectors:
        text += "#define HALO_AUDIO_VECTOR_TEST 1\n"
    return text + WORLD + mixer + CASES


def compiled(command):
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode:
        sys.stderr.write(result.stderr)
        raise RuntimeError("does not compile: " + " ".join(command))


def run(cc, m32):
    mixer = mixer_source()
    if "HALO_AUDIO_VECTOR_TEST" not in mixer:
        raise LookupError("the mixer no longer has a vector form that HALO_AUDIO_VECTOR_TEST turns on")
    # as the guest is compiled: no fused multiply-add, no fast maths
    flags = ["-std=gnu11", "-O2", "-ffp-contract=off", "-fno-strict-aliasing", "-fwrapv"]
    if m32:
        # (SSE's arithmetic, not the x87's, whose wider registers round differently from one compilation to another)
        flags += ["-m32", "-msse2", "-mfpmath=sse"]
    with tempfile.TemporaryDirectory(prefix="halo-audio-vector-") as directory:
        work = Path(directory)
        (work / "record.h").write_text(RECORD_H)
        (work / "main.c").write_text(MAIN)
        (work / "scalar.c").write_text(unit("scalar", mixer, False))
        compiled([cc, *flags, "-c", str(work / "main.c"), "-o", str(work / "main.o")])
        compiled([cc, *flags, "-c", str(work / "scalar.c"), "-o", str(work / "scalar.o")])

        def compared(name, vector_mixer):
            """The cases on the scalar mixer and on this vector mixer: the comparison's exit status and output."""
            (work / (name + ".c")).write_text(unit("vector", vector_mixer, True))
            compiled([cc, *flags, "-c", str(work / (name + ".c")), "-o", str(work / (name + ".o"))])
            executable = work / (name + ".exe")
            compiled([cc, *flags, str(work / "main.o"), str(work / "scalar.o"), str(work / (name + ".o")),
                      "-o", str(executable), "-lm", "-pthread"])
            result = subprocess.run([str(executable)], capture_output=True, text=True, errors="replace", timeout=900)
            return result.returncode, (result.stdout + result.stderr).strip()

        status, output = compared("vector", mixer)
        print(output)
        if status != 0:
            print("FAIL: the vector mixer's output is not the scalar mixer's (exit status %d)" % status)
            return 1
        print("PASS: the vector mixer's output is the scalar mixer's, bit for bit")
        for name, (before, after) in NEGATIVE_CONTROLS.items():
            status, output = compared("control", mutated(mixer, before, after))
            if status != 1:
                print(output)
                print("FAIL: the vector mixer with a fault (%s) was not told from the scalar one (exit status %d): "
                      "the test cannot see it" % (name, status))
                return 1
            print("PASS: negative control %s: seen (%s)" % (name, output.splitlines()[0] if output else "no output"))
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cc", default="clang")
    parser.add_argument("--m32", action="store_true", help="compile for 32 bits, as the guest's long and pointers are")
    arguments = parser.parse_args()
    sys.exit(run(arguments.cc, arguments.m32))
