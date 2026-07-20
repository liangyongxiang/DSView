/*
 * session_timeout.c - waveform-session guard timeout policy.
 */

#include "session_timeout.h"

#include <stdint.h>

enum {
	SESSION_MIN_GUARD_MSEC = 120000,
	SESSION_COMPLETION_GRACE_MSEC = 120000,
};

static uint64_t sample_budget_msec(uint64_t samplerate,
				   uint64_t limit_samples)
{
	uint64_t duration_msec;
	uint64_t remainder_samples;
	uint64_t scaled_remainder;
	uint64_t remainder_msec;

	if (!samplerate || !limit_samples)
		return 0;

	if (limit_samples / samplerate > UINT64_MAX / 1000ULL)
		return UINT64_MAX;
	duration_msec = (limit_samples / samplerate) * 1000ULL;
	remainder_samples = limit_samples % samplerate;
	if (!remainder_samples)
		return duration_msec;

	if (remainder_samples > UINT64_MAX / 1000ULL)
		return UINT64_MAX;
	scaled_remainder = remainder_samples * 1000ULL;
	remainder_msec = scaled_remainder / samplerate;
	if (scaled_remainder % samplerate)
		remainder_msec++;
	if (duration_msec > UINT64_MAX - remainder_msec)
		return UINT64_MAX;
	return duration_msec + remainder_msec;
}

uint64_t cli_waveform_session_guard_timeout_msec(
	int is_live_capture,
	uint64_t time_msec,
	uint64_t samplerate,
	uint64_t limit_samples)
{
	uint64_t capture_budget_msec;
	uint64_t guard_msec;

	if (!is_live_capture)
		return SESSION_MIN_GUARD_MSEC;

	capture_budget_msec = time_msec ? time_msec :
		sample_budget_msec(samplerate, limit_samples);
	if (!capture_budget_msec)
		return SESSION_MIN_GUARD_MSEC;
	if (capture_budget_msec >
	    UINT64_MAX - SESSION_COMPLETION_GRACE_MSEC)
		return UINT64_MAX;

	guard_msec = capture_budget_msec + SESSION_COMPLETION_GRACE_MSEC;
	return guard_msec < SESSION_MIN_GUARD_MSEC ?
		SESSION_MIN_GUARD_MSEC : guard_msec;
}
