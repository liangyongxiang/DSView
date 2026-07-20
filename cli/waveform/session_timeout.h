#ifndef DSVIEW_CLI_SESSION_TIMEOUT_H
#define DSVIEW_CLI_SESSION_TIMEOUT_H

#include <stdint.h>

uint64_t cli_waveform_session_guard_timeout_msec(
	int is_live_capture,
	uint64_t time_msec,
	uint64_t samplerate,
	uint64_t limit_samples);

#endif
