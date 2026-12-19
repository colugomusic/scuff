#pragma once

#include "common-events.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

// The transport, as both plugin formats are told about it. A client doesn't have to send a transport event every cycle:
// the sandbox keeps the last one, and while it's playing, moves its positions on by the time which has passed since.
//
// The time which has passed is counted in the client's cycles (epochs, see common-signaling.hpp), not in the cycles the
// sandbox processed. The client starts a new epoch every time it processes the group, whether or not it gives this
// sandbox the cycle (it doesn't when the sandbox is late), so a dropped cycle is still counted, and the plugin's transport
// doesn't fall behind the client's. Every epoch is one vector of samples.

namespace scuff::sbox::transport {

// Where a position which has moved on from `start` to `pos` is, if the loop it's in goes from `loop_start` to
// `loop_end`: when it passes the end it goes back to the start (as many times as it has to.) A position which started
// at or after the end of the loop isn't in it, and doesn't wrap. Nor does anything if the loop makes no sense.
[[nodiscard]] static
auto wrap_into_loop(double start, double pos, double loop_start, double loop_end) -> double {
	const auto length = loop_end - loop_start;
	if (!(length > 0.0) || !std::isfinite(length) || start >= loop_end || pos < loop_end) {
		return pos;
	}
	return loop_start + std::fmod(pos - loop_start, length);
}

// The last transport event the client sent, and when.
struct last_event {
	scuff::events::transport event;
	uint64_t epoch = 0; // The epoch of the cycle it came in.
	uint32_t time  = 0; // Its time in that cycle (samples from the start.)
};

[[nodiscard]] static
// The samples which have passed between the event and the start of the cycle of `epoch`, which is `vector_size` samples
// long. (Zero for an event in the cycle itself: what it says is taken to be true from the start of the cycle.)
auto samples_since(const last_event& last, uint64_t epoch, uint32_t vector_size) -> double {
	if (epoch <= last.epoch) {
		return 0.0;
	}
	const auto samples = double(epoch - last.epoch) * double(vector_size) - double(last.time);
	return std::max(0.0, samples);
}

// A transport which has been moved on (see move_on.)
struct moved_on {
	// What the client said, with the positions moved on: song_pos_beats, song_pos_seconds, bar_start and bar_number.
	// The rest (the flags, the tempo, the time signature and the loop) is as the client said.
	scuff::events::transport event;
	// The position in seconds, from the seconds timeline if there is one (wrapped around the seconds of the loop, or else
	// following the beats), or else from the beats timeline and the tempo, or else the seconds the transport has been
	// playing for since the event. (VST3 always wants a position in samples.) Not finite if it can't be worked out.
	double seconds = 0.0;
};

[[nodiscard]] static
// A number of beats or seconds as a beattime or sectime, or `fallback` if it doesn't fit.
auto to_fixed(double value, int64_t factor, int64_t fallback) -> int64_t {
	const auto fixed = value * double(factor);
	if (!std::isfinite(fixed) || fixed >= 9.0e18 || fixed <= -9.0e18) {
		return fallback;
	}
	return std::llround(fixed);
}

[[nodiscard]] static
// The transport `samples` samples after the event, at sample rate `sr`. Only a transport which is playing moves. The
// positions go back to the start of the loop when they pass its end (if it's looping), and the bar moves on with them,
// by whole bars of the time signature. (A client which changes the tempo or time signature while playing has to say so:
// tempo_inc is ignored.)
auto move_on(const scuff::events::transport& t, double samples, double sr) -> moved_on {
	using namespace scuff::events;
	const auto playing   = (t.flags & transport_flags_is_playing) != 0;
	const auto looping   = (t.flags & transport_flags_is_loop_active) != 0;
	const auto has_tempo = (t.flags & transport_flags_has_tempo) != 0 && std::isfinite(t.tempo) && t.tempo > 0.0;
	const auto has_beats = (t.flags & transport_flags_has_beats_timeline) != 0;
	const auto has_secs  = (t.flags & transport_flags_has_seconds_timeline) != 0;
	const auto has_tsig  = (t.flags & transport_flags_has_time_signature) != 0 && t.tsig_num > 0 && t.tsig_denom > 0;
	const auto elapsed   = playing && sr > 0.0 && std::isfinite(samples) ? samples / sr : 0.0; // Seconds.
	const auto beats     = [](beattime b) { return double(b) / double(BEATTIME_FACTOR); };
	const auto secs      = [](sectime s) { return double(s) / double(SECTIME_FACTOR); };
	moved_on out;
	out.event = t;
	// The position in beats (quarter notes), moved on, and wrapped around the loop.
	const auto beats_start = beats(t.song_pos_beats);
	auto beats_now         = beats_start + (has_tempo ? elapsed * t.tempo / 60.0 : 0.0);
	if (looping) {
		beats_now = wrap_into_loop(beats_start, beats_now, beats(t.loop_start_beats), beats(t.loop_end_beats));
	}
	if (has_beats) {
		out.event.song_pos_beats = to_fixed(beats_now, BEATTIME_FACTOR, t.song_pos_beats);
		// The start of the bar the position is in now: bars are numerator x (4 / denominator) quarter notes long, from
		// the start of the bar the client said. Without a time signature, it's just what the client said.
		if (has_tsig) {
			const auto bar_start  = beats(t.bar_start);
			const auto bar_length = double(t.tsig_num) * 4.0 / double(t.tsig_denom);
			const auto bars       = std::floor((beats_now - bar_start) / bar_length);
			if (std::isfinite(bars) && std::abs(bars) < double(std::numeric_limits<int32_t>::max() / 2)) {
				out.event.bar_start  = to_fixed(bar_start + bars * bar_length, BEATTIME_FACTOR, t.bar_start);
				out.event.bar_number = int32_t(std::clamp(double(t.bar_number) + bars, double(std::numeric_limits<int32_t>::min()), double(std::numeric_limits<int32_t>::max())));
			}
		}
	}
	auto seconds = elapsed;
	if (has_secs) {
		const auto secs_start = secs(t.song_pos_seconds);
		seconds = secs_start + elapsed;
		if (looping) {
			const auto loop_start = secs(t.loop_start_seconds);
			const auto loop_end   = secs(t.loop_end_seconds);
			if (loop_end > loop_start) {
				seconds = wrap_into_loop(secs_start, seconds, loop_start, loop_end);
			}
			else if (has_beats && has_tempo) {
				seconds = secs_start + (beats_now - beats_start) * 60.0 / t.tempo;
			}
		}
		out.event.song_pos_seconds = to_fixed(seconds, SECTIME_FACTOR, t.song_pos_seconds);
	}
	else if (has_beats && has_tempo) {
		seconds = beats_now * 60.0 / t.tempo;
	}
	out.seconds = seconds;
	return out;
}

} // scuff::sbox::transport
