// SPDX-License-Identifier: Apache-2.0
//
// Procedural game audio over AAudio (no samples). Stereo float, low-latency
// shared stream; everything is synthesised in the data callback:
//  - rolling: filtered noise whose gain and cutoff follow the ball's speed, a
//    darker woody rumble on walnut/oak, a brighter ringing hiss on brass;
//  - impacts: small modal voices (damped resonators) scaled by impulse, with a
//    per-material mode set; a heavier, lower one for Land;
//  - a glass tick for the lid, a bell chime for a gem;
//  - everything panned by the ball's x across the canvas (equal power).
// The game thread talks to the callback through atomics and a lock-free
// single-producer ring; nothing in the callback allocates or locks.
#pragma once

enum class AudioSurface : int
{
	None = 0, // airborne / unknown
	Wood = 1,
	Brass = 2,
};

enum class AudioImpact : int
{
	Wood = 0,
	Brass = 1,
	Land = 2,  // heavy (any surface), layered over the material
	Glass = 3, // lid tick
	Chime = 4, // gem
	Win = 5,   // exit reached: a short rising arpeggio
	Lift = 6,     // lift pad launch: a brass spring thunk + a rising whoosh
	LiftLand = 7, // the landing after a lift: a clean wood-block tock
};

bool audio_start();
void audio_stop();
// Per frame: ball speed (m/s), the surface it rolls on, pan in [-1, 1].
void audio_set_roll(float speed_mps, AudioSurface surface, float pan);
// strength in [0, 1] (impulse mapped with a soft knee by the caller).
void audio_impact(AudioImpact kind, float strength, float pan);
// The open exit's low resonant tone: gain 0 (off) .. 1, pan [-1, 1]. Smoothed.
void audio_set_exit_tone(float gain, float pan);
// For the stats log.
int audio_sample_rate();
long audio_callbacks();
